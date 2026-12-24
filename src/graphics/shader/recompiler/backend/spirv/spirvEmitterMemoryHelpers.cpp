#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInstructions.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"

namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter {

uint32_t EmitPushDataLoad(EmitterState& state, uint32_t index) {
	const auto pointer = state.builder.AllocateId();
	const auto value   = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpAccessChain, TypePushConstantElementPointer(state),
	                          pointer, state.push_constant_variable, ConstantU32(state, 0), index);
	state.builder.AddFunction(spv::OpLoad, TypeU32(state), value, pointer);
	return value;
}

static uint32_t EmitShaderDataDwordLoadAt(EmitterState& state, uint32_t dword_index) {
	if (state.program.bindings.UsesPushData()) return EmitPushDataLoad(state, dword_index);
	if (state.shader_data_storage_variable != 0) {
		const auto pointer = state.builder.AllocateId();
		const auto value   = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpAccessChain, TypeStorageBufferElementPointer(state),
		                          pointer, state.shader_data_storage_variable,
		                          ConstantU32(state, 0), dword_index);
		state.builder.AddFunction(spv::OpLoad, TypeU32(state), value, pointer);
		return value;
	}
	return ConstantU32(state, 0);
}

uint32_t EmitShaderDataDwordLoad(EmitterState& state, uint32_t dword_index) {
	if (state.program.bindings.UsesPushData()) {
		dword_index += state.program.bindings.push_data_start_dword;
	}
	return EmitShaderDataDwordLoadAt(state, ConstantU32(state, dword_index));
}

uint32_t EmitBinaryU32(EmitterState& state, spv::Op opcode, uint32_t lhs, uint32_t rhs) {
	const auto ret = state.builder.AllocateId();
	state.builder.AddFunction(opcode, TypeU32(state), ret, lhs, rhs);
	return ret;
}

static uint32_t LoadFlattenedSrt(EmitterState& state, uint32_t index) {
	const auto pointer = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpAccessChain, TypeStorageBufferElementPointer(state), pointer,
	                          state.flattened_srt_variable, ConstantU32(state, 0), index);
	const auto value = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpLoad, TypeU32(state), value, pointer);
	return value;
}

uint32_t EmitImageHeapLazy(EmitterState& state, uint32_t entry, uint32_t mapping_offset) {
	const auto low     = LoadFlattenedSrt(state, ConstantU32(state, mapping_offset + 3u));
	const auto high    = LoadFlattenedSrt(state, ConstantU32(state, mapping_offset + 4u));
	const auto lazy    = Binary(state, spv::OpINotEqual, TypeBool(state),
	                            Binary(state, spv::OpBitwiseAnd, TypeU32(state), entry,
	                                   ConstantU32(state, IR::ImageHeapLazyBit)),
	                            ConstantU32(state, 0u));
	const auto present = Binary(state, spv::OpINotEqual, TypeBool(state),
	                            Binary(state, spv::OpBitwiseOr, TypeU32(state), low, high), ConstantU32(state, 0u));
	const auto element = Binary(state, spv::OpBitwiseAnd, TypeU32(state), entry,
	                            ConstantU32(state, IR::ImageHeapLazyBit - 1u));
	EmitIfCondition(state, Binary(state, spv::OpLogicalAnd, TypeBool(state), lazy, present), [&] {
		const auto word    = Binary(state, spv::OpShiftRightLogical, TypeU32(state), element, ConstantU32(state, 5u));
		const auto offset  = Unary(state, spv::OpUConvert, TypeU64(state),
		                           Binary(state, spv::OpShiftLeftLogical, TypeU32(state), word, ConstantU32(state, 2u)));
		const auto pointer = Unary(state, spv::OpConvertUToPtr, TypePhysicalU32Pointer(state),
		                           Binary(state, spv::OpIAdd, TypeU64(state), PackU64(state, low, high), offset));
		const auto mask    = Binary(state, spv::OpShiftLeftLogical, TypeU32(state), ConstantU32(state, 1u),
		                            Binary(state, spv::OpBitwiseAnd, TypeU32(state), element, ConstantU32(state, 31u)));
		state.builder.AddFunction(spv::OpAtomicOr, TypeU32(state), state.builder.AllocateId(), pointer,
		                          ConstantU32(state, spv::ScopeDevice), ConstantU32(state, 0u), mask);
	});
	return Binary(state, spv::OpBitwiseAnd, TypeU32(state), entry, ConstantU32(state, ~IR::ImageHeapLazyBit));
}

uint32_t EmitImageHeapEntry(EmitterState& state, uint32_t key, uint32_t mapping_offset) {
	const auto Mapping = [&](uint32_t word) {
		return LoadFlattenedSrt(state, ConstantU32(state, mapping_offset + word));
	};
	// Keys past the table select its trailing null slot.
	const auto index = EmitUMin32(state, Binary(state, spv::OpShiftRightLogical, TypeU32(state), key,
	                                            ConstantU32(state, 2u)),
	                              Mapping(0u));
	const auto offset = Unary(state, spv::OpUConvert, TypeU64(state),
	                          Binary(state, spv::OpShiftLeftLogical, TypeU32(state), index,
	                                 ConstantU32(state, 2u)));
	const auto pointer = Unary(state, spv::OpConvertUToPtr, TypePhysicalU32Pointer(state),
	                           Binary(state, spv::OpIAdd, TypeU64(state),
	                                  PackU64(state, Mapping(1u), Mapping(2u)), offset));
	const auto entry = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpLoad, TypeU32(state), entry, pointer,
	                          spv::MemoryAccessAlignedMask, 4u);
	return entry;
}

uint32_t EmitSamplerHeapGroup(EmitterState& state, uint32_t key, uint32_t mapping_offset,
                              uint32_t search_iterations) {
	// A dense mapping gives group 0 (the null descriptor) past its end; a keyed one ends with the
	// group for keys it does not list: count, count (key, group) pairs, default group.
	uint32_t default_id = 0;
	if (search_iterations != 0u) {
		const auto count = LoadFlattenedSrt(state, ConstantU32(state, mapping_offset));
		default_id = LoadFlattenedSrt(
		    state, Binary(state, spv::OpIAdd, TypeU32(state),
		                  Binary(state, spv::OpShiftLeftLogical, TypeU32(state), count, ConstantU32(state, 1u)),
		                  ConstantU32(state, mapping_offset + 1u)));
	}
	return EmitIndirectResourceIndex(state, key, mapping_offset, search_iterations, 0u, default_id);
}

