#include "common/crashReport.h"

#include "common/common.h"
#include "kytyGitVersion.h"
#include "loader/gameFiles.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <nlohmann/json.hpp>
#include <optional>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // IWYU pragma: keep
// clang-format off
#include <psapi.h>
#include <shellapi.h>
#include <winevt.h>
#include <winhttp.h>
// clang-format on
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")
#endif

namespace Common::CrashReport {

// ---- text ------------------------------------------------------------------------------------------------

namespace {

bool IsWord(char c) {
	return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool IsDigit(char c) {
	return c >= '0' && c <= '9';
}

bool SameText(std::string_view a, std::string_view b) {
	return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
		       return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
	       });
}

bool StartsWith(std::string_view text, size_t at, std::string_view word) {
	return at + word.size() <= text.size() && SameText(text.substr(at, word.size()), word);
}

// A host path that starts here: "C:\", "C:/", "\\server" or a Unix folder (Wine and Proton). Game paths ("/app0/...") stay.
bool PathAt(std::string_view text, size_t at) {
	const char prev = at == 0 ? ' ' : text[at - 1];
	if (at + 2 < text.size() && std::isalpha(static_cast<unsigned char>(text[at])) != 0 && text[at + 1] == ':' &&
	    (text[at + 2] == '\\' || text[at + 2] == '/')) {
		return !IsWord(prev);
	}
	if (StartsWith(text, at, "\\\\")) {
		return true;
	}
	if (IsWord(prev) || text[at] != '/') {
		return false;
	}
	static constexpr std::array<std::string_view, 9> roots {"/home/", "/Users/", "/mnt/", "/media/", "/run/",
	                                                        "/var/",  "/tmp/",   "/opt/", "/usr/"};
	return std::any_of(roots.begin(), roots.end(), [&](std::string_view root) { return StartsWith(text, at, root); });
}

// The length of an IPv4 address that starts here, or 0. This PC's own addresses are kept.
size_t Ipv4At(std::string_view text, size_t at) {
	if (!IsDigit(text[at]) || (at > 0 && (IsWord(text[at - 1]) || text[at - 1] == '.'))) {
		return 0;
	}
	size_t pos = at;
	for (int part = 0; part < 4; part++) {
		if (part > 0) {
			if (pos >= text.size() || text[pos] != '.') {
				return 0;
			}
			pos++;
		}
		size_t   digits = 0;
		unsigned value  = 0;
		while (pos < text.size() && IsDigit(text[pos]) && digits < 4) {
			value = value * 10 + static_cast<unsigned>(text[pos] - '0');
			pos++;
			digits++;
		}
		if (digits == 0 || value > 255) {
			return 0;
		}
	}
	if (pos < text.size() && (IsWord(text[pos]) || (text[pos] == '.' && pos + 1 < text.size() && IsDigit(text[pos + 1])))) {
		return 0;
	}
	const auto found = text.substr(at, pos - at);
	return found == "0.0.0.0" || found.substr(0, 4) == "127." ? 0 : pos - at;
}

// The length of "password=", "token: " and the like that start here, or 0.
size_t SecretNameAt(std::string_view text, size_t at) {
	static constexpr std::array<std::string_view, 13> names {
	    "password", "passwd", "passphrase", "pwd", "token", "ticket", "secret", "authorization", "cookie",
	    "session_key", "api_key", "auth_code", "signature"};
	if (at > 0 && std::isalnum(static_cast<unsigned char>(text[at - 1])) != 0) {
		return 0;
	}
	for (const auto name: names) {
		if (!StartsWith(text, at, name)) {
			continue;
		}
		size_t pos = at + name.size();
		if (pos < text.size() && text[pos] == '"') {
			pos++;
		}
		while (pos < text.size() && text[pos] == ' ') {
			pos++;
		}
		if (pos >= text.size() || (text[pos] != '=' && text[pos] != ':')) {
			continue;
		}
		pos++;
		while (pos < text.size() && (text[pos] == ' ' || text[pos] == '"')) {
			pos++;
		}
		if (StartsWith(text, pos, "Bearer ")) {
			pos += 7;
		}
		return pos - at;
	}
	return 0;
}

bool IsMailChar(char c) {
	return IsWord(c) || c == '.' || c == '-' || c == '+' || c == '%';
}

std::string ScrubLine(std::string_view line, const std::vector<std::string>& private_words) {
	std::string out;
	out.reserve(line.size());
	for (size_t at = 0; at < line.size();) {
		if (PathAt(line, at)) {
			// Paths have spaces, so nothing tells where one ends: the rest of the line goes.
			return out + "<path>";
		}
		if (const size_t name = SecretNameAt(line, at); name != 0) {
			out += line.substr(at, name);
			out += "<removed>";
			at += name;
			while (at < line.size() && std::strchr(" \"',;&}\t", line[at]) == nullptr) {
				at++;
			}
			continue;
		}
		if (const size_t address = Ipv4At(line, at); address != 0) {
			out += "<address>";
			at += address;
			continue;
		}
		if (line[at] == '@' && at + 1 < line.size() && !out.empty() && IsMailChar(out.back())) {
			size_t end = at + 1;
			while (end < line.size() && IsMailChar(line[end])) {
				end++;
			}
			if (line.substr(at + 1, end - at - 1).find('.') != std::string_view::npos) {
				while (!out.empty() && IsMailChar(out.back())) {
					out.pop_back();
				}
				out += "<e-mail>";
				at = end;
				continue;
			}
		}
		if (at == 0 || !IsWord(line[at - 1])) {
			const auto word = std::find_if(private_words.begin(), private_words.end(), [&](const std::string& w) {
				return w.size() >= 3 && StartsWith(line, at, w) &&
				       (at + w.size() == line.size() || !IsWord(line[at + w.size()]));
			});
			if (word != private_words.end()) {
				out += "<name>";
				at += word->size();
				continue;
			}
		}
		out += line[at++];
	}
	return out;
}

} // namespace

