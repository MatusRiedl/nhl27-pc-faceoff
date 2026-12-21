// Tests for the online settings (libs/crosscreaseOnline.h): host names, ports, HTTP routes, and that a missing or broken
// settings file refuses each name. The settings load once per process, so each case is a run of this program of its own.
// Nothing leaves this PC: the only connection goes to 127.0.0.1.

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "libs/crosscreaseOnline.h"
#include "libs/httpBody.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {

namespace Online = Libs::CrossCreaseOnline;
using Online::HostResult;
using Online::HttpRoute;

int g_failed = 0;

void Check(bool ok, const char* what) {
	if (!ok) {
		std::printf("FAILED: %s\n", what);
		g_failed++;
	}
}

uint32_t Ip(const char* text) {
	in_addr addr {};
	inet_pton(AF_INET, text, &addr);
	uint32_t out = 0;
	std::memcpy(&out, &addr, sizeof(out));
	return out;
}

HostResult Resolve(const char* name, uint32_t* addr = nullptr) {
	uint32_t   found  = 0;
	const auto result = Online::ResolveHost(name, &found);
	if (addr != nullptr) {
		*addr = found;
	}
	return result;
}

bool Refused(const char* name) {
	return Resolve(name) == HostResult::Blocked;
}

const char* const kEaNames[] = {"ea.com",          "accounts.grpc.ea.com", "WINTER15.GOSREDIRECTOR.EA.COM", "x.easports.com",
                                "a.b.tnt-ea.com.", "playstation.net",      "asm.np.community.playstation.net", "www.playstation.com"};

std::filesystem::path Folder() {
	return std::filesystem::temp_directory_path() / "kyty_online_tests";
}

void SetConfig(const std::string& path) {
#if defined(_WIN32)
	_putenv_s("CROSSCREASE_ONLINE_CONFIG", path.c_str());
#else
	setenv("CROSSCREASE_ONLINE_CONFIG", path.c_str(), 1);
#endif
}

// Writes the settings of this case and names them in the environment, before the first call into the online code.
void Use(const std::string& name, const std::string& text) {
	const auto path = Folder() / (name + ".json");
	std::ofstream(path, std::ios::binary) << text;
	SetConfig(path.string());
}

std::string TraceFile() {
	auto text = (Folder() / "trace.log").string();
	for (auto& c: text) {
		if (c == '\\') {
			c = '/';
		}
	}
	return text;
}

std::string Settings(const std::string& extra, const std::string& gateway = "203.0.113.7:31328") {
	return R"({"schema":1,"hosts":{"_comment":"x","*.ea.com":"203.0.113.7","*.easports.com":"203.0.113.7",)"
	       R"("*.special.ea.com":"203.0.113.9","exact.example.net":"203.0.113.8","bad.ea.com":"not an address"},)"
	       R"("port_map":{"443":10443,"0":5,"70000":5,"80":"text"},"trace_call_limit":0,"trace_file":")" +
	       TraceFile() + R"(","http_gateway":")" + gateway + "\"" + extra + "}";
}

// Every name is refused: the state for a settings file that can't be used.
void CheckAllRefused() {
	Check(!Online::Enabled(), "broken settings: not online");
	for (const auto* name: kEaNames) {
		Check(Refused(name), name);
	}
	Check(Refused("example.org"), "broken settings: other names are refused too");
	Check(Online::HttpRouteFor("https://accounts.ea.com/x") == HttpRoute::Blocked, "broken settings: HTTP is refused");
	Check(Online::HttpRouteFor("no url") == HttpRoute::Blocked, "broken settings: HTTP is refused for any text");
	Check(!Online::HttpGatewayConfigured(), "broken settings: no gateway");
	Check(Online::RemapPort(Ip("203.0.113.7"), 443) == 443, "broken settings: ports stay");
	Check(Online::AccountId(5) == 5 && Online::OnlineId("Kyty") == "Kyty", "broken settings: the offline identity");
	char code[8] = {};
	Check(!Online::AuthorizationCode("s", code, sizeof(code), nullptr), "broken settings: no sign-in code");
}

