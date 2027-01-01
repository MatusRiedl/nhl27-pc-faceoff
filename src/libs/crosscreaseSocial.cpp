#include "libs/crosscreaseSocial.h"

#include "graphics/presentation/window/hostInput.h"
#include "libs/controller.h"
#include "libs/crosscreaseLive.h"
#include "libs/crosscreaseOnline.h"
#include "loader/systemContent.h"

#include <SDL3/SDL.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

namespace Libs::CrossCreaseSocial {
namespace {

using Json = nlohmann::json;

constexpr const char* URL       = "https://update.layer.ea.com/crosscrease/social/v2";
constexpr const char* SIGNATURE = "crosscrease-social-v2";

// --- Faceoff safety rules for the ALPHA (kept from the v0.6 review of the first panel) ----------
// - The Online Versus button presses start only after this player's own Accept on a friend's challenge: Post
//   sees that click's request. A server reply or a friend's click alone never presses buttons; the friend who
//   sent the challenge gets the panel's notice to go to Online Versus.
// - A key or pad press of the player stops the presses at once.
// - Names and texts from the server are cut to MAX_SERVER_TEXT bytes, lists to MAX_SERVER_LIST entries; a reply over
//   MAX_REPLY_BYTES or nested deeper than MAX_REPLY_DEPTH counts as no reply.
// - Closing the panel releases held keys (key-ups go to the panel while it is open), except while the presses run.
constexpr int64_t ACCEPT_VALID_MS = 120000; // an Accept starts presses only for this long
constexpr size_t  MAX_SERVER_TEXT = 1000;
constexpr size_t  MAX_SERVER_LIST = 1000;
constexpr size_t  MAX_REPLY_BYTES = 1024 * 1024;
constexpr int     MAX_REPLY_DEPTH = 32;

std::atomic<int64_t>  g_local_accept_ms {0}; // steady-clock ms of this player's last Accept; 0: none
std::atomic<uint64_t> g_player_input {0};    // the player's key and pad presses (ProcessInput)
std::atomic<uint64_t> g_nav_mark {0};        // g_player_input when the presses started
std::atomic<bool>     g_nav_running {false}; // the Online Versus presses run

int64_t NowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

bool NavCancelled() {
	return g_player_input.load(std::memory_order_relaxed) != g_nav_mark.load(std::memory_order_relaxed);
}

std::string Capped(std::string text) {
	if (text.size() <= MAX_SERVER_TEXT) return text;
	size_t end = MAX_SERVER_TEXT;
	while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u) end--; // a whole UTF-8 character
	text.resize(end);
	return text;
}

// Cuts the names, texts and lists in a server reply (chat, players, places). False: nested too deep.
bool CapTexts(Json& value, int depth = 0) {
	if (depth > MAX_REPLY_DEPTH) return false;
	if (value.is_object()) {
		for (auto& item: value.items()) {
			const std::string& key = item.key();
			if (item.value().is_string()) {
				if (key == "text" || key == "name" || key == "gameName" || key == "label") {
					item.value() = Capped(item.value().get<std::string>());
				}
			} else if (!CapTexts(item.value(), depth + 1)) {
				return false;
			}
		}
	} else if (value.is_array()) {
		if (value.size() > MAX_SERVER_LIST) value.erase(value.begin() + MAX_SERVER_LIST, value.end());
		for (auto& item: value) {
			if (!CapTexts(item, depth + 1)) return false;
		}
	}
	return true;
}

// --- Requests ----------------------------------------------------------------------------------

std::string Sign(const std::string& key, const std::string& text) {
#if defined(_WIN32)
	BCRYPT_ALG_HANDLE  algorithm = nullptr;
	BCRYPT_HASH_HANDLE hash      = nullptr;
	unsigned char      digest[32] {};
	bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0;
	if (ok) {
		ok = BCryptCreateHash(algorithm, &hash, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
		                      static_cast<ULONG>(key.size()), 0) >= 0;
	}
	if (ok) {
		ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(text.data())), static_cast<ULONG>(text.size()),
		                    0) >= 0;
	}
	if (ok) ok = BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
	if (hash != nullptr) BCryptDestroyHash(hash);
	if (algorithm != nullptr) BCryptCloseAlgorithmProvider(algorithm, 0);
	if (!ok) return {};
	constexpr char hex[] = "0123456789abcdef";
	std::string    result;
	for (unsigned char byte: digest) {
		result += hex[byte >> 4];
		result += hex[byte & 15];
	}
	return result;
#else
	(void)key;
	(void)text;
	return {}; // No friends panel until this platform has a native signer.
#endif
}

std::string g_auth; // the player's CrossCrease sign-in secret (set once in Start)