uint32_t EmitIndirectResourceIndex(EmitterState& state, uint32_t key, uint32_t mapping_offset,
                                   uint32_t search_iterations, uint32_t default_resource, uint32_t default_id) {
	const auto mapping = ConstantU32(state, mapping_offset);
	const auto count = LoadFlattenedSrt(state, mapping);
	if (search_iterations == 0u) {
		const auto index = Binary(state, spv::OpShiftRightLogical, TypeU32(state), key,
		                          ConstantU32(state, 2u));
		const auto valid = Binary(state, spv::OpULessThan, TypeBool(state), index, count);
		const auto safe = Select(state, TypeU32(state), valid, index, ConstantU32(state, 0u));
		const auto entry = Binary(state, spv::OpIAdd, TypeU32(state), safe,
		                          ConstantU32(state, mapping_offset + 1u));
		return Select(state, TypeU32(state), valid, LoadFlattenedSrt(state, entry),
		              ConstantU32(state, default_resource));
	}
	const auto entry_at = [&](uint32_t index) {
		return Binary(state, spv::OpIAdd, TypeU32(state), mapping,
		              Binary(state, spv::OpIAdd, TypeU32(state),
		                     Binary(state, spv::OpShiftLeftLogical, TypeU32(state), index,
		                            ConstantU32(state, 1u)), ConstantU32(state, 1u)));
	};
	auto low = ConstantU32(state, 0u);
	auto high = count;
	for (uint32_t iteration = 0; iteration < search_iterations; ++iteration) {
		const auto active = Binary(state, spv::OpULessThan, TypeBool(state), low, high);
		const auto mid = Binary(state, spv::OpShiftRightLogical, TypeU32(state),
		                        Binary(state, spv::OpIAdd, TypeU32(state), low, high),
		                        ConstantU32(state, 1u));
		const auto probe = Select(state, TypeU32(state), active, mid, ConstantU32(state, 0u));
		const auto less = Binary(state, spv::OpULessThan, TypeBool(state),
		                         LoadFlattenedSrt(state, entry_at(probe)), key);
		low = Select(state, TypeU32(state),
		             Binary(state, spv::OpLogicalAnd, TypeBool(state), active, less),
		             Binary(state, spv::OpIAdd, TypeU32(state), mid, ConstantU32(state, 1u)), low);
		high = Select(state, TypeU32(state),
		              Binary(state, spv::OpLogicalAnd, TypeBool(state), active,
		                     Unary(state, spv::OpLogicalNot, TypeBool(state), less)), mid, high);
	}
	const auto in_range = Binary(state, spv::OpULessThan, TypeBool(state), low, count);
	const auto entry = entry_at(Select(state, TypeU32(state), in_range, low, ConstantU32(state, 0u)));
	const auto match = Binary(state, spv::OpLogicalAnd, TypeBool(state), in_range,
	                          Binary(state, spv::OpIEqual, TypeBool(state),
	                                 LoadFlattenedSrt(state, entry), key));
	const auto resource = LoadFlattenedSrt(
	    state, Binary(state, spv::OpIAdd, TypeU32(state), entry, ConstantU32(state, 1u)));
	return Select(state, TypeU32(state), match, resource,
	              default_id != 0u ? default_id : ConstantU32(state, default_resource));
}

uint32_t StorageBufferPackedStride(const EmitterState& state, const IR::MemoryInfo& mem) {
	if (mem.resource >= state.program.info.buffers.size()) {
		ExitDescriptorBindingFailure(state, IR::DescriptorBindingKind::Buffers, mem.resource,
		                             "buffer specialization is missing");
	}
	return state.program.info.buffers[mem.resource].packed_stride;
}

Prospero::BufferFormat StorageBufferFormat(const EmitterState& state, const IR::MemoryInfo& mem) {
	if (mem.resource >= state.program.info.buffers.size()) {
		ExitDescriptorBindingFailure(state, IR::DescriptorBindingKind::Buffers, mem.resource,
		                             "buffer specialization is missing");
	}
	return state.program.info.buffers[mem.resource].descriptor_format;
}

uint32_t SharedIndirectBufferResource(const EmitterState& state, uint32_t resource) {
	const auto& buffers = state.program.info.buffers;
	const auto& root = buffers[resource];
	if (root.indirect_root != resource || root.descriptor_index == UINT32_MAX ||
	    root.indirect_resources.size() < 2u) {
		return UINT32_MAX;
	}
	const auto first = root.packed_stride == 0u ? 1u : 0u;
	const auto representative = root.indirect_resources[first];
	const auto& shared = buffers[representative];
	if (shared.packed_stride == 0u) return UINT32_MAX;
	uint32_t next_child_slot = UINT32_MAX;
	for (uint32_t ordinal = first; ordinal < root.indirect_resources.size(); ++ordinal) {
		const auto& candidate = buffers[root.indirect_resources[ordinal]];
		if (candidate.packed_stride != shared.packed_stride ||
		    candidate.descriptor_format != shared.descriptor_format ||
		    candidate.descriptor_swizzle != shared.descriptor_swizzle ||
		    candidate.descriptor_index == UINT32_MAX ||
		    (ordinal > 1u && candidate.descriptor_index != next_child_slot)) return UINT32_MAX;
		if (ordinal != 0u) next_child_slot = candidate.descriptor_index + 1u;
	}
	return representative;
}

void EmitMemoryBindings(EmitterState& state) {
	const auto count = state.program.bindings.descriptor_counts[static_cast<size_t>(IR::DescriptorBindingKind::Buffers)];
	state.memory_byte_offsets.resize(count);
	state.memory_byte_sizes.resize(count);
	std::vector<bool> dynamic_offsets(count);
	for (uint32_t resource = 0; resource < state.program.info.buffers.size(); ++resource) {
		if (SharedIndirectBufferResource(state, resource) == UINT32_MAX) continue;
		for (const auto candidate: state.program.info.buffers[resource].indirect_resources) {
			dynamic_offsets[state.program.info.buffers[candidate].descriptor_index] = true;
		}
	}
	for (uint32_t i = 0; i < count; i += 4u) {
		const auto lanes = std::min(4u, count - i);
		if (std::all_of(dynamic_offsets.begin() + i, dynamic_offsets.begin() + i + lanes,
		                [](bool dynamic) { return dynamic; })) continue;
		const auto word =
		    EmitShaderDataDwordLoad(state, state.program.bindings.memory_offset_dword + i / 4u);
		for (uint32_t lane = 0; lane < lanes; ++lane) {
			if (dynamic_offsets[i + lane]) continue;
			state.memory_byte_offsets[i + lane] = EmitNative<spv::OpBitFieldUExtract, IR::Type::U32>(
			    state, word, ConstantU32(state, lane * 8u), ConstantU32(state, 8u));
			state.memory_byte_sizes[i + lane] =
			    EmitShaderDataDwordLoad(state, state.program.bindings.MemorySizeDword() + i + lane);
		}
	}
}

// Stages without a workgroup emulate LDS with one private array per invocation. A GPU keeps
// hundreds of thousands of invocations in flight, so this size multiplies into driver local memory:
// a fixed 8192 dwords (32 KB) asked for gigabytes and killed the device (a write fault in the
// first heavy pixel shader that touched LDS). A pixel shader can only address the LDS that
// EXTRA_LDS_SIZE reserves, a vertex shader the LDS_SIZE of its GS stage; hardware reads zero and
// drops writes beyond it, as the bounds checks do.
constexpr uint32_t FUNCTION_LDS_DWORDS = 1024u;

