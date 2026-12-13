#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <span>
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInstructions.h"

namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter {
namespace {

uint32_t MeshArray(EmitterState& state, spv::StorageClass storage, uint32_t type, uint32_t count) {
	const auto array = state.builder.Type(spv::OpTypeArray, type, ConstantU32(state, count));
	return state.builder.DefineGlobalVariable(TypePointer(state, storage, array), storage);
}

uint32_t MeshElement(EmitterState& state, uint32_t variable, spv::StorageClass storage,
                     uint32_t type, uint32_t index) {
	const auto pointer = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpAccessChain, TypePointer(state, storage, type), pointer,
	                          variable, index);
	return pointer;
}

uint32_t MeshLoad(EmitterState& state, uint32_t variable, spv::StorageClass storage, uint32_t type,
                  uint32_t index) {
	const auto pointer = MeshElement(state, variable, storage, type, index);
	const auto value   = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpLoad, type, value, pointer);
	return value;
}

uint32_t MeshOutputType(EmitterState& state, IR::StageOutputKind kind) {
	switch (kind) {
		case IR::StageOutputKind::Layer: return TypeU32(state);
		case IR::StageOutputKind::ClipDistance:
		case IR::StageOutputKind::CullDistance: return TypeF32(state);
		case IR::StageOutputKind::Position:
		case IR::StageOutputKind::Parameter: return TypeF32Vector(state, 4);
		default: EXIT("unsupported mesh output kind=%u\n", static_cast<uint32_t>(kind));
	}
}

uint32_t MeshPrimitiveType(EmitterState& state) {
	const auto size = state.input_info.vertex->mesh.output_primitive_size;
	return size == 1u ? TypeU32(state) : TypeU32Vector(state, size);
}

} // namespace

void DefineMeshOutputs(EmitterState& state, uint32_t clip_distance_count,
                       uint32_t cull_distance_count) {
	const auto& mesh = state.input_info.vertex->mesh;
	for (auto& output: state.outputs) {
		const auto type = MeshOutputType(state, output.kind);
		const bool clip = output.kind == IR::StageOutputKind::ClipDistance;
		const bool cull = output.kind == IR::StageOutputKind::CullDistance;
		auto& variable = clip ? state.clip_distance_variable
		                 : cull ? state.cull_distance_variable : output.variable_id;
		if (variable == 0) {
			const auto element_type = clip || cull
			                              ? state.builder.Type(spv::OpTypeArray, type,
			                                                   ConstantU32(state, clip ? clip_distance_count
			                                                                           : cull_distance_count))
			                              : type;
			variable = MeshArray(state, spv::StorageClassOutput, element_type,
			                     output.kind == IR::StageOutputKind::Layer ? mesh.max_primitives
			                                                             : mesh.max_vertices);
			state.interface_variables.push_back(variable);
			state.builder.AddName(variable, output.debug_name.c_str());
			if (output.kind == IR::StageOutputKind::Parameter) {
				state.builder.AddAnnotation(spv::OpDecorate, variable,
				                            spv::DecorationLocation, output.location);
			} else {
				const auto builtin = clip ? spv::BuiltInClipDistance
				                     : cull ? spv::BuiltInCullDistance
				                     : output.kind == IR::StageOutputKind::Layer ? spv::BuiltInLayer
				                                                                 : spv::BuiltInPosition;
				state.builder.AddAnnotation(spv::OpDecorate, variable, spv::DecorationBuiltIn, builtin);
			}
			if (output.kind == IR::StageOutputKind::Layer) {
				state.builder.AddAnnotation(spv::OpDecorate, variable, spv::DecorationPerPrimitiveEXT);
			}
		}
		output.variable_id = variable;
		// Only Layer is read by another invocation, through the primitive's provoking vertex.
		const bool shared = output.kind == IR::StageOutputKind::Layer;
		output.mesh_data_variable =
		    MeshArray(state, shared ? spv::StorageClassWorkgroup : spv::StorageClassPrivate, type,
		              shared ? mesh.max_vertices : state.lane_count);
	}
	state.mesh_allocation = MeshArray(state, spv::StorageClassWorkgroup, TypeU32(state), 2);
	state.mesh_primitive_data[0] =
	    MeshArray(state, spv::StorageClassPrivate, TypeU32(state), state.lane_count);
	state.mesh_primitives = MeshArray(state, spv::StorageClassOutput, MeshPrimitiveType(state),
	                                  mesh.max_primitives);
	const auto per_primitive = [&](uint32_t type, spv::BuiltIn builtin) {
		const auto variable = MeshArray(state, spv::StorageClassOutput, type, mesh.max_primitives);
		state.interface_variables.push_back(variable);
		state.builder.AddAnnotation(spv::OpDecorate, variable, spv::DecorationBuiltIn, builtin);
		state.builder.AddAnnotation(spv::OpDecorate, variable, spv::DecorationPerPrimitiveEXT);
		return variable;
	};
	state.mesh_cull = per_primitive(TypeBool(state), spv::BuiltInCullPrimitiveEXT);
	if (mesh.output_primitive_id) {
		state.mesh_primitive_data[1] =
		    MeshArray(state, spv::StorageClassPrivate, TypeU32(state), state.lane_count);
		state.mesh_primitive_id = per_primitive(TypeI32(state), spv::BuiltInPrimitiveId);
	}
	state.interface_variables.push_back(state.mesh_primitives);
	constexpr spv::BuiltIn indices[] = {spv::BuiltInPrimitivePointIndicesEXT,
	                                    spv::BuiltInPrimitiveLineIndicesEXT,
	                                    spv::BuiltInPrimitiveTriangleIndicesEXT};
	state.builder.AddAnnotation(spv::OpDecorate, state.mesh_primitives, spv::DecorationBuiltIn,
	                            indices[mesh.output_primitive_size - 1u]);
}

