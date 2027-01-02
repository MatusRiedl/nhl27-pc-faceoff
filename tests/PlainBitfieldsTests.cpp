// SPIR-V bit field instructions as shifts and masks (graphics/shader/plainBitfields.h). 1. A small module is run
// before and after the change, with the same inputs. 2. Every .spv file of a folder (KYTY_DBG_DUMP_ALL_SPIRV) is
// changed and checked by the SPIR-V validator.
#include "graphics/shader/plainBitfields.h"

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <spirv-tools/libspirv.hpp>
#include <vector>

namespace {

int g_failed = 0;

void Check(bool ok, const char* what) {
	if (!ok) {
		std::printf("FAILED: %s\n", what);
		g_failed++;
	}
}

using Words = std::vector<uint32_t>;

int Count(const Words& code, uint32_t op) {
	int n = 0;
	for (size_t at = 5; at < code.size(); at += code[at] >> 16u) {
		n += (code[at] & 0xffffu) == op ? 1 : 0;
	}
	return n;
}

// Runs the integer instructions in order; returns the value of each id.
std::map<uint32_t, uint32_t> Run(const Words& code, std::map<uint32_t, uint32_t> v) {
	for (size_t at = 5; at < code.size(); at += code[at] >> 16u) {
		const uint32_t* w = &code[at];
		const auto      field = [&](uint32_t o, uint32_t n) { return static_cast<uint32_t>(((uint64_t {1} << n) - 1) << o); };
		switch (w[0] & 0xffffu) {
			case 43: v[w[2]] = w[3]; break;
			case 194: v[w[2]] = v.at(w[3]) >> v.at(w[4]); break;
			case 195: v[w[2]] = static_cast<uint32_t>(static_cast<int32_t>(v.at(w[3])) >> v.at(w[4])); break;
			case 196: v[w[2]] = v.at(w[3]) << v.at(w[4]); break;
			case 197: v[w[2]] = v.at(w[3]) | v.at(w[4]); break;
			case 199: v[w[2]] = v.at(w[3]) & v.at(w[4]); break;
			case 201: {
				const uint32_t m = field(v.at(w[5]), v.at(w[6]));
				v[w[2]]          = (v.at(w[3]) & ~m) | ((v.at(w[4]) << v.at(w[5])) & m);
				break;
			}
			case 202:
			case 203: {
				const uint32_t n = v.at(w[5]);
				uint32_t       r = (v.at(w[3]) & field(v.at(w[4]), n)) >> v.at(w[4]);
				if ((w[0] & 0xffffu) == 202 && n < 32 && (r >> (n - 1u) & 1u) != 0) {
					r |= ~field(0, n);
				}
				v[w[2]] = r;
				break;
			}
			default: break;
		}
	}
	return v;
}

void Values() {
	std::mt19937 random(27);
	for (uint32_t o = 0; o < 32; o++) {
		for (uint32_t n = 1; n <= 32 - o; n++) {
			// 1 = uint, 2 = int, 3 and 4 = offset and count, 10 and 11 = inputs; results 20 to 22.
			const Words code = {0x07230203, 0x10500, 0, 30, 0, 4u << 16 | 21, 1, 32, 0, 4u << 16 | 21, 2, 32, 1,
			                    4u << 16 | 43, 1, 3, o, 4u << 16 | 43, 2, 4, n, 5u << 16 | 54, 1, 5, 0, 6,
			                    6u << 16 | 202, 2, 20, 10, 3, 4, 6u << 16 | 203, 1, 21, 10, 3, 4,
			                    7u << 16 | 201, 1, 22, 10, 11, 3, 4};
			const Words some = Libs::Graphics::PlainBitfields(code, false);
			const Words all  = Libs::Graphics::PlainBitfields(code, true);
			if (Count(some, 202) != 0 || Count(some, 203) != 1 || Count(some, 201) != 1 || Count(all, 201) + Count(all, 202) + Count(all, 203) != 0) {
				Check(false, "the instructions that change");
				return;
			}
			for (int i = 0; i < 20; i++) {
				const std::map<uint32_t, uint32_t> in {{10, random()}, {11, random()}};
				const auto                         a = Run(code, in);
				const auto                         b = Run(some, in);
				const auto                         c = Run(all, in);
				for (const uint32_t id: {20u, 21u, 22u}) {
					if (a.at(id) != b.at(id) || a.at(id) != c.at(id)) {
						std::printf("offset %u count %u id %u: %08x %08x %08x\n", o, n, id, a.at(id), b.at(id), c.at(id));
						Check(false, "the same values");
						return;
					}
				}
			}
		}
	}
	Check(Libs::Graphics::PlainBitfields({}, true).empty(), "no module");
	const Words open = {0x07230203, 0x10500, 0, 30, 0, 4u << 16 | 21, 1, 32, 0, 5u << 16 | 54, 1, 5, 0, 6, 6u << 16 | 202, 1, 20, 10, 11, 12};
	Check(Libs::Graphics::PlainBitfields(open, true).empty(), "an offset that is no constant stays as it is");
}

void Files(const char* folder) {
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	int                  files = 0;
	int                  changed = 0;
	tools.SetMessageConsumer([](spv_message_level_t, const char*, const spv_position_t&, const char* text) { std::printf("  %s\n", text); });
	for (const auto& entry: std::filesystem::directory_iterator(folder)) {
		if (entry.path().extension() != ".spv") {
			continue;
		}
		std::ifstream     in(entry.path(), std::ios::binary);
		std::vector<char> bytes((std::istreambuf_iterator<char>(in)), {});
		Words             code(bytes.size() / 4);
		std::memcpy(code.data(), bytes.data(), code.size() * 4);
		files++;
		if (!tools.Validate(code)) {
			std::printf("not valid before the change: %s\n", entry.path().filename().string().c_str());
			continue;
		}
		for (const bool all: {false, true}) {
			const Words out = Libs::Graphics::PlainBitfields(code, all);
			if (!out.empty()) {
				changed++;
				Check(Count(out, 202) == 0 || Count(out, 202) < Count(code, 202), "fewer bit field instructions");
				Check(tools.Validate(out), entry.path().filename().string().c_str());
			}
		}
	}
	std::printf("%d files, %d changed modules checked\n", files, changed);
	Check(changed > 0, "files with bit fields");
}

} // namespace

int main(int argc, char** argv) {
	Values();
	if (argc > 1) {
		Files(argv[1]);
	}
	std::printf(g_failed == 0 ? "PlainBitfieldsTests: OK\n" : "PlainBitfieldsTests: FAILED\n");
	return g_failed == 0 ? 0 : 1;
}
