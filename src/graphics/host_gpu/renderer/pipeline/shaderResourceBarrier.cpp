#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"

#include "common/assert.h"
#include "common/diagSwitch.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderBindings.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <utility>
#include <vector>

namespace Libs::Graphics {

vk::ShaderStageFlagBits NativeShaderStage(ShaderType stage) {
	switch (stage) {
		case ShaderType::Local:
		case ShaderType::Vertex: return vk::ShaderStageFlagBits::eVertex;
		case ShaderType::Mesh: return vk::ShaderStageFlagBits::eMeshEXT;
		case ShaderType::TessellationControl: return vk::ShaderStageFlagBits::eTessellationControl;
		case ShaderType::TessellationEvaluation:
			return vk::ShaderStageFlagBits::eTessellationEvaluation;
		case ShaderType::Pixel: return vk::ShaderStageFlagBits::eFragment;
		case ShaderType::Compute: return vk::ShaderStageFlagBits::eCompute;
		default: EXIT("unknown native shader stage\n");
	}
}

vk::PipelineStageFlags ShaderPipelineStages(vk::ShaderStageFlags stages) {
	vk::PipelineStageFlags result = {};
	if (stages & vk::ShaderStageFlagBits::eVertex) {
		result |= vk::PipelineStageFlagBits::eVertexShader;
	}
	if (stages & vk::ShaderStageFlagBits::eMeshEXT) {
		result |= vk::PipelineStageFlagBits::eMeshShaderEXT;
	}
	if (stages & vk::ShaderStageFlagBits::eTessellationControl) {
		result |= vk::PipelineStageFlagBits::eTessellationControlShader;
	}
	if (stages & vk::ShaderStageFlagBits::eTessellationEvaluation) {
		result |= vk::PipelineStageFlagBits::eTessellationEvaluationShader;
	}
	if (stages & vk::ShaderStageFlagBits::eFragment) {
		result |= vk::PipelineStageFlagBits::eFragmentShader;
	}
	if (stages & vk::ShaderStageFlagBits::eCompute) {
		result |= vk::PipelineStageFlagBits::eComputeShader;
	}
	return result;
}

vk::MemoryBarrier MakeShaderWriteDependency() {
	vk::MemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                        vk::AccessFlagBits::eVertexAttributeRead |
	                        vk::AccessFlagBits::eIndexRead | vk::AccessFlagBits::eUniformRead |
	                        vk::AccessFlagBits::eIndirectCommandRead |
	                        vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite |
	                        vk::AccessFlagBits::eColorAttachmentRead |
	                        vk::AccessFlagBits::eColorAttachmentWrite;
	return barrier;
}

vk::BufferMemoryBarrier MakeGdsDependency(vk::Buffer buffer) {
	vk::BufferMemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eHostWrite | vk::AccessFlagBits::eTransferWrite |
	                        vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer              = buffer;
	barrier.offset              = 0;
	barrier.size                = VK_WHOLE_SIZE;
	return barrier;
}

bool HasShaderBufferWrites(const ShaderStageRuntime& runtime) {
	const auto& program   = runtime.module->info;
	const auto& resources = *runtime.resources;
	EXIT_IF(resources.buffers.size() != program.info.buffers.size());
	// Address writes reach memory outside the bound buffer descriptors.
	bool has_writes = program.has_address_writes;
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		if (!program.info.buffers[i].written) {
			continue;
		}
		const auto&          value = resources.buffers[i];
		ShaderBufferResource descriptor;
		std::memcpy(descriptor.fields, value.dwords.data(), sizeof(descriptor.fields));
		// A zero stride means byte addressing. For either addressing mode a nonzero record
		// count is exactly the condition for a nonempty descriptor range.
		has_writes |= descriptor.Base48() != 0 && descriptor.NumRecords() != 0;
	}
	return has_writes;
}

void ShaderAccessBarrier(vk::CommandBuffer vk_buffer, vk::PipelineStageFlags source_stages) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
	    .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite};
	vk_buffer.pipelineBarrier(source_stages, vk::PipelineStageFlagBits::eAllCommands,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

void ShaderWriteHazardBarrier(vk::CommandBuffer      vk_buffer,
                              vk::PipelineStageFlags destination_stages) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
	    .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite};
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, destination_stages,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

bool g_compute_batch_close_due = false;

