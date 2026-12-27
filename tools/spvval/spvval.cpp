// Validates SPIR-V binaries (Vulkan 1.3) with the SPIRV-Tools the emulator links. usage: spvval a.spv [b.spv ...]
#include <spirv-tools/libspirv.hpp>
#include <cstdio>
#include <vector>
int main(int argc, char** argv) {
	int bad = 0;
	for (int i = 1; i < argc; ++i) {
		std::vector<uint32_t> words;
		if (FILE* f = std::fopen(argv[i], "rb")) {
			uint32_t w;
			while (std::fread(&w, 4, 1, f) == 1) words.push_back(w);
			std::fclose(f);
		}
		spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
		std::string msg;
		tools.SetMessageConsumer([&](spv_message_level_t, const char*, const spv_position_t& p, const char* m) {
			if (msg.empty()) msg = std::to_string(p.index) + ": " + m;
		});
		spvtools::ValidatorOptions opt;
		opt.SetAllowOffsetTextureOperand(true);
		if (!tools.Validate(words.data(), words.size(), opt)) {
			++bad;
			std::printf("INVALID %s: %s\n", argv[i], msg.c_str());
		}
	}
	std::printf("%d of %d invalid\n", bad, argc - 1);
	return bad != 0;
}
