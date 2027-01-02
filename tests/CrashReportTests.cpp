// Tests for the crash reports (common/crashReport.h).
//
// Without arguments: the text rules. "crash_report_tests <how>" ends this process in one of the ways a game
// can end, with the watcher running, to check the whole path against a local website:
//   KYTY_CRASH_REPORTS=1 CROSSCREASE_REPORT_URL=http://127.0.0.1:<port>/dashboard/api/public/report
//   crash_report_tests read|guest|handled|fatal|freeze|thaw|stop|exit|quit > play_log.txt

#include "common/assert.h"
#include "common/crashReport.h"
#include "common/hostException.h"
#include "common/platform/sysDbg.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#endif

namespace {

namespace CR = Common::CrashReport;

int g_failed = 0;

void Check(bool ok, const char* what) {
	if (!ok) {
		std::printf("FAILED: %s\n", what);
		g_failed++;
	}
}

void CheckScrub(const char* text, const char* expected) {
	const auto got = CR::Scrub(text, {"Jane Doe", "Puck_King", "al"});
	if (got != expected) {
		std::printf("FAILED: scrub \"%s\"\n  expected \"%s\"\n  got      \"%s\"\n", text, expected, got.c_str());
		g_failed++;
	}
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// The grown part of a stack has no guard pages left in it: another thread may write there first.
void TestGrownStack() {
	constexpr size_t size      = 512 * 1024;
	size_t           committed = 0;
	std::thread([&committed] {
		SysGrowStack(size);
		char here = 0;
		auto at   = (reinterpret_cast<uintptr_t>(&here) & ~uintptr_t {4095}) - 4096;
		for (size_t offset = 0; offset < size; offset += 4096, at -= 4096) {
			MEMORY_BASIC_INFORMATION info {};
			if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) != 0 && info.State == MEM_COMMIT &&
			    info.Protect == PAGE_READWRITE) {
				committed += 4096;
			}
		}
	}).join();
	Check(committed + 2 * 4096 >= size, "a grown stack has guard pages in it"); // the frames differ by a page
}
#endif

void TestClassify() {
	using CR::Kind;
	Check(CR::Classify(0, false, false, false) == Kind::None, "a normal end");
	Check(CR::Classify(1, false, false, false) == Kind::None, "stopped by Faceoff or the Task Manager");
	Check(CR::Classify(0xC000013Au, false, false, false) == Kind::None, "console closed");
	Check(CR::Classify(0x40010004u, false, false, false) == Kind::None, "Windows shutdown");
	Check(CR::Classify(321, false, true, false) == Kind::Fatal, "fatal error");
	Check(CR::Classify(0xC0000025u, false, true, false) == Kind::Fatal, "fail-fast with a message");
	Check(CR::Classify(0xC0000005u, false, false, false) == Kind::Exception, "access violation");
	Check(CR::Classify(0xC0000005u, false, false, true) == Kind::Exception, "access violation while frozen");
	Check(CR::Classify(1, false, false, true) == Kind::Freeze, "stopped while frozen");
	Check(CR::Classify(0, false, false, true) == Kind::Freeze, "closed while frozen");
	Check(CR::Classify(3, false, false, false) == Kind::Exit, "abort()");
	Check(CR::Classify(0x80000001u, false, false, false) == Kind::Exception, "a guard page hit");
	Check(CR::Classify(321, true, true, false) == Kind::Exception, "exception that became a fatal error");
}