uint32_t LdsDwordCount(const EmitterState& state) {
	if (const auto* workgroup = ShaderWorkgroupInput(state.program.stage, state.input_info)) {
		return workgroup->lds_size_dwords;
	}
	if (state.program.stage == ShaderType::Pixel) {
		return std::max(state.input_info.pixel->lds_size_dwords, 1u);
	}
	if (state.program.stage == ShaderType::Vertex) {
		return std::max(state.input_info.vertex->lds_size_dwords, 1u);
	}
	return FUNCTION_LDS_DWORDS;
}

void EnsureLdsStorage(EmitterState& state) {
	if (state.lds_variable != 0) {
		return;
	}
	if (state.lds_storage_class != spv::StorageClassWorkgroup) {
		EXIT("LDS backing was not prepared before SPIR-V function emission\n");
	}
	const auto define = [&](uint32_t type, uint32_t bytes) {
		const auto array = state.builder.DecoratedType(
		    spv::OpTypeArray, {{spv::OpDecorate, {spv::DecorationArrayStride, bytes}}}, type,
		    ConstantU32(state, std::max(LdsDwordCount(state) * 4u / bytes, 1u)));
		const auto block = state.builder.DecoratedType(
		    spv::OpTypeStruct, {{spv::OpMemberDecorate, {0, spv::DecorationOffset, 0}},
		                        {spv::OpDecorate, {spv::DecorationBlock}}}, array);
		const auto variable = state.builder.DefineGlobalVariable(
		    TypePointer(state, spv::StorageClassWorkgroup, block), spv::StorageClassWorkgroup);
		state.builder.AddAnnotation(spv::OpDecorate, variable, spv::DecorationAliased);
		return variable;
	};
	if (state.program.info.shared_int64_atomics) {
		state.lds_variable = define(TypeU32(state), 4u);
		state.lds_u64_variable = define(TypeU64(state), 8u);
		state.builder.AddName(state.lds_u64_variable, "lds_qwords");
	} else {
		state.lds_variable = state.builder.DefineGlobalVariable(
		    TypeU32ArrayPointer(state, spv::StorageClassWorkgroup, LdsDwordCount(state)),
		    spv::StorageClassWorkgroup);
	}
	state.builder.AddName(state.lds_variable, "lds_dwords");
}

MemoryResourceAccess PrepareStorageBufferResourceAccess(EmitterState& state,
                                                         const IR::MemoryInfo& mem,
                                                         BufferDefinition& buffer,
                                                         uint32_t array_index) {
	if (buffer.variable == 0) {
		ExitDescriptorBindingFailure(state, IR::DescriptorBindingKind::Buffers, mem.resource,
		                             "storage buffer descriptor array was not emitted");
	}
	if (buffer.pointer_type == 0) {
		buffer.pointer_type = TypePointer(state, spv::StorageClassStorageBuffer, buffer.type);
	}
	const bool non_uniform = array_index != 0u;
	const auto static_index = state.program.info.buffers.at(mem.resource).descriptor_index;
	if (!non_uniform) array_index = ConstantU32(state, static_index);
	MemoryResourceAccess access {.kind             = mem.kind,
	                             .descriptor_index = array_index,
	                             .non_uniform      = non_uniform,
	                             .memory_access    = mem.coherent ? spv::MemoryAccessVolatileMask
	                                                              : spv::MemoryAccessMaskNone};
	access.object_pointer = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpAccessChain, buffer.pointer_type, access.object_pointer,
	                          buffer.variable, array_index);
	if (non_uniform) {
		state.builder.RequireExtension("SPV_EXT_descriptor_indexing");
		state.builder.RequireCapability(spv::CapabilityShaderNonUniform);
		state.builder.RequireCapability(spv::CapabilityStorageBufferArrayNonUniformIndexing);
		state.builder.AddAnnotation(spv::OpDecorate, access.object_pointer, spv::DecorationNonUniform);
		const auto& bindings   = state.program.bindings;
		const auto  data_start = bindings.UsesPushData() ? bindings.push_data_start_dword : 0u;
		const auto word = EmitShaderDataDwordLoadAt(state, EmitAddU32(
		    state, ConstantU32(state, bindings.memory_offset_dword + data_start),
		    Binary(state, spv::OpShiftRightLogical, TypeU32(state), array_index, ConstantU32(state, 2))));
		const auto shift = Binary(state, spv::OpShiftLeftLogical, TypeU32(state),
		    Binary(state, spv::OpBitwiseAnd, TypeU32(state), array_index, ConstantU32(state, 3)),
		    ConstantU32(state, 3));
		access.byte_offset = EmitNative<spv::OpBitFieldUExtract, IR::Type::U32>(
		    state, word, shift, ConstantU32(state, 8));
		access.length = EmitShaderDataDwordLoadAt(state, EmitAddU32(
		    state, ConstantU32(state, bindings.MemorySizeDword() + data_start), array_index));
	} else {
		access.byte_offset = state.memory_byte_offsets[static_index];
		access.length      = state.memory_byte_sizes[static_index];
		const auto track   = state.program.bindings.write_track_dword;
		if (state.program.info.buffers.at(mem.resource).track_writes && track != IR::PushData::NoStart) {
			access.track_base = PackU64(state, EmitShaderDataDwordLoad(state, track + 2u + 2u * static_index),
			                            EmitShaderDataDwordLoad(state, track + 3u + 2u * static_index));
		}
	}
	// storage_buffers[i] views the binding as 1 << i byte elements.
	const auto shift = static_cast<uint32_t>(&buffer - state.storage_buffers.data());
	if (shift != 0u) {
		access.length = Binary(state, spv::OpShiftRightLogical, TypeU32(state), access.length,
		                       ConstantU32(state, shift));
	}
	return access;
}

MemoryResourceAccess PrepareMemoryResourceAccess(EmitterState& state, const IR::MemoryInfo& mem,
                                                 uint32_t array_index) {
	MemoryResourceAccess access {.kind = mem.kind};
	switch (mem.kind) {
		case IR::ResourceKind::Lds:
			EnsureLdsStorage(state);
			access.object_pointer = state.lds_variable;
			access.length         = ConstantU32(state, LdsDwordCount(state));
			return access;
		case IR::ResourceKind::Gds:
			if (state.gds_variable == 0) {
				ExitDescriptorBindingFailure(state, IR::DescriptorBindingKind::Gds, mem.resource,
				                             "GDS binding was not emitted");
			}
			access.object_pointer = state.gds_variable;
			if (state.gds_length == 0) {
				EXIT("GDS length was not prepared at function entry\n");
			}
			access.length = state.gds_length;
			return access;
		case IR::ResourceKind::Scratch:
			if (state.scratch_variable[state.lane_half] == 0) {
				EXIT("scratch storage was not prepared before SPIR-V function emission\n");
			}
			access.object_pointer = state.scratch_variable[state.lane_half];
			access.length         = ConstantU32(state, state.program.scratch_dwords);
			return access;
		case IR::ResourceKind::ScalarAddress:
		case IR::ResourceKind::Flat:
		case IR::ResourceKind::Global:
			EXIT("physical address memory must use the BDA emitter\n");
		case IR::ResourceKind::ScalarBuffer:
		case IR::ResourceKind::Buffer: {
			const auto bits = mem.kind == IR::ResourceKind::Buffer
			                      ? IR::StorageBufferElementBits(state.program, mem) : 32u;
			auto* buffer = &state.storage_buffers[2];
			if (bits == 8u) {
				buffer = &state.storage_buffers[0];
			} else if (bits == 16u) {
				buffer = &state.storage_buffers[1];
			}
			access = PrepareStorageBufferResourceAccess(state, mem, *buffer, array_index);
			access.element_bits = bits;
			return access;
		}
		default: EXIT("unsupported memory resource kind: %u\n", static_cast<unsigned>(mem.kind));
	}
}