namespace {
struct ComputeBatch {
	static constexpr size_t MaxRanges = 96;
	bool pending        = false; // dispatches recorded without their closing barrier
	bool in_scope       = false; // a dispatch of the batch is being recorded
	bool reads_anything = false; // a dispatch of the batch can read memory outside its buffers
	bool has_writes     = false;
	std::vector<std::pair<uint64_t, uint64_t>> written, read; // [begin, end)
	// [diag] per 2 s
	uint64_t dispatches = 0, started = 0, conflicts = 0, overflows = 0, guest_syncs = 0, closes = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_batch;

bool Overlaps(const std::vector<std::pair<uint64_t, uint64_t>>& ranges, uint64_t begin, uint64_t end) {
	for (const auto& [lo, hi]: ranges)
		if (begin < hi && lo < end) return true;
	return false;
}

void ComputeSyncBarrier(vk::CommandBuffer vk_buffer) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                     vk::AccessFlagBits::eIndirectCommandRead,
	    .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                     vk::AccessFlagBits::eIndirectCommandRead};
	const auto stages = vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eDrawIndirect;
	vk_buffer.pipelineBarrier(stages, stages, vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

void ClearRanges() {
	g_batch.written.clear();
	g_batch.read.clear();
	g_batch.reads_anything = false;
	g_batch.has_writes     = false;
}
} // namespace

bool ComputeBatchEnabled() {
	static int64_t checked = 0;
	static bool    on      = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = !std::filesystem::exists("C:/Dev/kyty_computebatch_off");
	}
	return on;
}

bool ComputeBatchPending() {
	return g_batch.pending;
}

void ComputeBatchClose(vk::CommandBuffer vk_buffer) {
	g_compute_batch_close_due = false;
	if (!g_batch.pending) return;
	g_batch.pending = false;
	ClearRanges();
	g_batch.closes++;
	// The barrier every dispatch used to end with.
	ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eDrawIndirect);
}

void ComputeBatchSync(vk::CommandBuffer vk_buffer) {
	if (!g_batch.pending || (g_batch.written.empty() && !g_batch.has_writes)) return;
	ComputeSyncBarrier(vk_buffer);
	ClearRanges();
	g_batch.guest_syncs++;
}

void ComputeBatchDispatch(vk::CommandBuffer vk_buffer, std::span<const ComputeAccess> accesses, bool reads_anything) {
	auto& b          = g_batch;
	bool  has_writes = false;
	for (const auto& access: accesses) has_writes |= access.written;
	if (!b.pending) {
		// The first of a batch comes after whatever was recorded before, as every writer used to.
		if (has_writes) ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		b.pending = true;
		b.started++;
	} else {
		bool conflict = (reads_anything && b.has_writes) || (has_writes && b.reads_anything);
		for (size_t i = 0; i < accesses.size() && !conflict; ++i) {
			const auto begin = accesses[i].address;
			const auto end   = begin + accesses[i].size;
			conflict = Overlaps(b.written, begin, end) || (accesses[i].written && Overlaps(b.read, begin, end));
		}
		const bool overflow = b.written.size() + b.read.size() + accesses.size() > ComputeBatch::MaxRanges;
		if (conflict || overflow) {
			ComputeSyncBarrier(vk_buffer);
			ClearRanges();
			(conflict ? b.conflicts : b.overflows)++;
		}
	}
	for (const auto& access: accesses)
		(access.written ? b.written : b.read).emplace_back(access.address, access.address + access.size);
	b.has_writes |= has_writes;
	b.reads_anything |= reads_anything;
	b.dispatches++;
	if (const auto now = std::chrono::steady_clock::now(); now - b.last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] compute batches 2s: %llu dispatches in %llu batches; barriers inside: %llu for a range "
		             "conflict, %llu for too many ranges, %llu at guest syncs; %llu closed by other work\n",
		             static_cast<unsigned long long>(b.dispatches), static_cast<unsigned long long>(b.started),
		             static_cast<unsigned long long>(b.conflicts), static_cast<unsigned long long>(b.overflows),
		             static_cast<unsigned long long>(b.guest_syncs), static_cast<unsigned long long>(b.closes));
		b.dispatches = b.started = b.conflicts = b.overflows = b.guest_syncs = b.closes = 0;
		b.last = now;
	}
}

ComputeBatchScope::ComputeBatchScope() {
	g_batch.in_scope          = true;
	g_compute_batch_close_due = false;
}
ComputeBatchScope::~ComputeBatchScope() {
	g_batch.in_scope          = false;
	g_compute_batch_close_due = g_batch.pending;
}

void ShaderWriteBarrier(vk::CommandBuffer vk_buffer, vk::PipelineStageFlags source_stages) {
	const auto barrier = MakeShaderWriteDependency();
	vk_buffer.pipelineBarrier(source_stages,
	                          vk::PipelineStageFlagBits::eComputeShader |
	                              vk::PipelineStageFlagBits::eAllGraphics |
	                              vk::PipelineStageFlagBits::eTransfer,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

} // namespace Libs::Graphics