std::string Scrub(std::string_view text, const std::vector<std::string>& private_words) {
	std::string out;
	out.reserve(text.size());
	for (size_t at = 0; at < text.size();) {
		const size_t end  = std::min(text.find('\n', at), text.size());
		auto         line = text.substr(at, end - at);
		if (!line.empty() && line.back() == '\r') {
			line.remove_suffix(1);
		}
		out += ScrubLine(line, private_words);
		if (end < text.size()) {
			out += '\n';
		}
		at = end + 1;
	}
	return out;
}

std::string GroupText(std::string_view text) {
	std::string out;
	for (size_t at = 0; at < text.size();) {
		const bool start = at == 0 || !IsWord(text[at - 1]);
		if (start && StartsWith(text, at, "0x")) {
			out += '#';
			at += 2;
			while (at < text.size() && std::isxdigit(static_cast<unsigned char>(text[at])) != 0) {
				at++;
			}
		} else if (start && IsDigit(text[at])) {
			out += '#';
			while (at < text.size() && IsDigit(text[at])) {
				at++;
			}
		} else {
			out += static_cast<unsigned char>(text[at]) < 0x20 ? ' ' : text[at];
			at++;
		}
	}
	while (!out.empty() && out.back() == ' ') {
		out.pop_back();
	}
	return out;
}

std::string BrokenResource(std::string_view stack) {
	constexpr std::string_view mark = "encountered broken data for ";
	const size_t               at   = stack.find(mark);
	if (at == std::string_view::npos) {
		return {};
	}
	std::string name;
	for (size_t i = at + mark.size(); i < stack.size() && name.size() < 160; i++) {
		if (stack[i] <= 0x20 || stack[i] > 0x7e) {
			break;
		}
		name += stack[i];
	}
	return name;
}

std::string EventPlace(std::string_view xml, uint32_t process, uint32_t code) {
	// <Data Name='ModuleName'>ucrtbase.dll</Data>; the numbers are hexadecimal, with or without 0x.
	const auto value = [xml](std::string_view name) -> std::string {
		for (const char quote: {'\'', '"'}) {
			const std::string start = std::string("Name=") + quote + std::string(name) + quote + ">";
			if (const size_t at = xml.find(start); at != std::string_view::npos) {
				const size_t from = at + start.size();
				return std::string(xml.substr(from, xml.find('<', from) - from));
			}
		}
		return {};
	};
	const auto number = [&value](std::string_view name) { return std::strtoull(value(name).c_str(), nullptr, 16); };
	const auto module = value("ModuleName");
	if (module.empty() || number("ProcessId") != process || number("ExceptionCode") != code) {
		return {};
	}
	char offset[24];
	std::snprintf(offset, sizeof(offset), "+0x%llx", static_cast<unsigned long long>(number("FaultingOffset")));
	return module + offset;
}