uint32_t EmitMemoryElementInBounds(EmitterState& state, const MemoryResourceAccess& access,
                                   uint32_t index) {
	const auto in_bounds = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpULessThan, TypeBool(state), in_bounds, index, access.length);
	return in_bounds;
}

uint32_t EmitStorageElementInBounds(EmitterState& state, const MemoryResourceAccess& access,
                                    uint32_t index) {
	// The descriptor range ends where access.length does.
	if (state.profile.robust_buffer_access && (access.kind == IR::ResourceKind::Buffer ||
	                                           access.kind == IR::ResourceKind::ScalarBuffer)) {
		return ConstantBool(state, true);
	}
	return EmitMemoryElementInBounds(state, access, index);
}

// Sets the write-tracking bit of the guest page of address (a U64 id) where enabled is true.
static void RecordTrackedPage(EmitterState& state, uint32_t address, uint32_t enabled) {
	const auto track   = state.program.bindings.write_track_dword;
	const auto page    = Binary(state, spv::OpShiftRightLogical, TypeU64(state), address, ConstantU64(state, 12u));
	const auto valid = Binary(state, spv::OpLogicalAnd, TypeBool(state), enabled,
	                          Binary(state, spv::OpULessThan, TypeBool(state), page,
	                                 ConstantU64(state, ShaderRecompiler::WriteTrackCoverage >> 12u)));
	EmitIfCondition(state, valid, [&] {
		const auto page32 = Unary(state, spv::OpUConvert, TypeU32(state), page);
		const auto word   = Binary(state, spv::OpShiftRightLogical, TypeU32(state), page32, ConstantU32(state, 5u));
		const auto mask   = Binary(state, spv::OpShiftLeftLogical, TypeU32(state), ConstantU32(state, 1u),
		                           Binary(state, spv::OpBitwiseAnd, TypeU32(state), page32, ConstantU32(state, 31u)));
		const auto bitmap = PackU64(state, EmitShaderDataDwordLoad(state, track), EmitShaderDataDwordLoad(state, track + 1u));
		const auto target = Binary(state, spv::OpIAdd, TypeU64(state), bitmap,
		                           Unary(state, spv::OpUConvert, TypeU64(state),
		                                 Binary(state, spv::OpShiftLeftLogical, TypeU32(state), word, ConstantU32(state, 2u))));
		const auto pointer = Unary(state, spv::OpConvertUToPtr, TypePhysicalU32Pointer(state), target);
		const auto record  = [&](uint32_t bits) {
			// Pages are written many times between downloads: a read hit in the cache skips the
			// atomic once the bits are set.
			const auto current = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpAtomicLoad, TypeU32(state), current, pointer,
			                          ConstantU32(state, spv::ScopeDevice), ConstantU32(state, spv::MemorySemanticsMaskNone));
			const auto missing = Binary(state, spv::OpINotEqual, TypeBool(state),
			                            Binary(state, spv::OpBitwiseAnd, TypeU32(state), current, bits), bits);
			EmitIfCondition(state, missing, [&] {
				state.builder.AddFunction(spv::OpAtomicOr, TypeU32(state), state.builder.AllocateId(), pointer,
				                          ConstantU32(state, spv::ScopeDevice), ConstantU32(state, spv::MemorySemanticsMaskNone),
				                          bits);
			});
		};
		// Lanes of a wave mostly write one bitmap word (128 KB): one atomic for all of them, not
		// one per lane on the same address.
		const auto same = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpGroupNonUniformAllEqual, TypeBool(state), same,
		                          ConstantU32(state, spv::ScopeSubgroup), word);
		EmitIfCondition(state, same, [&] {
			const auto combined = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpGroupNonUniformBitwiseOr, TypeU32(state), combined,
			                          ConstantU32(state, spv::ScopeSubgroup), spv::GroupOperationReduce, mask);
			const auto elect = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpGroupNonUniformElect, TypeBool(state), elect,
			                          ConstantU32(state, spv::ScopeSubgroup));
			EmitIfCondition(state, elect, [&] { record(combined); });
		});
		EmitIfCondition(state, Unary(state, spv::OpLogicalNot, TypeBool(state), same), [&] { record(mask); });
	});
}

void RecordTrackedWriteByte(EmitterState& state, const MemoryResourceAccess& access, uint32_t byte) {
	if (access.track_base == 0u) return;
	const auto address = Binary(state, spv::OpIAdd, TypeU64(state), access.track_base,
	                            Unary(state, spv::OpUConvert, TypeU64(state), byte));
	// The host passes 0 for a binding it marks whole: its pages are downloaded anyway.
	RecordTrackedPage(state, address,
	                  Binary(state, spv::OpINotEqual, TypeBool(state), access.track_base, ConstantU64(state, 0u)));
}

void RecordAddressWrite(EmitterState& state, uint32_t address, uint32_t enabled) {
	const auto track = state.program.bindings.write_track_dword;
	if (track == IR::PushData::NoStart) return;
	// The bitmap's address is 0 when write tracking is not compiled in or the host has none.
	const auto bitmap = PackU64(state, EmitShaderDataDwordLoad(state, track), EmitShaderDataDwordLoad(state, track + 1u));
	RecordTrackedPage(state, address,
	                  Binary(state, spv::OpLogicalAnd, TypeBool(state), enabled,
	                         Binary(state, spv::OpINotEqual, TypeBool(state), bitmap, ConstantU64(state, 0u))));
}

void RecordTrackedWrite(EmitterState& state, const MemoryResourceAccess& access, uint32_t index) {
	if (access.track_base == 0u) return;
	const auto shift = static_cast<uint32_t>(std::countr_zero(std::max(access.element_bits / 8u, 1u)));
	RecordTrackedWriteByte(state, access,
	                       shift == 0u ? index : Binary(state, spv::OpShiftLeftLogical, TypeU32(state), index, ConstantU32(state, shift)));
}

uint32_t EmitMemoryElementPointer(EmitterState& state, const MemoryResourceAccess& access,
                                  uint32_t index) {
	if (access.kind == IR::ResourceKind::Lds || access.kind == IR::ResourceKind::Scratch) {
		const auto storage_class = access.kind == IR::ResourceKind::Scratch
		                               ? spv::StorageClassFunction : state.lds_storage_class;
		if (storage_class == spv::StorageClassStorageBuffer) {
			return EmitStorageBufferElementPointer(
			    state, access, EmitAddU32(state, state.lds_base_dwords, index),
			    TypeStorageBufferElementPointer(state, 32));
		}
		const auto pointer = state.builder.AllocateId();
		if (access.kind == IR::ResourceKind::Lds && state.program.info.shared_int64_atomics) {
			state.builder.AddFunction(spv::OpAccessChain, TypeU32ElementPointer(state, storage_class),
			                          pointer, access.object_pointer, ConstantU32(state, 0), index);
			return pointer;
		}
		state.builder.AddFunction(spv::OpAccessChain, TypeU32ElementPointer(state, storage_class),
		                          pointer, access.object_pointer, index);
		return pointer;
	}
	return EmitStorageBufferElementPointer(state, access, index,
	                                       TypeStorageBufferElementPointer(state, access.element_bits));
}

