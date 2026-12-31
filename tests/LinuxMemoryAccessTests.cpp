// Common::VirtualMemory::IsReadable / IsWritable on Linux: the page protections decide, the contents stay.
#include "common/virtualMemory.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <sys/mman.h>
#include <unistd.h>

namespace VM = Common::VirtualMemory;

static int g_failed = 0;

static void Check(bool ok, const char* what) {
	std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	g_failed += ok ? 0 : 1;
}

int main() {
	const auto page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
	auto*      map  = static_cast<uint8_t*>(
        ::mmap(nullptr, page * 6, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	if (map == MAP_FAILED) {
		return 1;
	}
	std::memset(map, 0x5a, page * 6);
	const auto base = reinterpret_cast<uint64_t>(map);
	// 0 read-write, 1 read-only, 2 no access, 3 unmapped, 4 read-execute, 5 read-write
	(void)::mprotect(map + page, page, PROT_READ);
	(void)::mprotect(map + page * 2, page, PROT_NONE);
	(void)::munmap(map + page * 3, page);
	(void)::mprotect(map + page * 4, page, PROT_READ | PROT_EXEC);

	Check(VM::IsReadable(base, page) && VM::IsWritable(base, page), "read-write page");
	Check(VM::IsReadable(base + page, page) && !VM::IsWritable(base + page, 4), "read-only page");
	Check(!VM::IsReadable(base + page * 2, 1) && !VM::IsWritable(base + page * 2, 1), "page without access");
	Check(!VM::IsReadable(base + page * 3, 1) && !VM::IsWritable(base + page * 3, 1), "unmapped page");
	Check(VM::IsReadable(base + page * 4 + 7, 18) && !VM::IsWritable(base + page * 4 + 7, 18), "code page");
	Check(VM::IsReadable(base + page - 4, 8) && !VM::IsWritable(base + page - 4, 8), "range over two protections");
	Check(!VM::IsReadable(base + page * 2 - 4, 8), "range that ends in a page without access");
	Check(!VM::IsReadable(0, 8) && !VM::IsReadable(8, 8) && !VM::IsReadable(base, 0) &&
	          !VM::IsReadable(UINT64_MAX - 3, 8),
	      "null, low, empty and wrapping ranges");
	bool same = true;
	for (const uint64_t i: {uint64_t {0}, uint64_t {1}, uint64_t {4}, uint64_t {5}}) {
		for (uint64_t k = 0; k < page; k++) {
			same = same && map[page * i + k] == 0x5a;
		}
	}
	Check(same, "the contents did not change");
	return g_failed == 0 ? 0 : 1;
}