uint32_t MeshOutputPointer(EmitterState& state, IR::StageOutputKind kind, uint32_t index) {
	const auto output = std::ranges::find_if(state.outputs, [=](const OutputBinding& binding) {
		return binding.kind == kind && binding.index == index;
	});
	if (output == state.outputs.end()) {
		EXIT("mesh export has no output binding: kind=%u index=%u\n", static_cast<uint32_t>(kind),
		     index);
	}
	const bool shared = kind == IR::StageOutputKind::Layer;
	return MeshElement(
	    state, output->mesh_data_variable,
	    shared ? spv::StorageClassWorkgroup : spv::StorageClassPrivate, MeshOutputType(state, kind),
	    shared ? EmitLocalInvocationIndex(state) : ConstantU32(state, state.lane_half));
}

uint32_t MeshPrimitivePointer(EmitterState& state, uint32_t component) {
	return MeshElement(state, state.mesh_primitive_data[component], spv::StorageClassPrivate, TypeU32(state),
	                   ConstantU32(state, state.lane_half));
}

void EmitMeshAllocate(ValueEmitContext& ctx, const IR::Inst& inst) {
	auto&      state = ctx.state;
	const auto first = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), first,
	                          EmitLocalInvocationIndex(state), ConstantU32(state, 0));
	EmitIfCondition(state, first, [&] {
		const auto allocation = ctx.Arg(inst, 0);
		for (uint32_t field = 0; field < 2; field++) {
			const auto value = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpBitFieldUExtract, TypeU32(state), value, allocation,
			                          ConstantU32(state, field * 12u),
			                          ConstantU32(state, field == 0 ? 10u : 11u));
			const auto pointer =
			    MeshElement(state, state.mesh_allocation, spv::StorageClassWorkgroup,
			                TypeU32(state), ConstantU32(state, field));
			state.builder.AddFunction(spv::OpStore, pointer, value);
		}
		if (const auto counters = DiagMeshCounterAddress(); counters != 0) {
			// [diag] Allocations executed (counter 4), OR (5) and maximum (6) of their m0.
			const struct {
				uint32_t   offset;
				spv::Op    op;
				uint32_t   value;
			} all_updates[] = {{4u, spv::OpAtomicIAdd, ConstantU32(state, 1)},
			                   {5u, spv::OpAtomicOr, allocation},
			                   {6u, spv::OpAtomicUMax, allocation},
			                   {7u, spv::OpAtomicUMax, allocation},
			                   {8u, spv::OpAtomicOr, allocation},
			                   {9u, spv::OpAtomicIAdd, ConstantU32(state, 1)}};
			// [diag] KYTY_DIAG_MESH_ALLOC_HASH (hex): that shader also adds to counters 7-9.
			static const uint64_t alloc_hash = [] {
				const char* value = std::getenv("KYTY_DIAG_MESH_ALLOC_HASH");
				return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
			}();
			const auto updates = std::span(all_updates).first(
			    alloc_hash != 0 && state.program.shader_hash == alloc_hash ? 6u : 3u);
			for (const auto& update: updates) {
				const auto counter = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpConvertUToPtr, TypePhysicalU32Pointer(state), counter,
				                          ConstantU64(state, counters + update.offset * sizeof(uint32_t)));
				state.builder.AddFunction(update.op, TypeU32(state), state.builder.AllocateId(), counter,
				                          ConstantU32(state, spv::ScopeDevice), ConstantU32(state, 0), update.value);
			}
		}
	});
}