uint32_t EmitStorageBufferElementPointer(EmitterState& state,
                                         const MemoryResourceAccess& access, uint32_t index,
                                         uint32_t pointer_type) {
	const auto pointer = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpAccessChain, pointer_type, pointer, access.object_pointer,
	                          ConstantU32(state, 0), index);
	if (access.non_uniform) {
		state.builder.AddAnnotation(spv::OpDecorate, pointer, spv::DecorationNonUniform);
	}
	return pointer;
}

static uint32_t EmitTBufferBitcastU32ToI32(EmitterState& state, uint32_t value) {
	const auto ret = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpBitcast, TypeI32(state), ret, value);
	return ret;
}

bool IsSignedFormatComponent(Format::ComponentType type) {
	return type == Format::ComponentType::Sint || type == Format::ComponentType::Snorm ||
	       type == Format::ComponentType::Sscaled;
}

static uint32_t EmitUFloatToF32Bits(EmitterState& state, uint32_t raw, uint32_t bits) {
	const auto mantissa_bits = bits == 11u ? 6u : 5u;
	const auto mantissa_mask = (1u << mantissa_bits) - 1u;
	const auto mantissa =
	    EmitBinaryU32(state, spv::OpBitwiseAnd, raw, ConstantU32(state, mantissa_mask));
	const auto exponent = EmitBinaryU32(
	    state, spv::OpBitwiseAnd,
	    EmitBinaryU32(state, spv::OpShiftRightLogical, raw, ConstantU32(state, mantissa_bits)),
	    ConstantU32(state, 0x1fu));

	const auto exponent_32 = EmitAddU32(state, exponent, ConstantU32(state, 127u - 15u));
	const auto exponent_bits =
	    EmitBinaryU32(state, spv::OpShiftLeftLogical, exponent_32, ConstantU32(state, 23));
	const auto mantissa_bits_32 = EmitBinaryU32(state, spv::OpShiftLeftLogical, mantissa,
	                                            ConstantU32(state, 23u - mantissa_bits));
	const auto normal_bits =
	    EmitBinaryU32(state, spv::OpBitwiseOr, exponent_bits, mantissa_bits_32);
	const auto normal      = EmitBitcastU32ToF32(state, normal_bits);

	const auto special_bits =
	    EmitBinaryU32(state, spv::OpBitwiseOr, ConstantU32(state, 0x7f800000u), mantissa_bits_32);
	const auto special = EmitBitcastU32ToF32(state, special_bits);

	const auto mantissa_f32 = state.builder.AllocateId();
	const auto subnormal    = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpConvertUToF, TypeF32(state), mantissa_f32, mantissa);
	state.builder.AddFunction(
	    spv::OpFMul, TypeF32(state), subnormal, mantissa_f32,
	    ConstantF32Value(state, std::ldexp(1.0f, 1 - 15 - static_cast<int>(mantissa_bits))));

	const auto zero_exp    = EmitCompareU32Constant(state, spv::OpIEqual, exponent, 0);
	const auto special_exp = EmitCompareU32Constant(state, spv::OpIEqual, exponent, 31);
	const auto finite      = EmitTBufferSelectF32(state, zero_exp, subnormal, normal);
	const auto result      = EmitTBufferSelectF32(state, special_exp, special, finite);
	return EmitBitcastF32ToU32(state, result);
}

uint32_t NormalizeFormatComponent(EmitterState& state, const Format::BufferFormatInfo& info,
                                  uint32_t component, uint32_t raw) {
	const auto bits = info.component_bits[component];
	switch (info.type) {
		case Format::ComponentType::Uint:
		case Format::ComponentType::Sint: return raw;
		case Format::ComponentType::Uscaled: {
			const auto value = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpConvertUToF, TypeF32(state), value, raw);
			return EmitBitcastF32ToU32(state, value);
		}
		case Format::ComponentType::Sscaled: {
			const auto signed_raw = EmitTBufferBitcastU32ToI32(state, raw);
			const auto value      = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpConvertSToF, TypeF32(state), value, signed_raw);
			return EmitBitcastF32ToU32(state, value);
		}
		case Format::ComponentType::Unorm: {
			const auto value      = state.builder.AllocateId();
			const auto normalized = state.builder.AllocateId();
			const auto max_value  = static_cast<float>((1u << bits) - 1u);
			state.builder.AddFunction(spv::OpConvertUToF, TypeF32(state), value, raw);
			state.builder.AddFunction(spv::OpFDiv, TypeF32(state), normalized, value,
			                          ConstantF32Value(state, max_value));
			return EmitBitcastF32ToU32(state, normalized);
		}
		case Format::ComponentType::Snorm: {
			const auto signed_raw = EmitTBufferBitcastU32ToI32(state, raw);
			const auto value      = state.builder.AllocateId();
			const auto normalized = state.builder.AllocateId();
			const auto clamped    = state.builder.AllocateId();
			const auto max_value  = static_cast<float>((1u << (bits - 1u)) - 1u);
			state.builder.AddFunction(spv::OpConvertSToF, TypeF32(state), value, signed_raw);
			state.builder.AddFunction(spv::OpFDiv, TypeF32(state), normalized, value,
			                          ConstantF32Value(state, max_value));
			state.builder.AddFunction(spv::OpExtInst, TypeF32(state), clamped, GlslStd450(state),
			                          GLSLstd450FMax, normalized, ConstantF32Value(state, -1.0f));
			return EmitBitcastF32ToU32(state, clamped);
		}
		case Format::ComponentType::Float:
			if (bits == 32u) {
				return raw;
			}
			if (bits == 16u) {
				return EmitBitcastF32ToU32(state, EmitF16BitsToF32(state, raw));
			}
			return EmitUFloatToF32Bits(state, raw, bits);
		default: return raw;
	}
}

