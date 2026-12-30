#include "common/profiler.h"

#include "common/emulatorConfig.h"

#include <common/TracyProtocol.hpp>
#include <common/TracyVersion.hpp>
#include <cstdio>
#include <iterator>
#include <tracy/Tracy.hpp>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Profiler {

void SetThreadName(const char* name) {
#if defined(_WIN32)
	// The Windows name too: tools that look from outside (tools/thread_cpu.py) and crash dumps show it.
	if (name != nullptr) {
		wchar_t wide[64] {};
		for (size_t i = 0; i + 1 < std::size(wide) && name[i] != 0; i++) {
			wide[i] = static_cast<unsigned char>(name[i]);
		}
		SetThreadDescription(GetCurrentThread(), wide);
	}
#endif
	if (tracy::ProfilerAvailable() && name != nullptr) {
		tracy::SetThreadName(name);
	}
}

void Initialize() {
	if (Config::ProfilerEnabled() && !tracy::ProfilerAvailable()) {
		tracy::StartupProfiler();
		TracySetProgramName("KytyPS5");
		::printf("Tracy profiler enabled: client %d.%d.%d, protocol %u, "
		         "broadcast %u, connect to 127.0.0.1:8086\n",
		         tracy::Version::Major, tracy::Version::Minor, tracy::Version::Patch,
		         tracy::ProtocolVersion, tracy::BroadcastVersion);
	}
}

void Shutdown() {
	if (tracy::ProfilerAvailable()) {
		tracy::ShutdownProfiler();
	}
}

} // namespace Profiler