// A fresh request id for every signed request: the server refuses a signature it has already seen
// (the gateway is plain HTTP, so a request could be copied and sent again).
std::string RequestId() {
	static thread_local std::random_device device;
	static constexpr char HEX[] = "0123456789abcdef";
	std::string out;
	for (int i = 0; i < 8; ++i) {
		const unsigned value = device();
		for (int shift = 0; shift < 32; shift += 8) {
			out += HEX[(value >> (shift + 4)) & 15];
			out += HEX[(value >> shift) & 15];
		}
	}
	return out; // 64 hex characters
}

Panel::Reply Post(const Json& payload) {
	// The panel sends this only when the player clicks Accept on a friend's challenge.
	if (payload.is_object() && payload.value("op", Json()) == "challenge_respond" && payload.value("accept", Json()) == true) {
		g_local_accept_ms.store(NowMs());
	}
	const auto timestamp =
	    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	Json signed_payload = payload;
	signed_payload["rid"] = RequestId();
	const std::string text = signed_payload.dump();
	CrossCreaseOnline::HttpExchange exchange;
	exchange.method  = "POST";
	exchange.url     = URL;
	exchange.headers = {{"Content-Type", "application/json"}};
	exchange.body    = Json {{"onlineId", CrossCreaseOnline::OnlineId("")},
	                         {"time", timestamp},
	                         {"payload", text},
	                         {"signature", Sign(g_auth, std::string(SIGNATURE) + "\n" + std::to_string(timestamp) + "\n" + text)}}
	                    .dump();
	exchange.connect_timeout_ms = 3000;
	exchange.recv_timeout_ms    = 5000;
	CrossCreaseOnline::HttpPerform(&exchange);
	Panel::Reply reply;
	reply.body = Json::object();
	if (exchange.error != CrossCreaseOnline::HttpExchange::Error::None) return reply;
	if (exchange.response_body.size() > MAX_REPLY_BYTES) return reply; // as if the service could not be reached
	reply.status = exchange.status;
	try {
		reply.body = Json::parse(exchange.response_body);
	} catch (...) {
		reply.body = Json::object();
	}
	if (!reply.body.is_object() || !CapTexts(reply.body)) reply.body = Json::object();
	return reply;
}

// --- Where the player is ------------------------------------------------------------------------

std::string PeriodText(int32_t period) {
	static const std::array<const char*, 3> names {"1st", "2nd", "3rd"};
	return period >= 0 && period < 3 ? names[static_cast<size_t>(period)] : period == 3 ? "OT" : "OT" + std::to_string(period - 2);
}

Json Where() {
	const std::string status = Panel::SelfStatus();
	if (status == "match") {
		Json                    where = {{"place", "online_match"}, {"label", "Online match"}};
		CrossCreaseLive::Match match;
		if (CrossCreaseLive::Current(&match)) {
			const int32_t seconds = std::max(0, match.ticks) / 30;
			char          clock[16];
			std::snprintf(clock, sizeof(clock), "%d:%02d", seconds / 60, seconds % 60);
			where["period"] = PeriodText(match.period);
			where["clock"]  = clock;
			if (match.home_score >= 0 && match.away_score >= 0) {
				where["homeScore"] = std::min(match.home_score, 99);
				where["awayScore"] = std::min(match.away_score, 99);
			}
		}
		return where;
	}
	if (status == "versus" || status == "searching") return {{"place", "online_versus"}, {"label", "Online Versus"}};
	if (status == "chel") return {{"place", "world_of_chel"}, {"label", "World of CHEL"}};
	return nullptr;
}

// --- Into Online Versus --------------------------------------------------------------------------
// NHL 27 cannot open a mode from outside the game, so after a challenge is accepted Faceoff presses the
// buttons a player would press: main menu -> Online tab -> Online Versus -> Play Online Versus, which
// opens team selection. The main menu's tabs (For You, Online, Offline, More) wrap around, so the route
// depends on the selected tab. The game keeps the tab index (0-3) in UI objects with the vtable below;
// which object and field changes every start, so Faceoff presses R1 four times (once around, back to the
// same tab) and keeps the field that counted along. No such field: the player is not in the main menu,
// and nothing else is pressed. Only for NHL 27 v01.003.001 and only while the player is idle online
// (not searching, in a lobby, in a match or in World of CHEL); the panel checks that before calling.
constexpr uint64_t UI_VTABLE         = 0x0ea815c0; // vaddr, NHL 27 PPSA34063 v01.003.001
constexpr uint64_t HEAP_FROM         = 0x1000000000, HEAP_TO = 0x1300000000;
constexpr int      UI_FIELDS         = 64; // 32-bit words read per object
constexpr uint32_t TAB_COUNT         = 4, TAB_ONLINE = 1;
constexpr int      ONLINE_VERSUS_ROW = 3; // Connected Franchise, Hockey Ultimate Team, World of CHEL, Online Versus
constexpr auto     TAB_SETTLE        = std::chrono::milliseconds(1300);