// NormalizeFormatComponent for a component type and width known only at run time: every
// conversion is computed and the type selects one, so the result has no branches.
uint32_t NormalizeFormatComponentDynamic(EmitterState& state, uint32_t type, uint32_t bits,
                                         uint32_t unsigned_value, uint32_t signed_value) {
	using Format::ComponentType;
	const auto u32 = TypeU32(state);
	const auto f32 = TypeF32(state);
	const auto is  = [&](ComponentType kind) {
		return EmitCompareU32Constant(state, spv::OpIEqual, type, static_cast<uint32_t>(kind));
	};
	const auto to_float = [&](spv::Op opcode, uint32_t value) {
		const auto result = state.builder.AllocateId();
		state.builder.AddFunction(opcode, f32, result, value);
		return result;
	};
	const auto signed_i32 = EmitTBufferBitcastU32ToI32(state, signed_value);
	const auto unsigned_f = to_float(spv::OpConvertUToF, unsigned_value);
	const auto signed_f   = to_float(spv::OpConvertSToF, signed_i32);
	// Widths of 1..31 keep the shifts defined; the norm types are at most 16 bits wide.
	const auto width = Select(state, u32, EmitCompareU32Constant(state, spv::OpUGreaterThan, bits, 31u),
	                          ConstantU32(state, 31u),
	                          Select(state, u32, EmitCompareU32Constant(state, spv::OpIEqual, bits, 0u),
	                                 ConstantU32(state, 1u), bits));
	const auto max_of = [&](uint32_t magnitude_bits) {
		const auto max_value = EmitBinaryU32(
		    state, spv::OpISub,
		    EmitBinaryU32(state, spv::OpShiftLeftLogical, ConstantU32(state, 1u), magnitude_bits),
		    ConstantU32(state, 1u));
		return to_float(spv::OpConvertUToF, max_value);
	};
	const auto unorm = Binary(state, spv::OpFDiv, f32, unsigned_f, max_of(width));
	const auto snorm_quotient =
	    Binary(state, spv::OpFDiv, f32, signed_f,
	           max_of(EmitBinaryU32(state, spv::OpISub, width, ConstantU32(state, 1u))));
	const auto snorm = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpExtInst, f32, snorm, GlslStd450(state), GLSLstd450FMax,
	                          snorm_quotient, ConstantF32Value(state, -1.0f));
	const auto half  = EmitBitcastF32ToU32(state, EmitF16BitsToF32(state, unsigned_value));
	const auto float_bits = Select(
	    state, u32, EmitCompareU32Constant(state, spv::OpIEqual, bits, 32u), unsigned_value,
	    Select(state, u32, EmitCompareU32Constant(state, spv::OpIEqual, bits, 16u), half,
	           Select(state, u32, EmitCompareU32Constant(state, spv::OpIEqual, bits, 11u),
	                  EmitUFloatToF32Bits(state, unsigned_value, 11u),
	                  EmitUFloatToF32Bits(state, unsigned_value, 10u))));
	auto result = unsigned_value; // Uint (and Unknown, which the caller replaces)
	result = Select(state, u32, is(ComponentType::Sint), signed_value, result);
	result = Select(state, u32, is(ComponentType::Uscaled), EmitBitcastF32ToU32(state, unsigned_f), result);
	result = Select(state, u32, is(ComponentType::Sscaled), EmitBitcastF32ToU32(state, signed_f), result);
	result = Select(state, u32, is(ComponentType::Unorm), EmitBitcastF32ToU32(state, unorm), result);
	result = Select(state, u32, is(ComponentType::Snorm), EmitBitcastF32ToU32(state, snorm), result);
	result = Select(state, u32, is(ComponentType::Float), float_bits, result);
	return result;
}

uint32_t EncodeFormattedStoreComponent(EmitterState& state, const Format::BufferFormatInfo& info,
                                       uint32_t component, uint32_t data, uint32_t data_bits,
                                       UnormRounding rounding) {
	EXIT_IF(rounding != UnormRounding::RoundEven && info.type != Format::ComponentType::Unorm);
	const auto bits = info.component_bits[component];
	if (info.type == Format::ComponentType::Float && bits < 16u) {
		// Truncate to f16, whose bias the unsigned 11/10-bit floats share, and drop mantissa
		// bits; negatives and NaN, whose f16 bits lie above +inf, store zero.
		const auto half = data_bits == 16u ? EmitAndConstant(state, data, 0xffffu)
		                                   : EmitF32BitsToF16RtzBits(state, data);
		return Select(state, TypeU32(state),
		              EmitCompareU32Constant(state, spv::OpUGreaterThan, half, 0x7c00u),
		              ConstantU32(state, 0),
		              EmitBinaryU32(state, spv::OpShiftRightLogical, half,
		                            ConstantU32(state, 15u - bits)));
	}
	if (data_bits == 16u) {
		if (info.type == Format::ComponentType::Uint) {
			data = EmitBitFieldUExtract(state, data, ConstantU32(state, 0), ConstantU32(state, 16));
		} else if (info.type == Format::ComponentType::Sint) {
			data = EmitBitFieldSExtract(state, data, ConstantU32(state, 0), ConstantU32(state, 16));
		} else {
			data = EmitBitCastU32F32(state, EmitF16BitsToF32(state, data));
		}
	}
	if (info.type == Format::ComponentType::Sint && bits < 32u) {
		const auto maximum = (1u << (bits - 1u)) - 1u;
		data = EmitSMax32(state, data, ConstantU32(state, ~maximum));
		data = EmitSMin32(state, data, ConstantU32(state, maximum));
		return Binary(state, spv::OpBitwiseAnd, TypeU32(state), data,
		              ConstantU32(state, (1u << bits) - 1u));
	}
	const bool normalized = info.type == Format::ComponentType::Unorm ||
	                        info.type == Format::ComponentType::Snorm;
	const bool scaled = info.type == Format::ComponentType::Uscaled ||
	                    info.type == Format::ComponentType::Sscaled;
	if (normalized || scaled) {
		// Two-bit packed channels are unsigned even in signed formats.
		const bool is_signed = bits != 2u && (info.type == Format::ComponentType::Snorm ||
		                                      info.type == Format::ComponentType::Sscaled);
		const auto max_value = static_cast<float>((1u << (bits - (is_signed ? 1u : 0u))) - 1u);
		const auto lower = normalized ? (is_signed ? -1.0f : 0.0f)
		                              : (is_signed ? -max_value - 1.0f : 0.0f);
		const auto upper = normalized ? 1.0f : max_value;
		auto value = Select(state, TypeF32(state), EmitClassifyF32Bits(state, data).nan,
		                    ConstantF32Value(state, 0.0f), EmitBitCastF32U32(state, data));
		value = EmitGlsl<GLSLstd450FClamp, IR::Type::F32>(
		    state, value, ConstantF32Value(state, lower), ConstantF32Value(state, upper));
		if (normalized) {
			value = EmitFPMul32(state, value, ConstantF32Value(state, max_value));
			if (rounding == UnormRounding::RoundEven) {
				value = EmitFPRoundEven32(state, value);
			} else if (rounding == UnormRounding::HalfUp) {
				value = EmitFPAdd32(state, value, ConstantF32Value(state, 0.5f));
			}
		}
		// Float-to-integer conversion truncates scaled values toward zero.
		value = Unary(state, is_signed ? spv::OpConvertFToS : spv::OpConvertFToU,
		              is_signed ? TypeI32(state) : TypeU32(state), value);
		return is_signed ? Unary(state, spv::OpBitcast, TypeU32(state), value) : value;
	}
	if (bits == 16u && info.type == Format::ComponentType::Float) {
		const auto pair = EmitCompositeConstructF32x2(
		    state, EmitBitCastF32U32(state, data), ConstantF32Value(state, 0.0f));
		return EmitPackHalf2x16(state, pair);
	}
	return data;
}