Kind Classify(uint32_t exit_code, bool exception, bool fatal, bool frozen) noexcept {
	constexpr uint32_t control_c = 0xC000013Au; // the console window was closed
	if (exception) {
		return Kind::Exception;
	}
	if (exit_code != 0 && fatal) {
		return Kind::Fatal;
	}
	constexpr uint32_t guard_page = 0x80000001u; // a thread ran into the end of its stack (NoteException)
	if ((exit_code >= 0xC0000000u && exit_code != control_c) || exit_code == guard_page) {
		return Kind::Exception;
	}
	if (frozen) {
		return Kind::Freeze;
	}
	// 1 = ended from outside, 0x4....... = informational (a shutdown or a debugger).
	if (exit_code <= 1 || exit_code == control_c || (exit_code >> 28u) == 4u) {
		return Kind::None;
	}
	return Kind::Exit;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

// ---- game process ----------------------------------------------------------------------------------------

namespace {

constexpr uint32_t kMagic    = 0x50524343u; // "CCRP"
constexpr size_t   kFrames   = 32;
constexpr size_t   kPathSize = 1024;

struct Frame {
	uint64_t address;
	uint64_t offset;     // from the module's start; the plain address without a module
	char     module[48]; // file name only, "" for guest and generated code
};

struct Shared {
	uint32_t             magic;
	std::atomic<int32_t> fatal; // 0 = none, 1 = being written, 2 = ready
	int32_t              fatal_line;
	char                 fatal_file[160];
	char                 fatal_text[2048];
	std::atomic<int32_t> frozen;
	std::atomic<int32_t> closing;
	std::atomic<int32_t> setup_problem;
	char                 freeze_reason[96];
	char                 freeze_state[512];
	std::atomic<int32_t> exception; // odd while being written
	std::atomic<int32_t> exception_ends_process;
	uint32_t             code;
	uint32_t             access;
	uint64_t             access_address;
	uint32_t             thread;
	Frame                fault;
	uint32_t             frame_count;
	Frame                frames[kFrames];
	uint64_t             registers[17]; // rax..r15, rip
	char                 broken_resource[168]; // BrokenResource() of the stack at the exception
	wchar_t              log_file[kPathSize];
	wchar_t              error_file[kPathSize];
};

std::atomic<Shared*> g_shared {nullptr};

void CopyText(char* out, size_t size, std::string_view text) noexcept {
	const size_t n = std::min(size - 1, text.size());
	std::memcpy(out, text.data(), n);
	out[n] = '\0';
}

// Asks the kernel, not the loader: another thread may hold the loader lock for good.
void Describe(Frame& frame, uint64_t address) noexcept {
	frame.address   = address;
	frame.offset    = address;
	frame.module[0] = '\0';
	MEMORY_BASIC_INFORMATION info {};
	if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0 || info.Type != MEM_IMAGE) {
		return;
	}
	char        path[MAX_PATH] {};
	const DWORD length = K32GetMappedFileNameA(GetCurrentProcess(), info.AllocationBase, path, MAX_PATH);
	if (length == 0) {
		return;
	}
	const std::string_view full(path, length);
	const size_t           slash = full.find_last_of("\\/");
	CopyText(frame.module, sizeof(frame.module), slash == std::string_view::npos ? full : full.substr(slash + 1));
	frame.offset = address - reinterpret_cast<uint64_t>(info.AllocationBase);
}

// The file a standard handle writes to (Faceoff points them at play_log.txt), or "".
void HandlePath(DWORD id, wchar_t* out) noexcept {
	out[0]              = L'\0';
	const HANDLE handle = GetStdHandle(id);
	if (handle == nullptr || handle == INVALID_HANDLE_VALUE || GetFileType(handle) != FILE_TYPE_DISK) {
		return;
	}
	const DWORD length = GetFinalPathNameByHandleW(handle, out, static_cast<DWORD>(kPathSize), 0);
	if (length == 0 || length >= kPathSize) {
		out[0] = L'\0';
	}
}

bool StartWatcher(HANDLE process, HANDLE mapping) noexcept {
	static wchar_t exe[kPathSize];
	static wchar_t command[kPathSize + 128];
	const DWORD    length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(kPathSize));
	if (length == 0 || length >= kPathSize) {
		return false;
	}
	// The watcher gets exactly these two handles, so it can still use them when the game ended before it ran.
	alignas(16) char attribute_memory[256];
	SIZE_T           attribute_size = sizeof(attribute_memory);
	auto*            attributes     = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_memory);
	if (InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_size) == FALSE) {
		return false;
	}
	HANDLE handles[] = {process, mapping};
	bool   ok        = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles,
	                                             sizeof(handles), nullptr, nullptr) != FALSE;
	if (ok) {
		STARTUPINFOEXW startup {};
		startup.StartupInfo.cb  = sizeof(startup);
		startup.lpAttributeList = attributes;
		// Out of Faceoff's job if it has one, so the watcher outlives a job that ends with the game.
		for (const DWORD extra: {static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB), DWORD {0}}) {
			std::swprintf(command, std::size(command), L"\"%ls\" %hs %llu %llu", exe, kWatchArg,
			              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(process)),
			              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mapping)));
			PROCESS_INFORMATION child {};
			ok = CreateProcessW(exe, command, nullptr, nullptr, TRUE,
			                    CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | extra, nullptr, nullptr,
			                    &startup.StartupInfo, &child) != FALSE;
			if (ok) {
				CloseHandle(child.hThread);
				CloseHandle(child.hProcess);
				break;
			}
		}
	}
	DeleteProcThreadAttributeList(attributes);
	return ok;
}

} // namespace

// Runs inside abort(), on the thread that called it. Returning lets abort() end the process as usual.
// The place is the code that called abort(), not the C library, so the same error groups together on every Windows.
static void __cdecl NoteAbort(int /*signal*/) {
	void*          frames[16] {};
	const uint32_t count = RtlCaptureStackBackTrace(1, static_cast<DWORD>(std::size(frames)), frames, nullptr);
	auto           place = reinterpret_cast<uint64_t>(count != 0 ? frames[0] : nullptr);
	for (uint32_t i = 0; i < count; i++) {
		Frame frame {};
		Describe(frame, reinterpret_cast<uint64_t>(frames[i]));
		const std::string_view module(frame.module);
		if (module != "ucrtbase.dll" && module != "VCRUNTIME140.dll" && module != "ntdll.dll" && module != "KERNELBASE.dll") {
			place = frame.address;
			break;
		}
	}
	NoteException(static_cast<uint32_t>(STATUS_STACK_BUFFER_OVERRUN), place, 0, 0, nullptr, true);
}

void Start() noexcept {
	// Only with the player's yes: Faceoff asks once and sets this. Without it no watcher starts and nothing is sent.
	const char* consent = std::getenv("KYTY_CRASH_REPORTS");
	if (consent == nullptr || consent[0] != '1' || g_shared.load() != nullptr) {
		return;
	}
	SECURITY_ATTRIBUTES inherit {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
	const HANDLE        mapping =
	    CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, sizeof(Shared), nullptr);
	if (mapping == nullptr) {
		return;
	}
	auto* shared = static_cast<Shared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
	HANDLE process = nullptr;
	if (shared != nullptr && DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &process,
	                                         SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, 0) != FALSE) {
		HandlePath(STD_OUTPUT_HANDLE, shared->log_file);
		HandlePath(STD_ERROR_HANDLE, shared->error_file);
		shared->magic = kMagic;
		if (StartWatcher(process, mapping)) {
			g_shared.store(shared, std::memory_order_release);
			// abort(), also from std::terminate, ends the process with a fail-fast that no exception handler sees.
			std::signal(SIGABRT, NoteAbort);
			shared = nullptr; // stays mapped until the process ends
		}
	}
	if (shared != nullptr) {
		UnmapViewOfFile(shared);
	}
	if (process != nullptr) {
		CloseHandle(process);
	}
	CloseHandle(mapping);
}

void NoteFatal(std::string_view text, const char* file, int line) noexcept {
	auto*   shared = g_shared.load(std::memory_order_acquire);
	int32_t none   = 0;
	if (shared == nullptr || !shared->fatal.compare_exchange_strong(none, 1)) {
		return;
	}
	CopyText(shared->fatal_text, sizeof(shared->fatal_text), text);
	CopyText(shared->fatal_file, sizeof(shared->fatal_file), file != nullptr ? file : "");
	shared->fatal_line = line;
	shared->fatal.store(2, std::memory_order_release);
}

void NoteException(uint32_t code, uint64_t address, uint32_t access, uint64_t access_address,
                   const void* context, bool ends_process) noexcept {
	auto* shared = g_shared.load(std::memory_order_acquire);
	if (shared == nullptr || (code < 0xC0000000u && code != static_cast<uint32_t>(STATUS_GUARD_PAGE_VIOLATION)) ||
	    code == 0xE06D7363u) {
		return; // not an error, or a C++ throw on its way to its catch. A guard page that Windows does not take for
		        // the growing stack of the thread ends the process like an access violation.
	}
	if (shared->exception_ends_process.load() != 0) {
		return; // the first one that ends the process counts
	}
	int32_t state = shared->exception.load();
	if ((state & 1) != 0 || !shared->exception.compare_exchange_strong(state, state + 1)) {
		return; // another thread is writing, or this fault happened below
	}
	shared->code            = code;
	shared->access          = access;
	shared->access_address  = access_address;
	shared->thread          = GetCurrentThreadId();
	shared->frame_count     = 0;
	shared->fault.address   = address;
	shared->fault.offset    = address;
	shared->fault.module[0] = '\0';
	if (context != nullptr) {
		const auto*    c = static_cast<const CONTEXT*>(context);
		const uint64_t r[] = {c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->Rsp, c->R8,
		                      c->R9,  c->R10, c->R11, c->R12, c->R13, c->R14, c->R15, c->Rip};
		static_assert(sizeof(r) == sizeof(shared->registers));
		std::memcpy(shared->registers, r, sizeof(r));
		// The kernel copies, so a stack pointer that points nowhere is no second fault. Less when the stack ends before.
		char stack[1024];
		for (SIZE_T want = sizeof(stack), got = 0; want >= 256; want /= 2) {
			if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(c->Rsp), stack, want, &got) != FALSE) {
				constexpr std::string_view mark = "encountered broken data for ";
				if (const size_t at = std::string_view(stack, got).find(mark); at != std::string_view::npos) {
					CopyText(shared->broken_resource, sizeof(shared->broken_resource), std::string_view(stack + at, got - at));
				}
				break;
			}
		}
	}
	if (code != static_cast<uint32_t>(STATUS_STACK_OVERFLOW)) { // no stack left for more
		Describe(shared->fault, address);
		void*          frames[kFrames] {};
		const uint32_t count = RtlCaptureStackBackTrace(1, kFrames, frames, nullptr);
		for (uint32_t i = 0; i < count; i++) {
			Describe(shared->frames[i], reinterpret_cast<uint64_t>(frames[i]));
		}
		shared->frame_count = count;
	}
	shared->exception_ends_process.store(ends_process ? 1 : 0);
	shared->exception.store(state + 2, std::memory_order_release);
}

void NoteFreeze(const char* reason, const char* state) noexcept {
	if (auto* shared = g_shared.load(std::memory_order_acquire); shared != nullptr) {
		CopyText(shared->freeze_reason, sizeof(shared->freeze_reason), reason);
		CopyText(shared->freeze_state, sizeof(shared->freeze_state), state);
		shared->frozen.store(1, std::memory_order_release);
	}
}

void NoteRunning() noexcept {
	if (auto* shared = g_shared.load(std::memory_order_acquire); shared != nullptr) {
		shared->frozen.store(0, std::memory_order_release);
	}
}

void NoteClosing() noexcept {
	if (auto* shared = g_shared.load(std::memory_order_acquire); shared != nullptr) {
		shared->closing.store(1, std::memory_order_release);
	}
}

void NoteSetupProblem() noexcept {
	if (auto* shared = g_shared.load(std::memory_order_acquire); shared != nullptr) {
		shared->setup_problem.store(1, std::memory_order_release);
	}
}

// ---- watcher process -------------------------------------------------------------------------------------

namespace {

using Json   = nlohmann::json;
namespace fs = std::filesystem;

constexpr const char* kUrl        = "https://crosscrease.com/dashboard/api/public/report";
constexpr size_t      kLogHead    = 48 * 1024; // hardware, driver and settings are printed at the start
constexpr size_t      kLogTail    = 208 * 1024;
constexpr size_t      kErrorTail  = 16 * 1024;
constexpr size_t      kMaxPending = 768 * 1024;

std::string Hex(uint64_t value, int digits = 1) {
	char text[24];
	std::snprintf(text, sizeof(text), "0x%0*llx", digits, static_cast<unsigned long long>(value));
	return text;
}

std::string Place(const Frame& frame) {
	return frame.module[0] != '\0' ? std::string(frame.module) + "+" + Hex(frame.offset) : Hex(frame.address);
}

std::string ToUtf8(const wchar_t* text) {
	const int   size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
	std::string out(size > 0 ? static_cast<size_t>(size) : 1, '\0');
	WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
	out.pop_back();
	return out;
}

std::string UtcTime() {
	SYSTEMTIME t {};
	GetSystemTime(&t);
	char text[32];
	std::snprintf(text, sizeof(text), "%04u-%02u-%02uT%02u:%02u:%02uZ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
	              t.wSecond);
	return text;
}

std::string ReadPart(std::ifstream& file, uint64_t from, uint64_t size) {
	std::string text(static_cast<size_t>(size), '\0');
	file.clear();
	file.seekg(static_cast<std::streamoff>(from));
	file.read(text.data(), static_cast<std::streamsize>(size));
	text.resize(static_cast<size_t>(std::max<std::streamsize>(file.gcount(), 0)));
	return text;
}

// The start and the end of a file, cut at line ends.
std::string ReadEnds(const fs::path& path, size_t head, size_t tail) {
	std::ifstream file(path, std::ios::binary | std::ios::ate);
	if (!file) {
		return {};
	}
	const auto size = static_cast<uint64_t>(file.tellg());
	if (size <= head + tail) {
		return ReadPart(file, 0, size);
	}
	std::string start = ReadPart(file, 0, head);
	start.resize(start.rfind('\n') == std::string::npos ? 0 : start.rfind('\n') + 1);
	std::string end = ReadPart(file, size - tail, tail);
	if (const auto line = end.find('\n'); line != std::string::npos) {
		end.erase(0, line + 1);
	}
	return start + "[... " + std::to_string(size - start.size() - end.size()) + " bytes left out ...]\n" + end;
}

void WriteText(const fs::path& path, const std::string& text, bool append = false) {
	std::ofstream file(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
	file << text;
}

struct Build {
	std::string id;
	std::string version; // the release tag without its "v"; "" when Faceoff did not install this build
};

Build ReadBuild() {
	Build   build;
	wchar_t exe[kPathSize] {};
	GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(kPathSize));
	std::ifstream file(fs::path(exe).parent_path() / "build.json", std::ios::binary);
	const Json    doc = file ? Json::parse(file, nullptr, false) : Json {};
	if (doc.is_object()) {
		build.id      = doc.value("id", std::string {});
		build.version = doc.value("tag", std::string {});
		if (!build.version.empty() && build.version[0] == 'v') {
			build.version.erase(0, 1);
		}
	}
	return build;
}

// The player's names and sign-in values. Read while the game runs: the online settings may be gone later.
std::vector<std::string> PrivateWords() {
	std::vector<std::string> words;
	wchar_t                  name[256] {};
	DWORD                    size = 256;
	if (GetUserNameW(name, &size) != FALSE) {
		words.push_back(ToUtf8(name));
	}
	size = 256;
	if (GetComputerNameW(name, &size) != FALSE) {
		words.push_back(ToUtf8(name));
	}
	if (const char* path = std::getenv("CROSSCREASE_ONLINE_CONFIG"); path != nullptr && path[0] != '\0') {
		std::ifstream file(path, std::ios::binary);
		const Json    doc = file ? Json::parse(file, nullptr, false, true) : Json {};
		if (doc.is_object()) {
			for (const char* key: {"online_id", "auth_code", "account_id"}) {
				if (const auto value = doc.find(key); value != doc.end() && !value->is_null()) {
					words.push_back(value->is_string() ? value->get<std::string>() : value->dump());
				}
			}
		}
	}
	return words;
}

// "GPU: NVIDIA GeForce RTX 5090, driver 621.47, ..." from the log.
std::string LogLine(const std::string& log, std::string_view start) {
	const size_t at = log.rfind(start, 0) == 0 ? 0 : log.find("\n" + std::string(start));
	if (at == std::string::npos) {
		return {};
	}
	const size_t from = at == 0 ? 0 : at + 1;
	std::string  line = log.substr(from, log.find_first_of("\r\n", from) - from);
	return line.substr(0, 120);
}

std::string SystemText(const std::string& log) {
	std::string text = "Windows";
	if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr) {
		using VersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
		using WineFn    = const char*(__cdecl*)();
		OSVERSIONINFOW info {};
		info.dwOSVersionInfoSize = sizeof(info);
		if (const auto get = reinterpret_cast<VersionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
		    get != nullptr && get(&info) == 0) {
			text += " " + std::to_string(info.dwMajorVersion) + "." + std::to_string(info.dwMinorVersion) + "." +
			        std::to_string(info.dwBuildNumber);
		}
		if (const auto wine = reinterpret_cast<WineFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "wine_get_version")));
		    wine != nullptr) {
			text += std::string(" (Wine ") + wine() + ")";
		}
	}
	const std::string gpu = LogLine(log, "GPU: ");
	return gpu.empty() ? text : text + "; " + gpu.substr(5);
}

const char* KindName(Kind kind) {
	switch (kind) {
		case Kind::Exception: return "exception";
		case Kind::Fatal: return "fatal";
		case Kind::Freeze: return "freeze";
		case Kind::Exit: return "exit";
		case Kind::None: break;
	}
	return "none";
}

// key=value lines like the crash file of CrossCrease's other games. The website groups the same crash by
// kind, code, address and message, so only values that stay the same from run to run go there.
std::string CrashText(Kind kind, uint32_t exit_code, const Shared& shared, const Build& build, uint64_t seconds,
                      const std::string& event_place) {
	const bool  ended = shared.exception_ends_process.load() != 0;
	std::string text  = std::string("kind=") + KindName(kind) +
	                   "\ncode=" + Hex(kind == Kind::Exception && ended ? shared.code : exit_code, 8) + "\n";
	std::string more;
	if (kind == Kind::Fatal) {
		const std::string_view file(shared.fatal_file);
		const size_t           src = file.rfind("src\\") != std::string_view::npos ? file.rfind("src\\") : file.rfind("src/");
		text += "address=" + std::string(src == std::string_view::npos ? file.substr(file.find_last_of("\\/") + 1)
		                                                                : file.substr(src)) +
		        ":" + std::to_string(shared.fatal_line) + "\n";
		text += "message=" + GroupText(shared.fatal_text) + "\n";
		more += std::string("text=") + shared.fatal_text + "\n";
	} else if (kind == Kind::Freeze) {
		text += std::string("message=") + shared.freeze_reason + "\n";
		more += std::string("state=") + shared.freeze_state + "\n";
	} else if (kind == Kind::Exception && (shared.exception.load() & 1) == 0 &&
	           (ended || shared.code == exit_code)) {
		text += "address=" + Place(shared.fault) + "\n";
		if (shared.code == static_cast<uint32_t>(STATUS_ACCESS_VIOLATION)) {
			const char* access = shared.access == 0 ? "read" : shared.access == 1 ? "write" : "execute";
			more += std::string("access=") + access + " " + Hex(shared.access_address) + "\n";
		}
		more += "thread=" + std::to_string(shared.thread) + "\n";
		static constexpr const char* names[] = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "r8",
		                                        "r9",  "r10", "r11", "r12", "r13", "r14", "r15", "rip"};
		more += "registers=";
		for (size_t i = 0; i < std::size(names); i++) {
			more += std::string(i == 0 ? "" : " ") + names[i] + ":" + Hex(shared.registers[i]);
		}
		more += "\nstack=\n";
		for (uint32_t i = 0; i < std::min<uint32_t>(shared.frame_count, kFrames); i++) {
			more += "  " + Place(shared.frames[i]) + "\n";
		}
	}
	if (kind == Kind::Exception && !ended && shared.code != exit_code && !event_place.empty()) {
		text += "address=" + event_place + "\n"; // no handler saw it, Windows did
	}
	if (const std::string broken = BrokenResource(shared.broken_resource); !broken.empty()) {
		more += "broken_game_data=" + broken + "\n";
	}
	text += "build=" + (build.id.empty() ? std::string() : build.id + ", ") + KYTY_BUILD_LABEL + "\n";
	text += "played_seconds=" + std::to_string(seconds) + "\n";
	if (shared.closing.load() != 0) {
		text += "closing=yes\n";
	}
	return text + more;
}

struct HttpResult {
	int         status = 0; // 0: no answer
	std::string body;
};

HttpResult Post(const std::string& body) {
	HttpResult  result;
	const char* custom = std::getenv("CROSSCREASE_REPORT_URL");
	const auto  url    = fs::path(custom != nullptr && custom[0] != '\0' ? custom : kUrl).wstring();
	URL_COMPONENTS parts {};
	wchar_t        host[256] {};
	wchar_t        path[1024] {};
	parts.dwStructSize     = sizeof(parts);
	parts.lpszHostName     = host;
	parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
	parts.lpszUrlPath      = path;
	parts.dwUrlPathLength  = static_cast<DWORD>(std::size(path));
	if (WinHttpCrackUrl(url.c_str(), 0, 0, &parts) == FALSE) {
		return result;
	}
	const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
	if (!secure && std::wstring_view(host) != L"127.0.0.1" && std::wstring_view(host) != L"localhost") {
		return result; // reports never travel in the clear
	}
	const HINTERNET session = WinHttpOpen(L"CrossCrease-Faceoff", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
	                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	const HINTERNET connection = session != nullptr ? WinHttpConnect(session, host, parts.nPort, 0) : nullptr;
	const HINTERNET request =
	    connection != nullptr ? WinHttpOpenRequest(connection, L"POST", path, nullptr, WINHTTP_NO_REFERER,
	                                               WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0)
	                          : nullptr;
	if (request != nullptr) {
		WinHttpSetTimeouts(request, 10000, 10000, 30000, 30000);
		DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
		WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects));
		const std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n"
		                             L"X-CrossCrease-Client: runtime/nhl27\r\n";
		const auto size = static_cast<DWORD>(body.size());
		if (WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(-1), const_cast<char*>(body.data()), size, size,
		                       0) != FALSE &&
		    WinHttpReceiveResponse(request, nullptr) != FALSE) {
			DWORD status = 0;
			DWORD length = sizeof(status);
			WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
			                    &status, &length, WINHTTP_NO_HEADER_INDEX);
			result.status = static_cast<int>(status);
			char  chunk[1024];
			DWORD got = 0;
			while (result.body.size() < 16 * 1024 && WinHttpReadData(request, chunk, sizeof(chunk), &got) != FALSE &&
			       got != 0) {
				result.body.append(chunk, got);
			}
		}
	}
	for (const HINTERNET handle: {request, connection, session}) {
		if (handle != nullptr) {
			WinHttpCloseHandle(handle);
		}
	}
	return result;
}

enum class Sent { Yes, Later, Refused };

// Sends one report. It is kept for the next start when the website did not answer, had a problem of its
// own or got too many at once; a report it refused is dropped, since it would refuse it again.
Sent Send(const fs::path& folder, const std::string& body, const std::string& what) {
	const auto      result  = Post(body);
	const auto      pending = folder / "pending.json";
	Sent            sent    = Sent::Refused;
	std::error_code error;
	std::string     line = UtcTime() + " " + what + ": ";
	if (result.status == 201) {
		const Json answer = Json::parse(result.body, nullptr, false);
		sent = Sent::Yes;
		line += "sent";
		if (answer.is_object() && answer.contains("id")) {
			line += ", report #" + answer["id"].dump();
		}
		fs::remove(pending, error);
	} else if (result.status == 0 || result.status == 429 || result.status >= 500) {
		sent = Sent::Later;
		line += "not sent, the next start tries again";
		WriteText(pending, body);
	} else {
		line += "not accepted (" + std::to_string(result.status) + ")";
		fs::remove(pending, error);
	}
	WriteText(folder / "history.txt", line + "\n", true);
	return sent;
}

constexpr UINT kNoteMessage = WM_APP + 1;

LRESULT CALLBACK NoteWindow(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
	if (message == kNoteMessage &&
	    (lparam == NIN_BALLOONHIDE || lparam == NIN_BALLOONTIMEOUT || lparam == NIN_BALLOONUSERCLICK)) {
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(window, message, wparam, lparam);
}

// Tells the player what happened with a Windows notification. It has no button, takes no focus and goes
// away by itself. Windows keeps it back while a full-screen game runs or "Do not disturb" is on.
void TellPlayer(const wchar_t* title, const std::wstring& message) {
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSW       type {};
	type.lpfnWndProc   = NoteWindow;
	type.hInstance     = instance;
	type.lpszClassName = L"FaceoffCrashReport";
	RegisterClassW(&type);
	// A message-only window: never on the screen or in the taskbar.
	const HWND window = CreateWindowExW(0, type.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
	                                    nullptr, instance, nullptr);
	if (window == nullptr) {
		return;
	}
	NOTIFYICONDATAW note {};
	note.cbSize           = sizeof(note);
	note.hWnd             = window;
	note.uID              = 1;
	note.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_INFO;
	note.uCallbackMessage = kNoteMessage;
	note.hIcon            = LoadIconW(nullptr, MAKEINTRESOURCEW(32516)); // IDI_INFORMATION
	note.dwInfoFlags      = NIIF_INFO | NIIF_NOSOUND | NIIF_RESPECT_QUIET_TIME;
	wcscpy_s(note.szTip, L"Faceoff crash report");
	wcsncpy_s(note.szInfoTitle, title, _TRUNCATE);
	wcsncpy_s(note.szInfo, message.c_str(), _TRUNCATE);
	if (Shell_NotifyIconW(NIM_ADD, &note) != FALSE) {
		SetTimer(window, 1, 15000, [](HWND, UINT, UINT_PTR, DWORD) { PostQuitMessage(0); });
		MSG message {};
		while (GetMessageW(&message, nullptr, 0, 0) > 0) {
			DispatchMessageW(&message);
		}
		Shell_NotifyIconW(NIM_DELETE, &note);
	}
	DestroyWindow(window);
}

// Windows writes an event for a process that ends with a fail-fast, which no handler in the process sees: from abort(),
// a graphics driver or a damaged stack. It has the module and the place. It may come a moment after the end.
std::string PlaceFromEvents(HANDLE process, uint32_t code) {
	const HMODULE api = LoadLibraryExW(L"wevtapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (api == nullptr) {
		return {};
	}
	const auto get    = [api](const char* name) { return reinterpret_cast<void*>(GetProcAddress(api, name)); };
	const auto query  = reinterpret_cast<decltype(&EvtQuery)>(get("EvtQuery"));
	const auto next   = reinterpret_cast<decltype(&EvtNext)>(get("EvtNext"));
	const auto render = reinterpret_cast<decltype(&EvtRender)>(get("EvtRender"));
	const auto close  = reinterpret_cast<decltype(&EvtClose)>(get("EvtClose"));
	std::string place;
	if (query != nullptr && next != nullptr && render != nullptr && close != nullptr) {
		const DWORD id = GetProcessId(process);
		for (int attempt = 0; attempt < 10 && place.empty(); attempt++) {
			if (attempt != 0) {
				Sleep(1000);
			}
			const EVT_HANDLE found = query(nullptr, L"Application",
			                               L"*[System[Provider[@Name='Application Error'] and EventID=1000 and "
			                               L"TimeCreated[timediff(@SystemTime) <= 120000]]]",
			                               EvtQueryChannelPath | EvtQueryReverseDirection);
			if (found == nullptr) {
				break;
			}
			EVT_HANDLE event = nullptr;
			DWORD      count = 0;
			while (place.empty() && next(found, 1, &event, 1000, 0, &count) != FALSE && count == 1) {
				std::vector<wchar_t> xml(16 * 1024);
				DWORD                used = 0;
				DWORD                properties = 0;
				if (render(nullptr, event, EvtRenderEventXml, static_cast<DWORD>(xml.size() * sizeof(wchar_t)), xml.data(),
				           &used, &properties) != FALSE) {
					place = EventPlace(ToUtf8(xml.data()), id, code);
				}
				close(event);
			}
			close(found);
		}
	}
	FreeLibrary(api);
	return place;
}

int Watch(HANDLE process, const Shared& shared) {
	const Build build  = ReadBuild();
	const fs::path  folder = fs::current_path() / "_CrashReports";
	const auto      words  = PrivateWords();
	std::error_code error;
	const auto      started = GetTickCount64();
	if (fs::exists(folder / "pending.json", error)) {
		const std::string body = ReadEnds(folder / "pending.json", kMaxPending, 0);
		// A game folder that is not complete gives no report, also not a late one from an older version.
		const Json kept = Json::parse(body, nullptr, false);
		if (kept.is_object() && !Loader::MissingGameFilesInLog(kept.value("log", std::string {})).empty()) {
			fs::remove(folder / "pending.json", error);
		} else {
			Send(folder, body, "report from an earlier start");
		}
	}

	WaitForSingleObject(process, INFINITE);
	DWORD exit_code = 0;
	if (GetExitCodeProcess(process, &exit_code) == FALSE) {
		return 1;
	}
	const Kind kind = Classify(exit_code, shared.exception_ends_process.load() != 0,
	                           shared.fatal.load(std::memory_order_acquire) == 2, shared.frozen.load() != 0);
	if (kind == Kind::None || shared.setup_problem.load(std::memory_order_acquire) != 0) {
		return 0;
	}
	const auto  seconds = (GetTickCount64() - started) / 1000;
	std::string log     = shared.log_file[0] != L'\0' ? ReadEnds(shared.log_file, kLogHead, kLogTail) : std::string();
	// The check before the start (CheckGameFiles) ends such a game with a message. This is for a game that ran without it.
	if (const auto missing = Loader::MissingGameFilesInLog(log); !missing.empty()) {
		WriteText(folder / "history.txt", UtcTime() + " no report, the game folder is not complete\n", true);
		const std::string name(missing.front());
		TellPlayer(L"The NHL 27 game folder is not complete",
		           L"Missing: " + std::wstring(name.begin(), name.end()) +
		               L". Copy the whole game folder again from your own dump, with all its folders.");
		return 0;
	}
	const bool        seen  = shared.exception_ends_process.load() != 0 || shared.code == exit_code;
	const std::string place = kind == Kind::Exception && !seen ? PlaceFromEvents(process, exit_code) : std::string();
	const std::string crash = CrashText(kind, exit_code, shared, build, seconds, place);
	const std::string system = SystemText(log);
	if (shared.error_file[0] != L'\0' && std::wcscmp(shared.error_file, shared.log_file) != 0) {
		if (const std::string errors = ReadEnds(shared.error_file, 0, kErrorTail); !errors.empty()) {
			log += "\n=== errors ===\n" + errors;
		}
	}
	const std::string occurred = UtcTime();
	fs::create_directories(folder, error);
	const Json report = {{"format", "crosscrease-report"},
	                     {"version", 1},
	                     {"game", "nhl27"},
	                     {"kind", "crash"},
	                     {"packages", {{"faceoff-runtime", build.version.empty() ? KYTY_GIT_HASH : build.version}}},
	                     {"system", Scrub(system, words)},
	                     {"occurredAt", occurred},
	                     {"crash", Scrub(crash, words)},
	                     {"log", Scrub(log, words)}};
	// The log may hold bytes that are not UTF-8.
	const std::string body = report.dump(-1, ' ', false, Json::error_handler_t::replace);
	WriteText(folder / "last_report.json", body);
	if (const Sent sent = Send(folder, body, KindName(kind)); sent != Sent::Refused) {
		const wchar_t* title = kind == Kind::Freeze ? L"NHL 27 stopped responding" : L"NHL 27 closed unexpectedly";
		if (shared.broken_resource[0] != '\0') {
			TellPlayer(title, L"The game read damaged data. If it happens again, copy the game folder again. If that does not "
			                  L"help, test the PC's memory and update its BIOS, above all with a 13th or 14th gen Intel "
			                  L"processor.");
		} else if (sent == Sent::Yes) {
			TellPlayer(title, L"A crash report was sent to the PuckPeak/CrossCrease team. You do not have to send a log.");
		} else {
			TellPlayer(title, L"A crash report will be sent to the PuckPeak/CrossCrease team the next time you start the "
			                  L"game. You do not have to send a log.");
		}
	}
	return 0;
}

} // namespace