void Offline() {
	SetConfig("");
	Check(!Online::Enabled(), "no settings: offline");
	for (const auto* name: kEaNames) {
		Check(Refused(name), name);
	}
	for (const auto* name: {"example.org", "notea.com", "ea.com.example.org", "myplaystation.net"}) {
		Check(Resolve(name) == HostResult::NotHandled, name);
	}
	Check(Online::HttpRouteFor("https://accounts.ea.com/") == HttpRoute::NotHandled, "offline: HTTP stays as it was");
	Check(Online::RemapPort(Ip("203.0.113.7"), 443) == 443, "offline: ports stay");
}

void MissingFile() {
	SetConfig((Folder() / "not-there.json").string());
	CheckAllRefused();
}

void NotJson() {
	Use("notjson", "{\"hosts\": ");
	CheckAllRefused();
}

void EmptyFile() {
	Use("empty", "");
	CheckAllRefused();
}

void NotAnObject() {
	Use("list", "[1, 2]");
	CheckAllRefused();
}

void WrongType() {
	Use("wrongtype", R"({"hosts":{"*.ea.com":"203.0.113.7"},"block_unlisted_hosts":"yes"})");
	CheckAllRefused();
}

void WrongNumber() {
	Use("wrongnumber", R"({"hosts":{"*.ea.com":"203.0.113.7"},"http_gateway":31328})");
	CheckAllRefused();
}

// What Faceoff writes: the mapped names go to the server, each other name is refused.
void Online1() {
	Use("online", Settings(R"(,"block_unlisted_hosts":true,"online_id":"A23456789012345678","account_id":"2000000007","auth_code":"name:key")"));
	Check(Online::Enabled(), "online");
	uint32_t addr = 0;
	Check(Resolve("accounts.grpc.ea.com", &addr) == HostResult::Mapped && addr == Ip("203.0.113.7"), "a name under *.ea.com");
	Check(Resolve("ACCOUNTS.EA.COM", &addr) == HostResult::Mapped && addr == Ip("203.0.113.7"), "upper case");
	Check(Resolve("x.special.ea.com", &addr) == HostResult::Mapped && addr == Ip("203.0.113.9"), "the longest ending wins");
	Check(Resolve("exact.example.net", &addr) == HostResult::Mapped && addr == Ip("203.0.113.8"), "an exact name");
	Check(Resolve("bad.ea.com", &addr) == HostResult::Mapped && addr == Ip("203.0.113.7"), "a bad address is skipped");
	for (const auto* name: {"ea.com", "accounts.ea.com.", "x.tnt-ea.com", "playstation.net", "example.org", "notea.com", "exact.example.net.org",
	                        "_comment", ""}) {
		Check(Refused(name), name);
	}
	Check(Resolve("localhost") == HostResult::NotHandled, "localhost");
	Check(Online::RemapPort(Ip("203.0.113.7"), 443) == 10443, "443 of the server");
	Check(Online::RemapPort(Ip("203.0.113.9"), 443) == 10443, "443 of a second mapped address");
	Check(Online::RemapPort(Ip("203.0.113.7"), 80) == 80, "a port that is not listed");
	Check(Online::RemapPort(Ip("198.51.100.1"), 443) == 443, "another address keeps its port");
	Check(Online::HttpRouteFor("https://a.ea.com/x") == HttpRoute::Gateway, "HTTP to a mapped name");
	Check(Online::HttpRouteFor("https://u:p@a.ea.com:8443/x") == HttpRoute::Gateway, "HTTP with user and port");
	Check(Online::HttpRouteFor("https://example.org/a.ea.com") == HttpRoute::Blocked, "HTTP: only the host counts");
	Check(Online::HttpRouteFor("https://asm.np.community.playstation.net/") == HttpRoute::Blocked, "HTTP to a PSN name");
	Check(Online::HttpGatewayConfigured(), "gateway");
	Check(Online::OnlineId("Kyty") == "A234567890123456", "the online ID has 16 characters at most");
	Check(Online::AccountId(5) == 2000000007u, "account number as text");
	char code[5]   = {1, 1, 1, 1, 1};
	int  issuer_id = 0;
	Check(Online::AuthorizationCode("s", code, sizeof(code), &issuer_id) && std::strcmp(code, "name") == 0 && issuer_id == 1,
	      "the sign-in code never goes over the buffer");
}

