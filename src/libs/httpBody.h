#ifndef EMULATOR_INCLUDE_EMULATOR_LIBS_HTTPBODY_H_
#define EMULATOR_INCLUDE_EMULATOR_LIBS_HTTPBODY_H_

#include <cstddef>
#include <cstdint>
#include <string>

namespace Libs::Network {

// Adds one piece of a request body. Returns true when the request can go out: the declared length is there, no length
// was declared, or the game sent a call without data.
inline bool HttpAddBody(std::string* body, const void* data, size_t size, uint64_t content_length) {
	if (data != nullptr && size != 0) {
		body->append(static_cast<const char*>(data), size);
	}
	return size == 0 || body->size() >= content_length;
}

} // namespace Libs::Network

#endif /* EMULATOR_INCLUDE_EMULATOR_LIBS_HTTPBODY_H_ */