uint64_t g_eboot_base = 0; // 0: navigation not supported for this game version

using Fields = std::array<uint32_t, UI_FIELDS>;

bool ReadSafe(uint64_t address, void* out, size_t size) {
#if defined(_WIN32)
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), out, size, &got) != 0 && got == size;
#else
	return false;
#endif
}

std::vector<uint64_t> FindUiObjects(uint64_t vtable) {
	std::vector<uint64_t> found;
#if defined(_WIN32)
	std::vector<uint64_t>    chunk(512 * 1024); // 4 MB
	MEMORY_BASIC_INFORMATION info {};
	for (uint64_t at = HEAP_FROM; at < HEAP_TO && VirtualQuery(reinterpret_cast<LPCVOID>(at), &info, sizeof(info)) != 0;
	     at = reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize) {
		if (info.State != MEM_COMMIT || (info.Protect != PAGE_READWRITE && info.Protect != PAGE_EXECUTE_READWRITE)) continue;
		const uint64_t from = reinterpret_cast<uint64_t>(info.BaseAddress), to = from + info.RegionSize;
		for (uint64_t part = from; part < to; part += chunk.size() * 8) {
			const size_t words = static_cast<size_t>(std::min<uint64_t>(chunk.size(), (to - part) / 8));
			if (!ReadSafe(part, chunk.data(), words * 8)) continue;
			for (size_t w = 0; w < words; w++) {
				if (chunk[w] == vtable) found.push_back(part + w * 8);
			}
		}
	}
#endif
	return found;
}

std::vector<Fields> Snapshot(const std::vector<uint64_t>& objects) {
	std::vector<Fields> out(objects.size());
	for (size_t i = 0; i < objects.size(); i++) {
		if (!ReadSafe(objects[i], out[i].data(), sizeof(Fields))) out[i].fill(0xffffffffu);
	}
	return out;
}

// False when the player pressed a key or a pad button since the presses started: then nothing more is pressed.
bool Press(uint32_t button, std::chrono::milliseconds after) {
	if (NavCancelled()) return false;
	Controller::SetButton(Controller::HOST_INPUT_CONTROLLER_ID, button, true);
	std::this_thread::sleep_for(std::chrono::milliseconds(120));
	Controller::SetButton(Controller::HOST_INPUT_CONTROLLER_ID, button, false);
	std::this_thread::sleep_for(after);
	return !NavCancelled();
}

// The selected main-menu tab and where the game keeps it; false when the main menu is not shown.
bool FindTab(uint32_t* tab, uint64_t* where) {
	const auto objects = FindUiObjects(g_eboot_base + UI_VTABLE);
	if (objects.empty()) return false;
	std::vector<std::vector<Fields>> seen;
	seen.push_back(Snapshot(objects));
	for (uint32_t i = 0; i < TAB_COUNT; i++) {
		if (!Press(Controller::PAD_BUTTON_R1, TAB_SETTLE)) return false;
		seen.push_back(Snapshot(objects));
	}
	bool found = false;
	for (size_t o = 0; o < objects.size(); o++) {
		for (int f = 0; f < UI_FIELDS; f++) {
			bool counts = seen[TAB_COUNT][o][f] == seen[0][o][f];
			for (uint32_t i = 0; counts && i < TAB_COUNT; i++) {
				counts = seen[i][o][f] < TAB_COUNT && seen[i + 1][o][f] == (seen[i][o][f] + 1) % TAB_COUNT;
			}
			if (!counts) continue;
			if (found && seen[0][o][f] != *tab) return false; // two different answers: do not guess
			found  = true;
			*tab   = seen[0][o][f];
			*where = objects[o] + 4 * static_cast<uint64_t>(f);
		}
	}
	return found;
}

