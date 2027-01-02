#ifndef EMULATOR_SRC_GRAPHICS_SHADER_PLAINBITFIELDS_H_
#define EMULATOR_SRC_GRAPHICS_SHADER_PLAINBITFIELDS_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <utility>
#include <vector>

namespace Libs::Graphics {

// The same SPIR-V module with its bit field instructions written as shifts and masks, for a driver that refuses the
// shader. all = false: only OpBitFieldSExtract (of the shaders an RX 570 was given at the start, only the refused one
// had it); all = true: OpBitFieldUExtract and OpBitFieldInsert too. Only 32-bit scalars whose offset and count are
// constants change. Empty: there was nothing to change.
[[nodiscard]] inline std::vector<uint32_t> PlainBitfields(std::span<const uint32_t> code, bool all) {
	enum : uint32_t {
		TypeInt = 21, Constant = 43, Function = 54, ShiftRight = 194, ShiftRightSigned = 195, ShiftLeft = 196,
		Or = 197, And = 199, Insert = 201, SExtract = 202, UExtract = 203,
	};
	constexpr size_t Header = 5;
	if (code.size() <= Header) {
		return {};
	}
	std::map<uint32_t, bool>                          ints; // 32-bit integer types
	std::map<uint32_t, uint32_t>                      values;
	std::map<std::pair<uint32_t, uint32_t>, uint32_t> constants; // type, value -> id
	size_t                                            functions = 0;
	for (size_t at = Header; at < code.size(); at += code[at] >> 16u) {
		const uint32_t size = code[at] >> 16u;
		const uint32_t op   = code[at] & 0xffffu;
		if (size == 0 || at + size > code.size()) {
			return {};
		}
		if (op == TypeInt && size == 4 && code[at + 2] == 32) {
			ints[code[at + 1]] = true;
		} else if (op == Constant && size == 4 && ints.contains(code[at + 1])) {
			values[code[at + 2]] = code[at + 3];
			constants.try_emplace({code[at + 1], code[at + 3]}, code[at + 2]);
		} else if (op == Function) {
			functions = at;
			break;
		}
	}
	if (functions == 0) {
		return {};
	}
	uint32_t              bound = code[3];
	std::vector<uint32_t> added; // constants
	std::vector<uint32_t> body;
	body.reserve(code.size());
	const auto constant = [&](uint32_t type, uint32_t value) {
		const auto [it, is_new] = constants.try_emplace({type, value}, bound);
		if (is_new) {
			added.insert(added.end(), {4u << 16u | Constant, type, bound++, value});
		}
		return it->second;
	};
	const auto put = [&](uint32_t op, uint32_t type, uint32_t id, uint32_t a, uint32_t b) {
		body.insert(body.end(), {5u << 16u | op, type, id, a, b});
		return id;
	};
	bool changed = false;
	for (size_t at = functions; at < code.size(); at += code[at] >> 16u) {
		const uint32_t size = code[at] >> 16u;
		const uint32_t op   = code[at] & 0xffffu;
		if (size == 0 || at + size > code.size()) {
			return {};
		}
		const auto     words   = code.subspan(at, size);
		const bool     extract = (op == SExtract || (all && op == UExtract)) && size == 6;
		const bool     insert  = all && op == Insert && size == 7;
		const auto     offset  = extract || insert ? values.find(words[size - 2]) : values.end();
		const auto     count   = extract || insert ? values.find(words[size - 1]) : values.end();
		if (offset == values.end() || count == values.end() || !ints.contains(words[1]) || count->second == 0 ||
		    count->second > 32 || offset->second > 32 - count->second) {
			body.insert(body.end(), words.begin(), words.end());
			continue;
		}
		const uint32_t type = words[1];
		const uint32_t id   = words[2];
		const uint32_t base = words[3];
		const uint32_t o    = offset->second;
		const uint32_t n    = count->second;
		const uint32_t mask = n == 32 ? 0xffffffffu : (1u << n) - 1u;
		changed             = true;
		if (op == SExtract) {
			const uint32_t up = put(ShiftLeft, type, bound++, base, constant(type, 32 - o - n));
			put(ShiftRightSigned, type, id, up, constant(type, 32 - n));
		} else if (op == UExtract) {
			const uint32_t down = put(ShiftRight, type, bound++, base, constant(type, o));
			put(And, type, id, down, constant(type, mask));
		} else {
			const uint32_t rest = put(And, type, bound++, base, constant(type, ~(mask << o)));
			const uint32_t up   = put(ShiftLeft, type, bound++, words[4], constant(type, o));
			const uint32_t part = put(And, type, bound++, up, constant(type, mask << o));
			put(Or, type, id, rest, part);
		}
	}
	if (!changed) {
		return {};
	}
	std::vector<uint32_t> out(code.begin(), code.begin() + static_cast<std::ptrdiff_t>(functions));
	out[3] = bound;
	out.insert(out.end(), added.begin(), added.end());
	out.insert(out.end(), body.begin(), body.end());
	return out;
}

} // namespace Libs::Graphics

#endif