uint32_t EncodePackedColorComponent(EmitterState& state, const Format::BufferFormatInfo& info,
                                    uint32_t component, uint32_t data, uint32_t data_bits,
                                    UnormRounding rounding) {
	auto value = EncodeFormattedStoreComponent(state, info, component, data, data_bits, rounding);
	if (info.type == Format::ComponentType::Uint) {
		value = EmitUMin32(state, value,
		                  ConstantU32(state, (1u << info.component_bits[component]) - 1u));
	}
	if (info.component_bit_offset[component] != 0u) {
		value = Binary(state, spv::OpShiftLeftLogical, TypeU32(state), value,
		               ConstantU32(state, info.component_bit_offset[component]));
	}
	return value;
}

spv::Op SpirvAtomicOpcode(IR::ValueOpcode opcode) {
	switch (opcode) {
		case IR::ValueOpcode::SharedAtomicCmpSwap32:
		case IR::ValueOpcode::SharedAtomicCmpSwap64:
		case IR::ValueOpcode::ImageAtomicCompareSwap32:
		case IR::ValueOpcode::BufferAtomicCmpSwap32: return spv::OpAtomicCompareExchange;
		case IR::ValueOpcode::ImageAtomicSwap32:
		case IR::ValueOpcode::ImageAtomicSwap64:
		case IR::ValueOpcode::BufferAtomicSwap32:
		case IR::ValueOpcode::BufferAtomicSwap64:
		case IR::ValueOpcode::SharedAtomicSwap32: return spv::OpAtomicExchange;
		case IR::ValueOpcode::ImageAtomicIAdd32:
		case IR::ValueOpcode::ImageAtomicIAdd64:
		case IR::ValueOpcode::BufferAtomicIAdd32:
		case IR::ValueOpcode::SharedAtomicIAdd64:
		case IR::ValueOpcode::BufferAtomicIAdd64:
		case IR::ValueOpcode::SharedAtomicIAdd32: return spv::OpAtomicIAdd;
		case IR::ValueOpcode::BufferAtomicISub32:
		case IR::ValueOpcode::SharedAtomicISub32: return spv::OpAtomicISub;
		case IR::ValueOpcode::ImageAtomicSMin32:
		case IR::ValueOpcode::BufferAtomicSMin32:
		case IR::ValueOpcode::SharedAtomicSMin32: return spv::OpAtomicSMin;
		case IR::ValueOpcode::ImageAtomicUMin32:
		case IR::ValueOpcode::ImageAtomicUMin64:
		case IR::ValueOpcode::BufferAtomicUMin32:
		case IR::ValueOpcode::BufferAtomicUMin64:
		case IR::ValueOpcode::SharedAtomicUMin32: return spv::OpAtomicUMin;
		case IR::ValueOpcode::ImageAtomicSMax32:
		case IR::ValueOpcode::BufferAtomicSMax32:
		case IR::ValueOpcode::SharedAtomicSMax32: return spv::OpAtomicSMax;
		case IR::ValueOpcode::ImageAtomicUMax32:
		case IR::ValueOpcode::ImageAtomicUMax64:
		case IR::ValueOpcode::BufferAtomicUMax32:
		case IR::ValueOpcode::SharedAtomicUMax32:
		case IR::ValueOpcode::SharedAtomicUMax64: return spv::OpAtomicUMax;
		case IR::ValueOpcode::ImageAtomicAnd32:
		case IR::ValueOpcode::ImageAtomicAnd64:
		case IR::ValueOpcode::BufferAtomicAnd32:
		case IR::ValueOpcode::BufferAtomicAnd64:
		case IR::ValueOpcode::SharedAtomicAnd32: return spv::OpAtomicAnd;
		case IR::ValueOpcode::ImageAtomicOr32:
		case IR::ValueOpcode::ImageAtomicOr64:
		case IR::ValueOpcode::BufferAtomicOr32:
		case IR::ValueOpcode::BufferAtomicOr64:
		case IR::ValueOpcode::SharedAtomicOr64:
		case IR::ValueOpcode::SharedAtomicOr32: return spv::OpAtomicOr;
		case IR::ValueOpcode::ImageAtomicXor32:
		case IR::ValueOpcode::ImageAtomicXor64:
		case IR::ValueOpcode::BufferAtomicXor32:
		case IR::ValueOpcode::SharedAtomicXor32: return spv::OpAtomicXor;
		default: return spv::OpNop;
	}
}

uint32_t EmitAtomicOperation(ValueEmitContext& ctx, const IR::Inst& inst, uint32_t pointer,
                             uint32_t scope) {
	const auto opcode = SpirvAtomicOpcode(inst.GetOpcode());
	const auto old    = ctx.state.builder.AllocateId();
	const bool wide   = inst.GetType() == IR::Type::U64;
	const auto type   = wide ? TypeU64(ctx.state) : TypeU32(ctx.state);
	if (opcode == spv::OpAtomicCompareExchange) {
		auto desired    = ctx.Arg(inst, inst.NumArgs() - 3);
		auto comparator = ctx.Arg(inst, inst.NumArgs() - 2);
		if (inst.GetOpcode() == IR::ValueOpcode::SharedAtomicCmpSwap32) {
			// RDNA2 DS compares DATA and stores DATA2, opposite to BUFFER atomics.
			std::swap(desired, comparator);
		}
		ctx.state.builder.AddFunction(
		    spv::OpAtomicCompareExchange, TypeU32(ctx.state), old, pointer,
		    ConstantU32(ctx.state, scope), ConstantU32(ctx.state, spv::MemorySemanticsMaskNone),
		    ConstantU32(ctx.state, spv::MemorySemanticsMaskNone), desired, comparator);
	} else {
		const auto value = ctx.Arg(inst, inst.NumArgs() - 2);
		ctx.state.builder.AddFunction(opcode, type, old, pointer,
		                              ConstantU32(ctx.state, scope),
		                              ConstantU32(ctx.state, spv::MemorySemanticsMaskNone), value);
	}
	return old;
}

void EmitAtomicMemoryBarrier(EmitterState& state, IR::ResourceKind kind) {
	const auto scope  = kind == IR::ResourceKind::Lds ? spv::ScopeWorkgroup : spv::ScopeDevice;
	const auto memory = [&] {
		switch (kind) {
			case IR::ResourceKind::Lds:
				return state.lds_storage_class == spv::StorageClassStorageBuffer
				           ? spv::MemorySemanticsUniformMemoryMask
				           : spv::MemorySemanticsWorkgroupMemoryMask;
			case IR::ResourceKind::Image: return spv::MemorySemanticsImageMemoryMask;
			default: return spv::MemorySemanticsUniformMemoryMask;
		}
	}();
	state.builder.AddFunction(spv::OpMemoryBarrier, ConstantU32(state, scope),
	                          ConstantU32(state, spv::MemorySemanticsAcquireReleaseMask | memory));
}

namespace {

uint32_t FloatOrderKey(EmitterState& state, uint32_t bits) {
	const auto negative = EmitCompareU32Constant(state, spv::OpINotEqual,
	                                             EmitAndConstant(state, bits, 0x80000000u), 0u);
	const auto negative_key = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpNot, TypeU32(state), negative_key, bits);
	const auto positive_key =
	    EmitBinaryU32(state, spv::OpBitwiseXor, bits, ConstantU32(state, 0x80000000u));
	return EmitSelectValueU32(state, negative, negative_key, positive_key);
}

} // namespace

