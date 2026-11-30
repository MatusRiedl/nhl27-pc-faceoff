#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_HOST_GPU_RENDERER_CACHE_UPLOADTRACE_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_HOST_GPU_RENDERER_CACHE_UPLOADTRACE_H_

// KYTY_UPLOAD_TRACE=1: every 5 s, the images that were sent to the card most (bytes), with the reason. It answers which
// picture is sent again in each frame. Off by default; off costs one load per upload.

#include <cstdint>

namespace Libs::Graphics::UploadTrace {

struct Upload {
	uint64_t image; // the host image, to see when it was made again
	uint64_t address;
	uint64_t bytes;
	uint32_t width;
	uint32_t height;
	uint32_t levels;
	uint32_t layers;
	uint32_t format;
	uint32_t binding;
	bool     buffer_modified; // a GPU write into a buffer over the same memory
	bool     cpu_dirty;       // a CPU write (or a page that may have one)
	char     by;              // R color target, D depth target, S storage write, T sampled, O other
	uint64_t writer_size;     // bytes of the buffer bind that marked the image (0: not a buffer bind)
};

[[nodiscard]] bool Enabled();
void               Note(const Upload& upload);

} // namespace Libs::Graphics::UploadTrace

#endif