// Settings that forget the rule for other names: EA and PSN names are still refused.
void OnlineNotBlocking() {
	Use("open", Settings(""));
	Check(Resolve("accounts.ea.com") == HostResult::Mapped, "mapped name");
	for (const auto* name: {"ea.com", "x.tnt-ea.com", "accounts.ea.com.", "asm.np.community.playstation.net"}) {
		Check(Refused(name), name);
	}
	Check(Resolve("example.org") == HostResult::NotHandled, "another name");
}

void OnlineNoHosts() {
	Use("nohosts", R"({"trace_file":"","trace_call_limit":0})");
	Check(Online::Enabled(), "online without a host map");
	for (const auto* name: kEaNames) {
		Check(Refused(name), name);
	}
	Check(!Online::HttpGatewayConfigured(), "no gateway in the settings");
}

// An IPv4 address is needed: a name in http_gateway gives no gateway (and no lookup).
void BadGateway() {
	Use("badgateway", Settings(R"(,"block_unlisted_hosts":true)", "server.example.org:31328"));
	Check(!Online::HttpGatewayConfigured(), "a name is no gateway address");
	Check(Online::HttpRouteFor("https://a.ea.com/x") == HttpRoute::NotHandled, "mapped, but no gateway: no request");
}

// A request goes to the gateway as plain HTTP with the original host in X-CrossCrease-*; chunks are joined.
void Gateway() {
#if defined(_WIN32)
	WSADATA data {};
	WSAStartup(MAKEWORD(2, 2), &data);
#endif
	const auto  listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in at {};
	at.sin_family      = AF_INET;
	at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#if defined(_WIN32)
	int length = sizeof(at);
#else
	socklen_t length = sizeof(at);
#endif
	Check(bind(listener, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0 && listen(listener, 1) == 0 &&
	          getsockname(listener, reinterpret_cast<sockaddr*>(&at), &length) == 0,
	      "a local port");
	std::string request;
	std::thread server([&] {
		const auto client = accept(listener, nullptr, nullptr);
		char       buffer[4096];
		while (request.find("\r\n\r\nbody") == std::string::npos) {
			const auto n = recv(client, buffer, sizeof(buffer), 0);
			if (n <= 0) {
				break;
			}
			request.append(buffer, static_cast<size_t>(n));
		}
		const std::string answer = "HTTP/1.1 201 Created\r\nTransfer-Encoding: chunked\r\nX-A: b\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n";
		send(client, answer.data(), static_cast<int>(answer.size()), 0);
#if defined(_WIN32)
		closesocket(client);
#else
		close(client);
#endif
	});
	Use("gateway", Settings(R"(,"block_unlisted_hosts":true)", "127.0.0.1:" + std::to_string(ntohs(at.sin_port))));
	Online::HttpExchange x;
	x.method  = "POST";
	x.url     = "https://a.ea.com/path?q=1";
	x.body    = "body";
	x.headers = {{"Host", "evil"}, {"Content-Length", "999"}, {"Authorization", "t"}};
	Online::HttpPerform(&x);
	server.join();
	Check(x.error == Online::HttpExchange::Error::None && x.status == 201 && x.response_body == "abcde", "the answer");
	Check(x.response_headers.find("Content-Length: 5\r\n\r\n") != std::string::npos &&
	          x.response_headers.find("chunked") == std::string::npos,
	      "the headers for the game");
	Check(request.rfind("POST /path?q=1 HTTP/1.1\r\nHost: a.ea.com\r\n", 0) == 0, "the request line and the host");
	Check(request.find("X-CrossCrease-Scheme: https\r\n") != std::string::npos &&
	          request.find("X-CrossCrease-Host: a.ea.com\r\n") != std::string::npos &&
	          request.find("X-CrossCrease-Port: 443\r\n") != std::string::npos,
	      "where the request was for");
	Check(request.find("evil") == std::string::npos && request.find("999") == std::string::npos &&
	          request.find("Authorization: t\r\n") != std::string::npos && request.find("Content-Length: 4\r\n") != std::string::npos,
	      "the game's headers");

	Online::HttpExchange refused;
	refused.method             = "GET";
	refused.url                = "https://a.ea.com/";
	refused.connect_timeout_ms = 500;
#if defined(_WIN32)
	closesocket(listener);
#else
	close(listener);
#endif
	Online::HttpPerform(&refused);
	Check(refused.error != Online::HttpExchange::Error::None, "no server: an error, no answer");
}

// The trace holds names, addresses and sizes only: never the sign-in code.
void TraceHasNoSecret() {
	std::filesystem::remove(Folder() / "trace.log");
	Use("secret", Settings(R"(,"block_unlisted_hosts":true,"online_id":"Tester","account_id":7,"auth_code":"Tester:s3cr3tk3y")"));
	char code[64] = {};
	Check(Online::AuthorizationCode("scope", code, sizeof(code), nullptr), "a code");
	(void)Resolve("accounts.ea.com");
	Online::TraceConnected(140);
	const uint8_t alert[7] = {21, 3, 3, 0, 2, 2, 48};
	Online::TraceIo(false, 140, alert, sizeof(alert), 0, false);
	Online::TraceIo(false, 140, alert, 0, 0, false);
	Online::TraceClosed(140);
	std::ifstream     file(Folder() / "trace.log", std::ios::binary);
	const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	Check(text.find("dns accounts.ea.com -> mapped") != std::string::npos, "the trace has the name");
	Check(text.find("TLS alert level=2 code=48") != std::string::npos, "the trace has the TLS alert");
	Check(text.find("the server closed") != std::string::npos, "the trace says who closed");
	Check(text.find("s3cr3tk3y") == std::string::npos, "the trace has no sign-in code");
}

// A body in several pieces goes out once, whole, when the declared length is there (NHL 27's roster upload).
void BodyInPieces() {
	using Libs::Network::HttpAddBody;
	const std::string roster(40000, 'r');
	std::string       body;
	int               ready = 0;
	for (size_t at = 0; at < roster.size(); at += 16384) {
		const size_t n = std::min<size_t>(16384, roster.size() - at);
		ready += HttpAddBody(&body, roster.data() + at, n, roster.size()) ? 1 : 0;
		Check((ready == 1) == (at + n == roster.size()), "only the last piece completes the body");
	}
	Check(ready == 1 && body == roster, "the body is whole");

	std::string one;
	Check(HttpAddBody(&one, "abc", 3, 3) && one == "abc", "one piece with its length goes out at once");
	std::string none;
	Check(HttpAddBody(&none, "abc", 3, 0) && none == "abc", "no declared length: goes out at once");
	std::string get;
	Check(HttpAddBody(&get, nullptr, 0, 0) && get.empty(), "a request without a body goes out at once");
	std::string cut;
	Check(!HttpAddBody(&cut, "abc", 3, 10), "a part waits");
	Check(HttpAddBody(&cut, nullptr, 0, 10) && cut == "abc", "a call without data ends the body");
}

struct Case {
	const char* name;
	void (*run)();
};

constexpr Case kCases[] = {{"offline", Offline},
                           {"missing-file", MissingFile},
                           {"not-json", NotJson},
                           {"empty-file", EmptyFile},
                           {"not-an-object", NotAnObject},
                           {"wrong-type", WrongType},
                           {"wrong-number", WrongNumber},
                           {"online", Online1},
                           {"online-not-blocking", OnlineNotBlocking},
                           {"online-no-hosts", OnlineNoHosts},
                           {"bad-gateway", BadGateway},
                           {"gateway", Gateway},
                           {"trace", TraceHasNoSecret},
                           {"body-in-pieces", BodyInPieces}};

} // namespace

int main(int argc, char** argv) {
	std::error_code error;
	std::filesystem::create_directories(Folder(), error);
	if (argc > 1) {
		for (const auto& test: kCases) {
			if (std::strcmp(test.name, argv[1]) == 0) {
				test.run();
				std::fflush(stdout);
				return g_failed == 0 ? 0 : 1;
			}
		}
		std::printf("no case %s\n", argv[1]);
		return 2;
	}
	int failed = 0;
	for (const auto& test: kCases) {
		std::fflush(stdout);
		// The outer quotes are for cmd.exe, which takes one pair away.
#if defined(_WIN32)
		const auto command = "\"\"" + std::string(argv[0]) + "\" " + test.name + "\"";
#else
		const auto command = "\"" + std::string(argv[0]) + "\" " + test.name;
#endif
		const int result = std::system(command.c_str());
		if (result != 0) {
			std::printf("case %s: %d\n", test.name, result);
			failed++;
		}
	}
	std::filesystem::remove_all(Folder(), error);
	std::printf("%zu cases, %d failed\n", std::size(kCases), failed);
	return failed == 0 ? 0 : 1;
}