// [diag] Execution probe: invocation 0 counts its visit (counter 16 + index) and ORs a register
// value into counter 32 + index (KYTY_DIAG_MESH_PROBE_PCS).
void EmitDiagProbe(ValueEmitContext& ctx, const IR::Inst& inst) {
	auto&      state    = ctx.state;
	const auto counters = DiagMeshCounterAddress();
	if (counters == 0) return;
	const auto index = inst.Arg(0).U32();
	const auto value = ctx.Arg(inst, 1);
	const auto first = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), first, EmitLocalInvocationIndex(state),
	                          ConstantU32(state, 0));
	EmitIfCondition(state, first, [&] {
		const struct {
			uint32_t offset;
			spv::Op  op;
			uint32_t value;
		} updates[] = {{16u + index, spv::OpAtomicIAdd, ConstantU32(state, 1)},
		               {32u + index, spv::OpAtomicOr, value}};
		for (const auto& update: updates) {
			const auto pointer = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpConvertUToPtr, TypePhysicalU32Pointer(state), pointer,
			                          ConstantU64(state, counters + update.offset * sizeof(uint32_t)));
			state.builder.AddFunction(update.op, TypeU32(state), state.builder.AllocateId(), pointer,
			                          ConstantU32(state, spv::ScopeDevice), ConstantU32(state, 0), update.value);
		}
	});
}

// Whether any component of a position is NaN or infinite.
static uint32_t EmitInvalidPosition(EmitterState& state, uint32_t position) {
	auto invalid = ConstantBool(state, false);
	for (uint32_t i = 0; i < 4; i++) {
		const auto component = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpCompositeExtract, TypeF32(state), component, position, i);
		for (const auto op: {spv::OpIsNan, spv::OpIsInf}) {
			const auto test = state.builder.AllocateId();
			state.builder.AddFunction(op, TypeBool(state), test, component);
			invalid = Binary(state, spv::OpLogicalOr, TypeBool(state), invalid, test);
		}
	}
	return invalid;
}

