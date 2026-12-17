#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SAMPLERCACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SAMPLERCACHE_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/threads.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shaderBindings.h"

#include <array>
#include <cstddef>
#include <unordered_map>

namespace Libs::Graphics {

struct GraphicContext;

class SamplerCache {
public:
	explicit SamplerCache(GraphicContext& graphics): m_graphics(graphics) {
		EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	}
	~SamplerCache();
	KYTY_CLASS_NO_COPY(SamplerCache);

	vk::Sampler GetSampler(const ShaderSamplerResource& r, bool integer_border);

private:
	using SamplerKey = std::array<uint32_t, 5>;

	struct SamplerKeyHash {
		std::size_t operator()(const SamplerKey& key) const {
			// Every input bit must reach the low bits: the map picks buckets by them, and sampler
			// descriptors often differ only in high fields (LOD range, bias), which piled up in a few
			// buckets with the old combine (lookups became list walks as the map grew).
			uint64_t hash = 0x9e3779b97f4a7c15ull;
			for (auto value: key) {
				hash = (hash ^ value) * 0xff51afd7ed558ccdull;
				hash ^= hash >> 32u;
			}
			hash *= 0xc4ceb9fe1a85ec53ull;
			hash ^= hash >> 29u;
			return static_cast<std::size_t>(hash);
		}
	};

	GraphicContext&                                             m_graphics;
	std::unordered_map<SamplerKey, vk::Sampler, SamplerKeyHash> m_samplers;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SAMPLERCACHE_H_
