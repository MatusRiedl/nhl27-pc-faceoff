#ifndef EMULATOR_INCLUDE_EMULATOR_COMMON_FAILEDFILES_H_
#define EMULATOR_INCLUDE_EMULATOR_COMMON_FAILEDFILES_H_

// The last game files that could not be opened, found or read. Always on: a game that ends itself because a file is
// missing leaves nothing else in the log. The list is printed only when the game ends by itself and in fatal reports.
// It holds guest paths (/app0/...), never host paths.

#include <cstddef>
#include <cstdint>
#include <string>

namespace Common::FailedFiles {

inline constexpr size_t CAPACITY = 64;

// Adds one failure, or counts it again when the same call already failed for this path with the same result.
// The oldest entry goes when the list is full.
void Record(const char* api, const char* guest_path, int result);

// One line per entry, the newest last, in a block with a title line. Empty when nothing failed. Does not wait for the
// lock (a fault can happen while another thread holds it) and then says that the list is busy.
std::string Text();

// Text() to stdout, then a flush.
void Print();

// Tests only.
void Clear();

} // namespace Common::FailedFiles

#endif