// [diag] With KYTY_DIAG_MESH_COUNT: per-vertex position checks, counted per subgroup. Counters
// 48-51 (task draws) and 52-55 (direct mesh draws): vertices, NaN/Inf component, w <= 0, and
// |x| or |y| beyond 16 w (far outside the screen).
static void EmitDiagPositionChecks(EmitterState& state, uint32_t position) {
	const auto counters = DiagMeshCounterAddress();
	if (counters == 0) return;
	state.builder.RequireCapability(spv::CapabilityGroupNonUniform);
	state.builder.RequireCapability(spv::CapabilityGroupNonUniformArithmetic);
	const auto f32       = TypeF32(state);
	const auto boolean   = TypeBool(state);
	uint32_t   component[4];
	for (uint32_t i = 0; i < 4; i++) {
		component[i] = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpCompositeExtract, f32, component[i], position, i);
	}
	auto invalid = ConstantBool(state, false);
	for (uint32_t i = 0; i < 4; i++) {
		for (const auto op: {spv::OpIsNan, spv::OpIsInf}) {
			const auto test = state.builder.AllocateId();
			state.builder.AddFunction(op, boolean, test, component[i]);
			invalid = Binary(state, spv::OpLogicalOr, boolean, invalid, test);
		}
	}
	const auto w        = component[3];
	const auto behind   = Binary(state, spv::OpFOrdLessThanEqual, boolean, w, ConstantF32Value(state, 0.0f));
	const auto limit    = Binary(state, spv::OpFMul, f32, w, ConstantF32Value(state, 16.0f));
	const auto negative = Binary(state, spv::OpFMul, f32, w, ConstantF32Value(state, -16.0f));
	auto       far      = ConstantBool(state, false);
	for (uint32_t i = 0; i < 2; i++) {
		far = Binary(state, spv::OpLogicalOr, boolean, far,
		             Binary(state, spv::OpFOrdGreaterThan, boolean, component[i], limit));
		far = Binary(state, spv::OpLogicalOr, boolean, far,
		             Binary(state, spv::OpFOrdLessThan, boolean, component[i], negative));
	}
	far = Binary(state, spv::OpLogicalAnd, boolean, far,
	             Binary(state, spv::OpFOrdGreaterThan, boolean, w, ConstantF32Value(state, 0.0f)));
	const uint32_t base  = state.input_info.vertex->indirect_draw ? 48u : 52u;
	const uint32_t flags[] = {ConstantBool(state, true), invalid, behind, far};
	const auto     elect = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpGroupNonUniformElect, boolean, elect, ConstantU32(state, spv::ScopeSubgroup));
	uint32_t sums[4];
	for (uint32_t i = 0; i < 4; i++) {
		const auto one = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpSelect, TypeU32(state), one, flags[i], ConstantU32(state, 1),
		                          ConstantU32(state, 0));
		sums[i] = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpGroupNonUniformIAdd, TypeU32(state), sums[i],
		                          ConstantU32(state, spv::ScopeSubgroup), spv::GroupOperationReduce, one);
	}
	EmitIfCondition(state, elect, [&] {
		for (uint32_t i = 0; i < 4; i++) {
			const auto pointer = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpConvertUToPtr, TypePhysicalU32Pointer(state), pointer,
			                          ConstantU64(state, counters + (base + i) * sizeof(uint32_t)));
			state.builder.AddFunction(spv::OpAtomicIAdd, TypeU32(state), state.builder.AllocateId(), pointer,
			                          ConstantU32(state, spv::ScopeDevice), ConstantU32(state, 0), sums[i]);
		}
	});
}