void TestText() {
	Check(CR::GroupText("address=0x00007ff6 size 128 of vk1_2\n") == "address=# size # of vk1_2", "numbers in a group text");
	Check(CR::BrokenResource(std::string("x\0y", 3) + "fixupPointers() encountered broken data for a/b_c-1\n2 total") == "a/b_c-1",
	      "the name of a broken game resource");
	Check(CR::BrokenResource("nothing here").empty(), "a stack without the game's text");
	{
		const std::string event = "<Data Name='ModuleName'>ucrtbase.dll</Data><Data Name='ExceptionCode'>c0000409</Data>"
		                          "<Data Name='FaultingOffset'>00000000000a527e</Data><Data Name='ProcessId'>0x67cc</Data>";
		Check(CR::EventPlace(event, 0x67cc, 0xC0000409u) == "ucrtbase.dll+0xa527e", "the place from a Windows event");
		Check(CR::EventPlace(event, 0x67cd, 0xC0000409u).empty(), "the event of another process");
		Check(CR::EventPlace(event, 0x67cc, 0xC0000005u).empty(), "the event of another error");
		Check(CR::EventPlace("<Event/>", 0, 0).empty(), "an event without a module");
	}
	CheckScrub("file (C:\\Users\\Jane Doe\\nhl27\\nvngx.log) opened\nnext", "file (<path>\nnext");
	CheckScrub("Z:/home/deck/Games", "<path>");
	CheckScrub("open \\\\nas\\share\\x", "open <path>");
	CheckScrub("open /home/deck/x", "open <path>");
	CheckScrub("open '/run/media/deck/SD Card/x'", "open '<path>");
	CheckScrub("at C:\\\\Users\\\\Jane\\\\x.log", "at <path>");
	CheckScrub("\\\\?\\D:\\Games\\x", "<path>");
	CheckScrub("one D:/My Games/x\ntwo\nthree E:\\x y", "one <path>\ntwo\nthree <path>");
	CheckScrub("open /temp0/nhl/tmp/x", "open /temp0/nhl/tmp/x");
	CheckScrub("open /app0/nhl/ui/home/x.lua x2", "open /app0/nhl/ui/home/x.lua x2");
	CheckScrub("src\\common\\slotVector.h:41", "src\\common\\slotVector.h:41");
	CheckScrub("password=hunter2, x", "password=<removed>, x");
	CheckScrub("\"token\": \"abc.def\" end", "\"token\": \"<removed>\" end");
	CheckScrub("Authorization: Bearer abc123", "Authorization: Bearer <removed>");
	CheckScrub("mail me.too@example.com now", "mail <e-mail> now");
	CheckScrub("peer 203.0.113.7:3659 via 127.0.0.1", "peer <address>:3659 via 127.0.0.1");
	CheckScrub("driver 32.0.31041.1 ngx 310.9.16", "driver 32.0.31041.1 ngx 310.9.16");
	CheckScrub("hello puck_king and Puck_Kings, al", "hello <name> and Puck_Kings, al");
	CheckScrub("a\r\nb\r\n", "a\nb\n");
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

bool NotHandled(const Common::HostException::ExceptionInfo& /*info*/) {
	return false;
}

// Like the emulator's handler: an exception nothing can resolve becomes a fatal error.
bool EndsProcess(const Common::HostException::ExceptionInfo& info) {
	CR::NoteException(info.native_code, info.exception_address, 0, info.access_violation_vaddr, info.native_context, true);
	EXIT("Unhandled host exception: pc=0x%llx\n", static_cast<unsigned long long>(info.exception_address));
	return false;
}

int End(std::string_view how) {
	// Windows writes its event only without SEM_NOGPFAULTERRORBOX, which the emulator does not set either.
	SetErrorMode(how == "failfast" ? SEM_FAILCRITICALERRORS : SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
	CR::Start();
	Common::HostException::InstallHandler(how == "handled" ? EndsProcess : NotHandled);
	std::printf("GPU: Test Card 1, driver 1.2\nopened C:\\Users\\somebody\\game\nhow=%.*s\n", static_cast<int>(how.size()),
	            how.data());
	std::fflush(stdout);
	if (how == "read" || how == "handled") {
		volatile int* bad = reinterpret_cast<int*>(uintptr_t {0x7});
		return *bad;
	}
	if (how == "guest") {
		// Generated code without unwind data on a stack Windows does not know, like the game's own threads:
		// xor eax, eax; mov rsp, rcx; mov [rax], eax
		static constexpr unsigned char code[] = {0x31, 0xC0, 0x48, 0x89, 0xCC, 0x89, 0x00};
		auto* page  = static_cast<unsigned char*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
		auto* stack = static_cast<unsigned char*>(VirtualAlloc(nullptr, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		std::memcpy(page, code, sizeof(code));
		reinterpret_cast<void (*)(void*)>(page)(stack + (1 << 19));
	}
	if (how == "brokendata") {
		// The game's own check: its text on the stack, then a write to address 0.
		volatile char text[] = "fixupPointers() encountered broken data for content/test_asset\n1 total offsets";
		*reinterpret_cast<volatile int*>(uintptr_t {text[0] == 'f' ? 0u : 8u}) = 1;
	}
	if (how == "abort") {
		std::abort();
	}
	if (how == "failfast") {
		__fastfail(FAST_FAIL_INVALID_ARG);
	}
	if (how == "nofiles") {
		std::printf("return from main = 0\n--- Game files that failed (last 1 of 1, newest last) ---\n"
		            "NHL27FILE apr 0x80020002 x1 /app0/Data/layout.toc\n");
		std::fflush(stdout);
		std::_Exit(90);
	}
	if (how == "fatal") {
		EXIT("test error at 0x%x with password=hunter2\n", static_cast<unsigned>(GetTickCount()));
	}
	if (how == "freeze" || how == "thaw") {
		CR::NoteFreeze("no_flip_45s", "cp=1 seq=2");
		if (how == "thaw") {
			CR::NoteRunning();
		}
	}
	if (how == "exit") {
		std::_Exit(3);
	}
	if (how == "quit") {
		std::_Exit(0);
	}
	TerminateProcess(GetCurrentProcess(), 1);
	return 1;
}

#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// A division by zero reaches the handler once, with its own type and the registers; so does an illegal instruction.
int g_divides = 0;
int g_illegal = 0;

bool NoteHandler(const Common::HostException::ExceptionInfo& info) {
	using Type = Common::HostException::ExceptionType;
	g_divides += info.type == Type::DivideByZero && info.rsp != 0 && info.native_context != nullptr ? 1 : 0;
	g_illegal += info.type == Type::IllegalInstruction ? 1 : 0;
	return true; // go on after RaiseException
}

void TestDivideByZero() {
	Check(Common::HostException::InstallHandler(NoteHandler), "handler installed");
	RaiseException(EXCEPTION_INT_DIVIDE_BY_ZERO, 0, 0, nullptr);
	Check(g_divides == 1 && g_illegal == 0, "a division by zero reaches the handler once");
	RaiseException(EXCEPTION_ILLEGAL_INSTRUCTION, 0, 0, nullptr);
	Check(g_divides == 1 && g_illegal == 1, "an illegal instruction reaches the handler once");
}
#endif

} // namespace

int main(int argc, char* argv[]) {
	if (argc >= 2 && std::string_view(argv[1]) == CR::kWatchArg) {
		return CR::WatchMain(argc, argv);
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (argc >= 2) {
		return End(argv[1]);
	}
#endif
	TestClassify();
	TestText();
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	TestGrownStack();
	TestDivideByZero();
#endif
	std::printf(g_failed == 0 ? "crash report tests passed\n" : "%d crash report tests failed\n", g_failed);
	return g_failed == 0 ? 0 : 1;
}