uint32_t EmitFloatAtomicReplacement(EmitterState& state, uint32_t old, uint32_t source,
                                    bool max_value) {
	struct OrderedBits {
		uint32_t nan;
		uint32_t zero;
		uint32_t key;
	};
	const auto classify = [&](uint32_t bits) {
		const auto cls = EmitClassifyF32Bits(state, bits);
		return OrderedBits {cls.nan, cls.zero, FloatOrderKey(state, bits)};
	};
	const auto source_class = classify(source);
	const auto old_class    = classify(old);
	const auto unordered = EmitLogicalOrBool(
	    state, EmitLogicalOrBool(state, source_class.nan, old_class.nan),
	    EmitLogicalAndBool(state, source_class.zero, old_class.zero));
	const auto compare = state.builder.AllocateId();
	state.builder.AddFunction(max_value ? spv::OpUGreaterThan : spv::OpULessThan, TypeBool(state),
	                          compare, source_class.key, old_class.key);
	return EmitSelectValueU32(
	    state, EmitLogicalAndBool(state, EmitLogicalNotBool(state, unordered), compare), source,
	    old);
}

uint32_t EmitDsFloatAtomicReplacement(EmitterState& state, uint32_t old, uint32_t source,
                                      bool max_value) {
	struct OrderedBits {
		uint32_t nan;
		uint32_t signaling_nan;
		uint32_t key;
	};
	const auto classify = [&](uint32_t bits) {
		const auto abs = EmitAndConstant(state, bits, 0x7fffffffu);
		const auto nan = EmitCompareU32Constant(state, spv::OpUGreaterThan, abs, 0x7f800000u);
		const auto signaling_nan = EmitLogicalAndBool(
		    state, nan, EmitCompareU32Constant(state, spv::OpIEqual,
		                                      EmitAndConstant(state, bits, 0x00400000u), 0u));
		const auto small = EmitCompareU32Constant(state, spv::OpULessThan, abs, 0x00800000u);
		const auto sign = EmitAndConstant(state, bits, 0x80000000u);
		const auto positive_denorm = EmitLogicalAndBool(
		    state, EmitCompareU32Constant(state, spv::OpIEqual, sign, 0u),
		    EmitCompareU32Constant(state, spv::OpINotEqual, abs, 0u));
		// Negative denorms tie with -0; positive denorms tie only with each other.
		const auto small_bits = EmitSelectValueU32(
		    state, positive_denorm, ConstantU32(state, 1u), sign);
		const auto key_bits = EmitSelectValueU32(state, small, small_bits, bits);
		return OrderedBits {nan, signaling_nan, FloatOrderKey(state, key_bits)};
	};
	const auto lhs = classify(old);
	const auto rhs = classify(source);
	const auto choose_source = state.builder.AllocateId();
	state.builder.AddFunction(max_value ? spv::OpUGreaterThan : spv::OpULessThanEqual,
	                          TypeBool(state), choose_source, rhs.key, lhs.key);
	// Keep original bits: ordering denorms does not flush the selected operand.
	auto result = EmitSelectValueU32(state, choose_source, source, old);
	result = EmitSelectValueU32(state, lhs.nan, source, result);
	result = EmitSelectValueU32(state, rhs.nan, old, result);
	result = EmitSelectValueU32(state, rhs.signaling_nan,
	                            EmitOrU32(state, source, ConstantU32(state, 0x00400000u)), result);
	return EmitSelectValueU32(state, lhs.signaling_nan,
	                          EmitOrU32(state, old, ConstantU32(state, 0x00400000u)), result);
}

uint32_t EmitDsSwizzleTargetLane(EmitterState& state, uint32_t subid, uint32_t control) {
	if ((control & 0xc000u) == 0xc000u) {
		const uint32_t mask         = control & 0x1fu;
		const uint32_t rotate       = (control >> 5u) & 0x1fu;
		const uint32_t rotate_delta = (control & 0x400u) != 0u ? ((32u - rotate) & 0x1fu) : rotate;
		const auto     lane         = EmitAndConstant(state, subid, 31);
		const auto     rotated_sum  = EmitAddU32(state, lane, ConstantU32(state, rotate_delta));
		const auto     rotated      = EmitAndConstant(state, rotated_sum, 31);
		const auto     kept         = EmitAndConstant(state, lane, mask);
		const auto     moved        = EmitAndConstant(state, rotated, (~mask) & 31u);
		const auto     combined     = EmitOrU32(state, kept, moved);
		const auto     base         = EmitAndConstant(state, subid, 0xffffffe0u);
		return EmitOrU32(state, base, combined);
	}

	if ((control & 0x8000u) != 0) {
		const auto lane2  = state.builder.AllocateId();
		const auto shift  = state.builder.AllocateId();
		const auto perm0  = state.builder.AllocateId();
		const auto perm   = state.builder.AllocateId();
		const auto base   = state.builder.AllocateId();
		const auto target = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpBitwiseAnd, TypeU32(state), lane2, subid,
		                          ConstantU32(state, 3));
		state.builder.AddFunction(spv::OpShiftLeftLogical, TypeU32(state), shift, lane2,
		                          ConstantU32(state, 1));
		state.builder.AddFunction(spv::OpShiftRightLogical, TypeU32(state), perm0,
		                          ConstantU32(state, control), shift);
		state.builder.AddFunction(spv::OpBitwiseAnd, TypeU32(state), perm, perm0,
		                          ConstantU32(state, 3));
		state.builder.AddFunction(spv::OpBitwiseAnd, TypeU32(state), base, subid,
		                          ConstantU32(state, 0xfffffffcu));
		state.builder.AddFunction(spv::OpBitwiseOr, TypeU32(state), target, base, perm);
		return target;
	}

	const auto lane   = state.builder.AllocateId();
	const auto masked = state.builder.AllocateId();
	const auto ored   = state.builder.AllocateId();
	const auto xored  = state.builder.AllocateId();
	const auto base   = state.builder.AllocateId();
	const auto target = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpBitwiseAnd, TypeU32(state), lane, subid,
	                          ConstantU32(state, 31));
	state.builder.AddFunction(spv::OpBitwiseAnd, TypeU32(state), masked, lane,
	                          ConstantU32(state, control & 0x1fu));
	state.builder.AddFunction(spv::OpBitwiseOr, TypeU32(state), ored, masked,
	                          ConstantU32(state, (control >> 5u) & 0x1fu));
	state.builder.AddFunction(spv::OpBitwiseXor, TypeU32(state), xored, ored,
	                          ConstantU32(state, (control >> 10u) & 0x1fu));
	state.builder.AddFunction(spv::OpBitwiseAnd, TypeU32(state), base, subid,
	                          ConstantU32(state, 0xffffffe0u));
	state.builder.AddFunction(spv::OpBitwiseOr, TypeU32(state), target, base, xored);
	return target;
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter
