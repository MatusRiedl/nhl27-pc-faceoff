#include "libs/crosscreaseDiscord.h"

#ifdef _WIN32
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <windows.h>

namespace {
using Json = nlohmann::json;
using namespace std::chrono_literals;

struct Pipe {
	HANDLE handle;
	~Pipe() { CloseHandle(handle); }

	// The worker owns the only outstanding operation. Cancel and drain it before
	// releasing its buffer, even if Discord stalls during process shutdown.
	bool Transfer(std::stop_token stop, void* buffer, DWORD size, bool write, bool idle = false) const {
		auto* data = static_cast<char*>(buffer);
		auto deadline = std::chrono::steady_clock::now() + 5s;
		while (size && !stop.stop_requested()) {
			OVERLAPPED op{};
			DWORD count = 0;
			if (!(write ? WriteFile(handle, data, size, &count, &op) : ReadFile(handle, data, size, &count, &op))) {
				if (GetLastError() != ERROR_IO_PENDING) return false;
				while (WaitForSingleObject(handle, 250) == WAIT_TIMEOUT) {
					if (stop.stop_requested() || (!idle && std::chrono::steady_clock::now() >= deadline)) {
						CancelIoEx(handle, &op);
						GetOverlappedResult(handle, &op, &count, TRUE);
						return false;
					}
				}
				if (!GetOverlappedResult(handle, &op, &count, TRUE)) return false;
			}
			if (!count) return false;
			data += count;
			size -= count;
			idle = false;
		}
		return size == 0;
	}

	bool Send(std::stop_token stop, DWORD opcode, std::string body) const {
		DWORD header[] = {opcode, static_cast<DWORD>(body.size())};
		return Transfer(stop, header, sizeof(header), true) && Transfer(stop, body.data(), header[1], true);
	}
};

void Session(const Pipe& pipe, std::stop_token stop, const std::string& activity) {
	if (!pipe.Send(stop, 0, R"({"v":1,"client_id":"1587400851125833831"})")) return;
	bool sent = false;
	bool accepted = false;
	while (!stop.stop_requested()) {
		DWORD header[2]{};
		if (!pipe.Transfer(stop, header, sizeof(header), false, accepted) || header[1] > 65536) return;
		std::string body(header[1], '\0');
		if (!pipe.Transfer(stop, body.data(), header[1], false)) return;
		if (header[0] == 3) {
			if (!pipe.Send(stop, 4, body)) return;
			continue;
		}
		if (header[0] != 1) return;
		const auto reply = Json::parse(body, nullptr, false);
		if (!reply.is_object() || (reply.contains("evt") && reply["evt"] == "ERROR")) return;
		if (!sent && reply.contains("evt") && reply["evt"] == "READY") {
			if (!pipe.Send(stop, 1, activity)) return;
			sent = true;
		} else if (sent && reply.contains("nonce") && reply["nonce"] == "nhl27" &&
		           reply.contains("cmd") && reply["cmd"] == "SET_ACTIVITY") {
			accepted = true;
			if (!reply.contains("data") || !reply["data"].contains("assets")) return;
			const auto& assets = reply["data"]["assets"];
			std::printf("CrossCrease Discord: accepted, cover=%d badge=%d\n",
			            assets.contains("large_image"), assets.contains("small_image"));
			std::fflush(stdout);
		}
	}
}

void Publish(std::stop_token stop) noexcept {
	try {
		const Json assets = {{"large_image", "cover"}, {"large_text", "NHL 27"},
		                     {"small_image", "https://crosscrease.com/assets/apple-touch-icon.png"},
		                     {"small_text", "CrossCrease"}};
		const Json activity = {{"details", "Plays on CrossCrease"}, {"assets", assets},
		                       {"timestamps", {{"start", std::time(nullptr)}}}};
		const Json args = {{"pid", GetCurrentProcessId()}, {"activity", activity}};
		const auto payload = Json{{"cmd", "SET_ACTIVITY"}, {"nonce", "nhl27"}, {"args", args}}.dump();
		while (!stop.stop_requested()) {
			for (int i = 0; i < 10 && !stop.stop_requested(); ++i) {
				const auto name = R"(\\.\pipe\discord-ipc-)" + std::to_string(i);
				HANDLE handle = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
				                            OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
				if (handle == INVALID_HANDLE_VALUE) continue;
				Session(Pipe{handle}, stop, payload);
				break;
			}
			for (int i = 0; i < 20 && !stop.stop_requested(); ++i) std::this_thread::sleep_for(250ms);
		}
	} catch (...) {
		// Presence is optional. A failed IPC session must never terminate gameplay.
	}
}
} // namespace
#endif

std::jthread CrossCrease::StartDiscord(std::string_view title_id) noexcept {
#ifdef _WIN32
	const char* setting = std::getenv("KYTY_NHL27_DISCORD");
	if (title_id == "PPSA34063" && (!setting || std::string_view(setting) == "1")) {
		try {
			return std::jthread(Publish);
		} catch (...) {
			// Thread creation failed. Continue without presence.
		}
	}
#endif
	return {};
}