int WatchMain(int argc, char* argv[]) noexcept {
	// <exe> --crash-report-watch <process handle> <shared memory handle>, both inherited.
	if (argc < 4) {
		return ERROR_BAD_ARGUMENTS;
	}
	const auto  process = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(std::strtoull(argv[2], nullptr, 10)));
	const auto  mapping = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(std::strtoull(argv[3], nullptr, 10)));
	const auto* shared  = static_cast<const Shared*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(Shared)));
	if (shared == nullptr || shared->magic != kMagic) {
		return ERROR_INVALID_HANDLE;
	}
	try {
		return Watch(process, *shared);
	} catch (...) {
		return ERROR_UNHANDLED_EXCEPTION;
	}
}

#else

int WatchMain(int /*argc*/, char* /*argv*/[]) noexcept {
	return 1;
}
void Start() noexcept {}
void NoteFatal(std::string_view /*text*/, const char* /*file*/, int /*line*/) noexcept {}
void NoteException(uint32_t /*code*/, uint64_t /*address*/, uint32_t /*access*/, uint64_t /*access_address*/,
                   const void* /*context*/, bool /*ends_process*/) noexcept {}
void NoteFreeze(const char* /*reason*/, const char* /*state*/) noexcept {}
void NoteRunning() noexcept {}
void NoteClosing() noexcept {}
void NoteSetupProblem() noexcept {}

#endif

} // namespace Common::CrashReport