void EmitMeshEntryPoint(EmitterState& state) {
	state.builder.AddFunction(spv::OpFunction, TypeVoid(state), state.main_func,
	                          spv::FunctionControlMaskNone, TypeFunction(state));
	EmitLabel(state, state.builder.AllocateId());
	// Workgroup memory starts undefined: a workgroup whose guest code never allocates outputs
	// must report zero vertices and primitives, not whatever the slots held. The barrier orders
	// these stores before the guest's own allocation store.
	state.lane_half  = 0;
	// The PS5 rasterizer discards a primitive with a NaN or infinite vertex position, and guest
	// shaders use that to cull; Vulkan leaves it undefined, and AMD can turn such primitives into
	// huge ones that time the GPU out. Vertices mark invalid positions in a workgroup bit mask for
	// the primitive stores below. KYTY_MESH_CULL_INVALID_POSITION=0 disables this.
	static const bool cull_invalid = [] {
		const char* value = std::getenv("KYTY_MESH_CULL_INVALID_POSITION");
		return value == nullptr || value[0] != '0';
	}();
	const auto position_output = std::ranges::find_if(state.outputs, [](const OutputBinding& output) {
		return output.kind == IR::StageOutputKind::Position && output.index == 0;
	});
	const auto max_vertices     = state.input_info.vertex->mesh.max_vertices;
	const auto invalid_words    = (max_vertices + 31u) / 32u;
	uint32_t   invalid_vertices = 0;
	if (cull_invalid && position_output != state.outputs.end()) {
		invalid_vertices = MeshArray(state, spv::StorageClassWorkgroup, TypeU32(state), invalid_words);
	}
	const auto first = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), first, EmitLocalInvocationIndex(state),
	                          ConstantU32(state, 0));
	EmitIfCondition(state, first, [&] {
		for (uint32_t field = 0; field < 2; field++) {
			state.builder.AddFunction(spv::OpStore,
			                          MeshElement(state, state.mesh_allocation, spv::StorageClassWorkgroup,
			                                      TypeU32(state), ConstantU32(state, field)),
			                          ConstantU32(state, 0));
		}
		for (uint32_t word = 0; invalid_vertices != 0 && word < invalid_words; word++) {
			state.builder.AddFunction(spv::OpStore,
			                          MeshElement(state, invalid_vertices, spv::StorageClassWorkgroup,
			                                      TypeU32(state), ConstantU32(state, word)),
			                          ConstantU32(state, 0));
		}
	});
	EmitBarrier(state);
	state.builder.AddFunction(spv::OpFunctionCall, TypeVoid(state), state.builder.AllocateId(),
	                          state.mesh_guest_func);
	if (invalid_vertices != 0) {
		for (uint32_t half = 0; half < state.lane_count; half++) {
			state.lane_half  = half;
			const auto index = EmitLocalInvocationIndex(state);
			const auto owned = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpULessThan, TypeBool(state), owned, index,
			                          ConstantU32(state, max_vertices));
			EmitIfCondition(state, owned, [&] {
				const auto position =
				    MeshLoad(state, position_output->mesh_data_variable, spv::StorageClassPrivate,
				             MeshOutputType(state, IR::StageOutputKind::Position), ConstantU32(state, half));
				EmitIfCondition(state, EmitInvalidPosition(state, position), [&] {
					const auto word = Binary(state, spv::OpShiftRightLogical, TypeU32(state), index,
					                         ConstantU32(state, 5));
					const auto bit  = Binary(state, spv::OpShiftLeftLogical, TypeU32(state), ConstantU32(state, 1),
					                         Binary(state, spv::OpBitwiseAnd, TypeU32(state), index,
					                                ConstantU32(state, 31)));
					state.builder.AddFunction(
					    spv::OpAtomicOr, TypeU32(state), state.builder.AllocateId(),
					    MeshElement(state, invalid_vertices, spv::StorageClassWorkgroup, TypeU32(state), word),
					    ConstantU32(state, spv::ScopeWorkgroup), ConstantU32(state, 0), bit);
				});
			});
		}
		state.lane_half = 0;
	}
	// All guest waves finish before the uniform Vulkan allocation and output stores.
	EmitBarrier(state);
	// OpSetMeshOutputsEXT counts above the declared OutputVertices / OutputPrimitivesEXT are
	// undefined behavior; the guest's 10- and 11-bit fields can exceed them, and some drivers
	// (AMD) hang the GPU on it. Clamp to what the shader declared.
	const auto& mesh_limits = state.input_info.vertex->mesh;
	const auto vertices   = EmitUMin32(state,
	                                   MeshLoad(state, state.mesh_allocation, spv::StorageClassWorkgroup,
	                                            TypeU32(state), ConstantU32(state, 0)),
	                                   ConstantU32(state, mesh_limits.max_vertices));
	const auto allocated_primitives =
	    EmitUMin32(state,
	               MeshLoad(state, state.mesh_allocation, spv::StorageClassWorkgroup, TypeU32(state),
	                        ConstantU32(state, 1)),
	               ConstantU32(state, mesh_limits.max_primitives));
	// Primitives without any vertex have nothing valid to index.
	const auto no_vertices = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), no_vertices, vertices, ConstantU32(state, 0));
	const auto primitives = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpSelect, TypeU32(state), primitives, no_vertices, ConstantU32(state, 0),
	                          allocated_primitives);
	state.builder.AddFunction(spv::OpSetMeshOutputsEXT, vertices,
	                          primitives); // OpSetMeshOutputsEXT
	if (const auto counters = DiagMeshCounterAddress(); counters != 0) {
		// [diag] Invocation 0 adds this workgroup's output to the counters.
		const auto first = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpIEqual, TypeBool(state), first, EmitLocalInvocationIndex(state),
		                          ConstantU32(state, 0));
		EmitIfCondition(state, first, [&] {
			const auto empty = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpIEqual, TypeBool(state), empty, primitives, ConstantU32(state, 0));
			const auto empty_count = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpSelect, TypeU32(state), empty_count, empty, ConstantU32(state, 1),
			                          ConstantU32(state, 0));
			const uint32_t values[] = {primitives, ConstantU32(state, 1), empty_count, vertices};
			for (uint32_t index = 0; index < 4; index++) {
				const auto pointer = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpConvertUToPtr, TypePhysicalU32Pointer(state), pointer,
				                          ConstantU64(state, counters + index * sizeof(uint32_t)));
				state.builder.AddFunction(spv::OpAtomicIAdd, TypeU32(state), state.builder.AllocateId(), pointer,
				                          ConstantU32(state, spv::ScopeDevice), ConstantU32(state, 0),
				                          values[index]);
			}
		});
	}
	for (uint32_t half = 0; half < state.lane_count; half++) {
		state.lane_half      = half;
		const auto index     = EmitLocalInvocationIndex(state);
		const auto is_vertex = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpULessThan, TypeBool(state), is_vertex, index, vertices);
		EmitIfCondition(state, is_vertex, [&] {
			for (const auto& output: state.outputs) {
				if (output.kind == IR::StageOutputKind::Layer) {
					continue;
				}
				const auto type  = MeshOutputType(state, output.kind);
				auto       value =
				    MeshLoad(state, output.mesh_data_variable, spv::StorageClassPrivate, type,
				             ConstantU32(state, half));
				// [diag] KYTY_DIAG_TASK_ZERO_PARAMS=1: task-draw mesh shaders pass zero in every
				// parameter output; positions are unchanged.
				static const bool zero_params = [] {
					const char* setting = std::getenv("KYTY_DIAG_TASK_ZERO_PARAMS");
					return setting != nullptr && setting[0] == '1';
				}();
				if (zero_params && state.input_info.vertex->indirect_draw &&
				    output.kind == IR::StageOutputKind::Parameter) {
					const auto zero = ConstantF32Value(state, 0.0f);
					const std::array zeros {zero, zero, zero, zero};
					value = state.builder.Constant(spv::OpConstantComposite, type, std::span(zeros));
				}
				if (output.kind == IR::StageOutputKind::Position && output.index == 0) {
					EmitDiagPositionChecks(state, value);
				}
				uint32_t pointer;
				if (output.kind == IR::StageOutputKind::ClipDistance ||
				    output.kind == IR::StageOutputKind::CullDistance) {
					pointer = state.builder.AllocateId();
					state.builder.AddFunction(
					    spv::OpAccessChain, TypePointer(state, spv::StorageClassOutput, type), pointer,
					    output.variable_id, index, ConstantU32(state, output.index));
				} else {
					pointer = MeshElement(state, output.variable_id, spv::StorageClassOutput, type, index);
				}
				state.builder.AddFunction(spv::OpStore, pointer, value);
			}
		});
		const auto is_primitive = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpULessThan, TypeBool(state), is_primitive, index,
		                          primitives);
		EmitIfCondition(state, is_primitive, [&] {
			const auto packed = MeshLoad(state, state.mesh_primitive_data[0], spv::StorageClassPrivate,
			                             TypeU32(state), ConstantU32(state, half));
			const auto size = state.input_info.vertex->mesh.output_primitive_size;
			const auto type = MeshPrimitiveType(state);
			uint32_t   vertex[3] {};
			for (uint32_t component = 0; component < size; component++) {
				vertex[component] = state.builder.AllocateId();
				state.builder.AddFunction(
				    spv::OpBitFieldUExtract, TypeU32(state), vertex[component], packed,
				    ConstantU32(state, component * 10u), ConstantU32(state, 9));
			}
			// A vertex index at or past the allocated vertex count is undefined in Vulkan; AMD
			// faults on it. Such a primitive is culled, and its indices clamped to vertex 0.
			auto out_of_range = ConstantBool(state, false);
			for (uint32_t component = 0; component < size; component++) {
				const auto beyond = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpUGreaterThanEqual, TypeBool(state), beyond,
				                          vertex[component], vertices);
				const auto any = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), any, out_of_range, beyond);
				out_of_range = any;
				const auto clamped = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpSelect, TypeU32(state), clamped, beyond,
				                          ConstantU32(state, 0), vertex[component]);
				vertex[component] = clamped;
			}
			auto primitive = vertex[0];
			if (size > 1u) {
				primitive = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpCompositeConstruct, type, primitive,
				                          std::span<const uint32_t>(vertex, size));
			}
			state.builder.AddFunction(
			    spv::OpStore,
			    MeshElement(state, state.mesh_primitives, spv::StorageClassOutput, type, index),
			    primitive);
			if (state.mesh_primitive_id) {
				const auto payload = MeshLoad(state, state.mesh_primitive_data[1], spv::StorageClassPrivate,
				                              TypeU32(state), ConstantU32(state, half));
				const auto id = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpBitcast, TypeI32(state), id, payload);
				state.builder.AddFunction(spv::OpStore,
				                          MeshElement(state, state.mesh_primitive_id, spv::StorageClassOutput,
				                                      TypeI32(state), index), id);
			}
			const auto null_bit =
			    EmitBinaryU32(state, spv::OpBitwiseAnd, packed, ConstantU32(state, 0x80000000u));
			const auto null_primitive = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpINotEqual, TypeBool(state), null_primitive, null_bit,
			                          ConstantU32(state, 0));
			auto culled = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), culled, null_primitive,
			                          out_of_range);
			if (invalid_vertices != 0) {
				for (uint32_t component = 0; component < size; component++) {
					const auto word = MeshLoad(state, invalid_vertices, spv::StorageClassWorkgroup, TypeU32(state),
					                           Binary(state, spv::OpShiftRightLogical, TypeU32(state),
					                                  vertex[component], ConstantU32(state, 5)));
					const auto bit = Binary(state, spv::OpBitwiseAnd, TypeU32(state),
					                        Binary(state, spv::OpShiftRightLogical, TypeU32(state), word,
					                               Binary(state, spv::OpBitwiseAnd, TypeU32(state),
					                                      vertex[component], ConstantU32(state, 31))),
					                        ConstantU32(state, 1));
					culled = Binary(state, spv::OpLogicalOr, TypeBool(state), culled,
					                Binary(state, spv::OpINotEqual, TypeBool(state), bit, ConstantU32(state, 0)));
				}
			}
			// [diag] KYTY_DIAG_TASK_CULL=1: task-draw mesh shaders run unchanged but cull every
			// primitive, so nothing of theirs reaches rasterization.
			static const bool task_cull = [] {
				const char* value = std::getenv("KYTY_DIAG_TASK_CULL");
				return value != nullptr && value[0] == '1';
			}();
			if (task_cull && state.input_info.vertex->indirect_draw) culled = ConstantBool(state, true);
			state.builder.AddFunction(spv::OpStore,
			                          MeshElement(state, state.mesh_cull, spv::StorageClassOutput,
			                                      TypeBool(state), index),
			                          culled);
			for (const auto& output: state.outputs) {
				if (output.kind != IR::StageOutputKind::Layer) {
					continue;
				}
				const auto layer = MeshLoad(state, output.mesh_data_variable,
				                            spv::StorageClassWorkgroup, TypeU32(state),
				                            vertex[state.input_info.vertex->mesh.provoking_vertex]);
				const auto pointer = MeshElement(state, output.variable_id, spv::StorageClassOutput,
				                                 TypeU32(state), index);
				state.builder.AddFunction(spv::OpStore, pointer, layer);
			}
		});
	}
	state.lane_half = 0;
	state.builder.AddFunction(spv::OpReturn);
	state.builder.AddFunction(spv::OpFunctionEnd);
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter

namespace Libs::Graphics::ShaderRecompiler {
namespace {
std::atomic<uint64_t> g_diag_mesh_counter_address {0};
} // namespace
void SetDiagMeshCounterAddress(uint64_t address) { g_diag_mesh_counter_address = address; }
uint64_t DiagMeshCounterAddress() { return g_diag_mesh_counter_address; }
} // namespace Libs::Graphics::ShaderRecompiler