// Host::into_online_versus: true once the server reports the player in the Online Versus lobby.
bool IntoOnlineVersus(const std::string& /*mode*/) {
	if (g_eboot_base == 0) return false;
	// Only after this player's own Accept (see the safety rules at the top).
	const int64_t accepted = g_local_accept_ms.exchange(0);
	if (accepted == 0 || NowMs() - accepted > ACCEPT_VALID_MS) return false;
	g_nav_mark.store(g_player_input.load(std::memory_order_relaxed), std::memory_order_relaxed);
	struct Running {
		Running() { g_nav_running.store(true); }
		~Running() { g_nav_running.store(false); }
	} running;
	uint32_t tab   = 0;
	uint64_t where = 0;
	if (!FindTab(&tab, &where)) return false;
	// Changing the tab puts the list cursor on its first row, so arrive from another tab.
	if (tab == TAB_ONLINE) {
		if (!Press(Controller::PAD_BUTTON_R1, TAB_SETTLE)) return false;
		tab = (tab + 1) % TAB_COUNT;
	}
	const uint32_t right = (TAB_ONLINE + TAB_COUNT - tab) % TAB_COUNT;
	const uint32_t steps = right <= 2 ? right : TAB_COUNT - right;
	for (uint32_t i = 0; i < steps; i++) {
		if (!Press(right <= 2 ? Controller::PAD_BUTTON_R1 : Controller::PAD_BUTTON_L1, TAB_SETTLE)) return false;
	}
	uint32_t now = 0;
	if (!ReadSafe(where, &now, sizeof(now)) || now != TAB_ONLINE) return false;
	for (int i = 0; i < ONLINE_VERSUS_ROW; i++) {
		if (!Press(Controller::PAD_BUTTON_DOWN, std::chrono::milliseconds(350))) return false;
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	if (!Press(Controller::PAD_BUTTON_CROSS, std::chrono::milliseconds(3500))) return false; // Online Versus
	if (!Press(Controller::PAD_BUTTON_CROSS, std::chrono::milliseconds(500))) return false;  // Play Online Versus
	// The server reports the Online Versus lobby within a few seconds.
	for (int i = 0; i < 24; i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		if (Panel::SelfStatus() == "versus") return true;
		Panel::PollNow();
	}
	return false;
}

// --- Input ---------------------------------------------------------------------------------------

bool g_mouse_stick_was_on = false; // event thread

void CaptureChanged(bool open) {
	if (open) {
		// The game must not keep keys or buttons that were held when the panel opened.
		Controller::ResetInputState();
		g_mouse_stick_was_on = Graphics::HostInputMouseToJoystickEnabled();
		if (g_mouse_stick_was_on) Graphics::HostInputToggleMouseToJoystick();
	} else {
		// Key-ups went to the panel while it was open: release everything, or a key stays down in the game.
		// Not while the Online Versus presses run: the reset would cut a press short.
		if (!g_nav_running.load()) Controller::ResetInputState();
		if (g_mouse_stick_was_on && !Graphics::HostInputMouseToJoystickEnabled()) Graphics::HostInputToggleMouseToJoystick();
		g_mouse_stick_was_on = false;
	}
}

std::atomic<bool> g_started {false};

} // namespace

bool ProcessInput(SDL_Window* window, const SDL_Event& event) {
	if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN ||
	    (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && !(event.key.key >= SDLK_F1 && event.key.key <= SDLK_F12))) {
		g_player_input.fetch_add(1, std::memory_order_relaxed);
	}
	return Panel::ProcessInput(window, event);
}

void Start(uint64_t eboot_base) {
	if (g_started.exchange(true)) return;
	std::string title, version;
	if (!CrossCreaseOnline::Enabled() || !Loader::SystemContentParamSfoGetString("TITLE_ID", &title) ||
	    title != "PPSA34063" || CrossCreaseOnline::HttpRouteFor(URL) != CrossCreaseOnline::HttpRoute::Gateway) {
		return;
	}
	char auth[257] {};
	if (!CrossCreaseOnline::AuthorizationCode("crosscrease-social", auth, sizeof(auth), nullptr)) return;
	if (std::strlen(auth) >= sizeof(auth) - 1) { // possibly cut short: every signature would fail
		::printf("CrossCrease friends: off, the sign-in code is too long\n");
		return;
	}
	if (Sign(auth, "crosscrease-social-signer-check").empty()) return;
	g_auth = auth;
	if (Loader::SystemContentParamSfoGetString("APP_VER", &version) && version == "01.003.001") {
		g_eboot_base = eboot_base; // the main menu layout used by the Online Versus shortcut
	}

	Panel::Host host;
	host.game               = "nhl27";
	host.modes              = {{"casual", "Casual"}, {"competitive", "Competitive"}};
	// World of CHEL party: the server puts a friend who accepted into the inviter's hub when the
	// friend opens World of CHEL, and from there into the same Drop-In room. No game call here.
	host.team_invites       = {{"chel", "World of CHEL party",
	                            "Open World of CHEL now (leave it first if you are in it). You join your friend's party.",
	                            "Invite to", "Your friend joins your party as soon as they open World of CHEL.", true}};
	host.hint               = "Invite friends to your party";
	host.hint_status        = "chel";
	host.hint_invite        = "chel";
	host.post               = Post;
	host.where              = Where;
	host.into_online_versus = IntoOnlineVersus;
	host.capture_changed    = CaptureChanged;
	host.log                = [](const std::string& line) { ::printf("%s\n", line.c_str()); };
	// Join CrossCreaseNet and linking this account to the PC's CrossCrease ID happen in the panel
	// (CrossCreaseNet), from the ID file shared with the launcher and every CrossCrease game.
	Panel::Start(std::move(host));
}

} // namespace Libs::CrossCreaseSocial
