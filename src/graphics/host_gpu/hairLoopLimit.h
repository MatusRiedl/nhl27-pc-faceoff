#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_HAIRLOOPLIMIT_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_HAIRLOOPLIMIT_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// NHL 27's hair rasterizer (compute shader ea94f09b2981eb43) can get bad input at a scene change. One of its
// loops then runs until the loop budget ends it: 65536 passes (KYTY_DBG_LOOP_CAP), 177 ms of card time a frame,
// 5 fps for up to 10 s. Most healthy runs need about 190 passes, but big curly hair close to the camera
// needs more than 1024, the first limit (issue 39: 16x16 blocks of the head were missing; 8192 draws them all).
// This gives that one shader a smaller budget.
//
// It works on the finished SPIR-V, when the module is made, so the name of the shader store does not change and
// players keep their stores. The shader is known by constants of its own (offsets in its shared memory): of the
// 1503 shaders seen, no other has even one of them.
namespace Libs::Graphics::HairLoopLimit {

// The module with the smaller budget, or an empty vector: not that shader, or nothing to change.
inline std::vector<uint32_t> Patch(std::span<const uint32_t> code, uint32_t old_limit, uint32_t new_limit) {
	constexpr size_t   HeaderWords   = 5;
	constexpr size_t   MinWords      = 20000; // It has about 53,000 words; most shaders are far smaller.
	constexpr uint32_t OpConstant    = 43;
	constexpr uint32_t OpFunction    = 54;
	constexpr uint32_t OpStore       = 62;
	constexpr std::array<uint32_t, 6> Own {0x9c0u, 0x19c4u, 0x25c4u, 0x35c4u, 0x39c4u, 0x3de4u};

	if (new_limit == 0 || new_limit >= old_limit || code.size() < MinWords) {
		return {};
	}
	std::array<bool, Own.size()> seen {};
	size_t                       constant_at = 0;
	size_t                       at          = HeaderWords;
	for (; at < code.size();) {
		const uint32_t words = code[at] >> 16u;
		const uint32_t op    = code[at] & 0xffffu;
		if (words == 0 || at + words > code.size() || op == OpFunction) {
			break;
		}
		if (op == OpConstant && words == 4) {
			const uint32_t value = code[at + 3];
			for (size_t i = 0; i < Own.size(); i++) {
				seen[i] = seen[i] || value == Own[i];
			}
			if (value == old_limit && constant_at == 0) {
				constant_at = at;
			}
		}
		at += words;
	}
	if (constant_at == 0 || !std::ranges::all_of(seen, [](bool found) { return found; })) {
		return {};
	}
	// The budget is set once, by the first store of that constant.
	const uint32_t old_id = code[constant_at + 2];
	while (at < code.size()) {
		const uint32_t words = code[at] >> 16u;
		if (words == 0 || at + words > code.size()) {
			return {};
		}
		if ((code[at] & 0xffffu) == OpStore && words >= 3 && code[at + 2] == old_id) {
			break;
		}
		at += words;
	}
	if (at >= code.size()) {
		return {};
	}
	// A constant of its own for the new value, with a new id (word 3 of the header is the id bound).
	const uint32_t        new_id = code[3];
	const auto            insert = constant_at + 4;
	std::vector<uint32_t> out(code.begin(), code.end());
	out[at + 2] = new_id;
	out[3]      = new_id + 1;
	const std::array<uint32_t, 4> constant {(4u << 16u) | OpConstant, code[constant_at + 1], new_id, new_limit};
	out.insert(out.begin() + static_cast<std::ptrdiff_t>(insert), constant.begin(), constant.end());
	return out;
}

} // namespace Libs::Graphics::HairLoopLimit

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_HAIRLOOPLIMIT_H_
