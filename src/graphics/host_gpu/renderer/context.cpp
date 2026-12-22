#include "common/assert.h"
#include "common/common.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <intrin.h>
#include <map>
#include <string>
#include <vector>
#include <algorithm>
#include <bit>
#include <cstring>
namespace Libs::Graphics {

CommandBuffer::CommandBuffer(CommandScheduler& scheduler)
    : m_context(scheduler.Context()), m_graphics(scheduler.Graphics()), m_owner(&scheduler) {}

void CommandBuffer::FirstUse() const noexcept {
	// Still unrecorded here, so a lane change only ends this buffer and begins one of the other family.
	if (m_owner != nullptr) m_owner->OnFirstUse();
}

void CommandBuffer::Begin() {
	EXIT_IF(m_rendering || IsInvalid());
	(void)Handle();

	vk::CommandBufferBeginInfo begin_info {};
	begin_info.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;

	if (m_stream != nullptr) return; // the recording thread begins the Vulkan buffer
	auto result = m_buffer.begin(&begin_info);

	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
}

void CommandBuffer::End() const {
	EndRendering();
	// Not through Handle(): ending the buffer records nothing (and must not count as work in it).
	if (m_stream != nullptr) return; // the recording thread ends the Vulkan buffer at the submit record
	auto buffer = m_buffer;

	auto result = buffer.end();

	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
}

namespace {
// [diag] Render passes: how many are begun for how many requests (one per draw), and who ended the
// open one (the caller of EndRendering, or a different render state at the next draw).
struct DiagRenderPasses {
	uint64_t                            requests = 0, begins = 0, state_changes = 0, clears = 0;
	std::map<void*, uint64_t>           enders;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
DiagRenderPasses g_diag_passes;
bool             g_diag_end_by_state = false;
} // namespace
std::string DiagSymbolName(void* address); // [diag] bufferCache.cpp
int         DiagCurrentGuestQueue();       // [diag] graphicsRun.cpp

uint64_t g_render_pass_ends  = 0;
bool     g_open_buffer_async = false;

void CommandBuffer::BeginRendering(const RenderState& state) const {
	const bool gpu_thread = DiagCurrentGuestQueue() >= 0;
	if (gpu_thread) g_diag_passes.requests++;
	if (m_rendering && m_render_state == state) {
		return;
	}
	if (gpu_thread) {
		auto& d = g_diag_passes;
		d.begins++;
		if (m_rendering) d.state_changes++;
		if (state.depth_stencil_attachment.depth_clear || state.depth_stencil_attachment.stencil_clear) d.clears++;
		if (const auto now = std::chrono::steady_clock::now(); now - d.last > std::chrono::seconds(2)) {
			std::vector<std::pair<uint64_t, void*>> top;
			for (const auto& [address, count]: d.enders) top.emplace_back(count, address);
			std::sort(top.begin(), top.end(), std::greater<>());
			std::string text;
			for (size_t i = 0; i < top.size() && i < 12u; ++i)
				text += " [" + std::to_string(top[i].first) + "x " + DiagSymbolName(top[i].second).substr(0, 70) + "]";
			std::fprintf(stderr, "[diag] render passes 2s: %llu begun for %llu draw requests (%llu with a clear); ended by a "
			             "different render state %llu times, otherwise by:%s\n",
			             static_cast<unsigned long long>(d.begins), static_cast<unsigned long long>(d.requests),
			             static_cast<unsigned long long>(d.clears), static_cast<unsigned long long>(d.state_changes), text.c_str());
			d.requests = d.begins = d.state_changes = d.clears = 0;
			d.enders.clear();
			d.last = now;
		}
	}
	g_diag_end_by_state = true;
	EndRendering();
	g_diag_end_by_state = false;
	// Compute dispatches still without their closing barrier get it before the render pass; and a
	// command buffer with a render pass is not one of plain compute work.
	if (RecorderBatchCloseDue()) CommandBufferHook(Recorder());

	std::array<vk::RenderingAttachmentInfo, RENDER_COLOR_ATTACHMENTS_MAX> colors {};
	for (uint32_t i = 0; i < state.num_color_attachments; i++) {
		const auto& attachment = state.color_attachments[i];
		colors[i].imageView    = attachment.image_view;
		colors[i].imageLayout  = attachment.image_layout;
		colors[i].loadOp       = vk::AttachmentLoadOp::eLoad;
		colors[i].storeOp      = vk::AttachmentStoreOp::eStore;
	}

	const auto&                 depth_stencil = state.depth_stencil_attachment;
	vk::RenderingAttachmentInfo depth {};
	depth.imageView   = depth_stencil.image_view;
	depth.imageLayout = depth_stencil.image_layout;
	depth.loadOp =
	    depth_stencil.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
	depth.storeOp                       = vk::AttachmentStoreOp::eStore;
	depth.clearValue.depthStencil.depth = std::bit_cast<float>(depth_stencil.clear_value[0]);

	vk::RenderingAttachmentInfo stencil {};
	stencil.imageView   = depth_stencil.image_view;
	stencil.imageLayout = depth_stencil.image_layout;
	stencil.loadOp =
	    depth_stencil.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
	stencil.storeOp                         = vk::AttachmentStoreOp::eStore;
	stencil.clearValue.depthStencil.stencil = depth_stencil.clear_value[1];

	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = {state.width, state.height};
	rendering.layerCount           = state.num_layers;
	rendering.colorAttachmentCount = state.num_color_attachments;
	rendering.pColorAttachments    = colors.data();
	rendering.pDepthAttachment     = depth_stencil.has_depth ? &depth : nullptr;
	rendering.pStencilAttachment   = depth_stencil.has_stencil ? &stencil : nullptr;
	if (gpu_thread) DiagGpuDrawTimerArm(m_context, Recorder()); // [diag] before the pass: queries for its draws
	// Not through Handle(): beginning a pass is no undeclared recorder (its attachments are tracked).
	if (m_owner != nullptr) m_owner->RequireMainLane(); // a compute-only queue takes no render pass
	m_recorded = true;
	Recorder().beginRendering(rendering);
	m_render_state = state;
	// The open pass holds the cleared contents, so a later clear begins a new pass.
	m_render_state.depth_stencil_attachment.depth_clear   = false;
	m_render_state.depth_stencil_attachment.stencil_clear = false;
	m_rendering                                           = true;
}

void CommandBuffer::EndRendering() const {
	if (!m_rendering) {
		return;
	}
	if (!g_diag_end_by_state && DiagCurrentGuestQueue() >= 0) g_diag_passes.enders[_ReturnAddress()]++;
	g_render_pass_ends++;
	m_recorded = true;
	Recorder().endRendering();
	m_rendering = false;
}

} // namespace Libs::Graphics
