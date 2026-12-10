#include "libs/crosscreaseSocial.h"

#include "graphics/presentation/window/hostInput.h"
#include "imgui.h"
#include "libs/controller.h"
#include "libs/crosscreaseOnline.h"
#include "loader/systemContent.h"

#include <SDL3/SDL.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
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

using Clock = std::chrono::steady_clock;
using Json  = nlohmann::json;

constexpr const char* URL       = "https://update.layer.ea.com/crosscrease/social/v2";
constexpr const char* SIGNATURE = "crosscrease-social-v2";

constexpr auto POLL_OPEN    = std::chrono::milliseconds(1000);
constexpr auto POLL_CLOSED  = std::chrono::milliseconds(2500);
constexpr auto POLL_OFFLINE = std::chrono::milliseconds(6000);
constexpr auto POLL_REFUSED = std::chrono::seconds(60); // 401/404: sign-in problem or an older server
constexpr auto TOAST_SHORT  = std::chrono::seconds(7);
constexpr auto TOAST_LONG   = std::chrono::seconds(15);
constexpr auto SEARCH_DELAY = std::chrono::milliseconds(300);
constexpr size_t MAX_TOASTS   = 3;
constexpr size_t MAX_MESSAGES = 200;
constexpr size_t MAX_TEXT     = 240;

// --- Colours (CrossCrease website tokens) ------------------------------------------------------

constexpr ImU32 Rgba(int r, int g, int b, int a = 255) {
	return IM_COL32(r, g, b, a);
}
const ImU32 COL_PANEL   = Rgba(14, 16, 18); // opaque: the overlay blends in sRGB, so slight see-through looks strong
const ImU32 COL_SURFACE = Rgba(22, 25, 28, 255);
const ImU32 COL_HOVER   = Rgba(30, 34, 38, 255);
const ImU32 COL_LINE    = Rgba(47, 53, 59, 255);
const ImU32 COL_TEXT    = Rgba(233, 236, 239);
const ImU32 COL_MUTED   = Rgba(134, 143, 137);
const ImU32 COL_CREASE  = Rgba(140, 192, 242);
const ImU32 COL_WORKS   = Rgba(76, 201, 127);
const ImU32 COL_AMBER   = Rgba(232, 176, 74);
const ImU32 COL_RED     = Rgba(229, 72, 79);
const ImU32 COL_DARK    = Rgba(10, 12, 14);
const ImU32 COL_MINE    = Rgba(140, 192, 242, 72);

ImVec4 Vec(ImU32 colour) {
	return ImGui::ColorConvertU32ToFloat4(colour);
}

// --- Model (filled by the network thread, read by the overlay) ---------------------------------

struct LastMessage {
	int64_t     id = 0;
	bool        mine = false;
	std::string text;
};

struct Friend {
	std::string id, name, status, mode;
	int         unread = 0;
	LastMessage last;
};

struct Player {
	std::string id, name, relation;
};

struct Challenge {
	std::string id, peer, name, mode, state, peer_status, peer_mode;
	bool        incoming = false;
	int         expires  = 0;
	Clock::time_point seen;
};

struct Message {
	int64_t     id = 0;
	bool        mine = false;
	std::string name, text, nonce;
	bool        pending = false, sent = false, failed = false;
};

enum class ToastKind { Message, Room, Request, Challenge, Info, Go };

struct Toast {
	ToastKind         kind = ToastKind::Info;
	std::string       title, body, peer, challenge;
	Clock::time_point born;
	Clock::duration   life = TOAST_SHORT;
	bool              sticky = false;
	std::string       mode, name; // ToastKind::Go: the challenge's game type and the friend's name
};

enum class Reach { Starting, Ok, Offline, SignIn, Unsupported };

struct Model {
	Reach                  reach = Reach::Starting;
	std::string            self_id, self_name, self_status;
	std::vector<Friend>    friends;
	std::vector<Player>    incoming, outgoing, search;
	std::string            search_for; // the query the results belong to
	std::vector<Challenge> challenges;
	std::string            conversation; // friend id, "room", or empty
	std::vector<Message>   messages;
	int64_t                cursor = 0;
	std::string            room_id, room_label;
	std::vector<Message>   room_messages;
	int64_t                room_cursor = 0;
	int                    room_unread = 0;
	std::string            notice;
	Clock::time_point      notice_at;
	std::vector<Toast>     toasts;
};

std::mutex              g_mutex;
std::condition_variable g_wake;
Model                   g_model;
std::deque<Json>        g_actions;
bool                    g_poll_now = false;
std::atomic<bool>       g_enabled {false};
std::atomic<bool>       g_open {false};
std::atomic<uint64_t>   g_revision {1};

void Touch() {
	g_revision.fetch_add(1, std::memory_order_relaxed);
}

void Notice(Model& model, std::string text) {
	model.notice    = std::move(text);
	model.notice_at = Clock::now();
}

// Both are called by the overlay while it holds g_mutex; Draw wakes the network thread afterwards.
bool g_poke = false;

void Queue(Json action) {
	g_actions.push_back(std::move(action));
	g_poke = true;
}

void PollSoon() {
	g_poll_now = true;
	g_poke     = true;
}

std::string Nonce() {
	static std::mutex       mutex;
	static std::mt19937_64  random {std::random_device {}()};
	std::lock_guard         lock(mutex);
	char                    text[24];
	std::snprintf(text, sizeof(text), "cc%016llx", static_cast<unsigned long long>(random()));
	return text;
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

struct Reply {
	int  status = 0; // 0: the server could not be reached
	Json body;
};

Reply Post(const std::string& auth, const Json& payload) {
	const auto timestamp =
	    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	const std::string text = payload.dump();
	CrossCreaseOnline::HttpExchange exchange;
	exchange.method  = "POST";
	exchange.url     = URL;
	exchange.headers = {{"Content-Type", "application/json"}};
	exchange.body    = Json {{"onlineId", CrossCreaseOnline::OnlineId("")},
	                         {"time", timestamp},
	                         {"payload", text},
	                         {"signature", Sign(auth, std::string(SIGNATURE) + "\n" + std::to_string(timestamp) + "\n" + text)}}
	                    .dump();
	exchange.connect_timeout_ms = 3000;
	exchange.recv_timeout_ms    = 5000;
	CrossCreaseOnline::HttpPerform(&exchange);
	Reply reply;
	if (exchange.error != CrossCreaseOnline::HttpExchange::Error::None) return reply;
	reply.status = exchange.status;
	try {
		reply.body = Json::parse(exchange.response_body);
	} catch (...) {
		reply.body = Json::object();
	}
	if (!reply.body.is_object()) reply.body = Json::object();
	return reply;
}

std::string Str(const Json& object, const char* key) {
	const auto found = object.find(key);
	return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

int64_t Int(const Json& object, const char* key) {
	const auto found = object.find(key);
	return found != object.end() && found->is_number_integer() ? found->get<int64_t>() : 0;
}

bool Bool(const Json& object, const char* key) {
	const auto found = object.find(key);
	return found != object.end() && found->is_boolean() && found->get<bool>();
}

std::vector<Player> Players(const Json& list) {
	std::vector<Player> result;
	if (!list.is_array()) return result;
	for (const auto& item: list) {
		if (item.is_object()) result.push_back({Str(item, "id"), Str(item, "name"), Str(item, "relation")});
	}
	return result;
}

std::string ModeLabel(const std::string& mode) {
	return mode == "competitive" ? "Competitive" : "Casual";
}

void AddToast(Model& model, Toast toast) {
	toast.born = Clock::now();
	// One notice per friend and kind: a newer message replaces the older one.
	std::erase_if(model.toasts, [&](const Toast& old) {
		return old.kind == toast.kind && old.peer == toast.peer && old.challenge == toast.challenge;
	});
	model.toasts.push_back(std::move(toast));
	while (model.toasts.size() > MAX_TOASTS) {
		auto oldest = std::find_if(model.toasts.begin(), model.toasts.end(), [](const Toast& t) { return !t.sticky; });
		model.toasts.erase(oldest == model.toasts.end() ? model.toasts.begin() : oldest);
	}
}

// What the network thread remembers between two state replies, to tell what is new.
// --- Into Online Versus --------------------------------------------------------------------------
// NHL 27 cannot open a mode from outside the game, so after a challenge is accepted Faceoff presses the
// buttons a player would press: main menu -> Online tab -> Online Versus -> Play Online Versus, which
// opens team selection. The main menu's tabs (For You, Online, Offline, More) wrap around, so the route
// depends on the selected tab. The game keeps the tab index (0-3) in UI objects with the vtable below;
// which object and field changes every start, so Faceoff presses R1 four times (once around, back to the
// same tab) and keeps the field that counted along. No such field: the player is not in the main menu,
// and nothing else is pressed. Only for NHL 27 v01.003.001 and only while the player is idle online
// (not searching, in a lobby, in a match or in World of CHEL).
constexpr uint64_t UI_VTABLE         = 0x0ea815c0; // vaddr, NHL 27 PPSA34063 v01.003.001
constexpr uint64_t HEAP_FROM         = 0x1000000000, HEAP_TO = 0x1300000000;
constexpr int      UI_FIELDS         = 64; // 32-bit words read per object
constexpr uint32_t TAB_COUNT         = 4, TAB_ONLINE = 1;
constexpr int      ONLINE_VERSUS_ROW = 3; // Connected Franchise, Hockey Ultimate Team, World of CHEL, Online Versus
constexpr auto     TAB_SETTLE        = std::chrono::milliseconds(1300);

uint64_t          g_eboot_base = 0; // 0: navigation not supported for this game version
std::atomic<bool> g_nav_busy {false};

// Faceoff fix for v0.6 ALPHA: the presses start only after a click of this player: Accept on a friend's challenge
// (remembered here, id -> when) or Go on a friend's accept. A server reply or a friend's click alone never starts them.
std::map<std::string, Clock::time_point> g_local_accepts; // g_mutex
std::optional<Challenge>                 g_go_pending;    // g_mutex: a Go click, started after the notices are drawn
// The player's own key and pad presses (ProcessInput). A navigation stops at the first one after it started.
std::atomic<uint64_t> g_player_input {0};
std::atomic<uint64_t> g_nav_mark {0};
// Server text has no length limit (chat, names): at most this many bytes are kept.
constexpr size_t MAX_SERVER_TEXT = 1000;

std::string Capped(std::string text) {
	if (text.size() <= MAX_SERVER_TEXT) return text;
	size_t end = MAX_SERVER_TEXT;
	while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u) end--; // a whole UTF-8 character
	text.resize(end);
	return text;
}

// Called with g_mutex held: Accept on an incoming challenge.
void AcceptChallenge(const std::string& id) {
	g_local_accepts[id] = Clock::now();
	Queue({{"op", "challenge_respond"}, {"id", id}, {"accept", true}});
}

bool NavCancelled() {
	return g_player_input.load(std::memory_order_relaxed) != g_nav_mark.load(std::memory_order_relaxed);
}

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

// False when the player pressed a key or a pad button since the navigation started: then nothing more is pressed.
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

void ShowInfo(const std::string& title, const std::string& body) {
	std::lock_guard lock(g_mutex);
	AddToast(g_model, {ToastKind::Info, title, body, {}, {}, {}, TOAST_LONG, false});
	Touch();
}

bool WalkToOnlineVersus() {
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
	if (NavCancelled()) return false;
	if (!Press(Controller::PAD_BUTTON_CROSS, std::chrono::milliseconds(3500))) return false; // Online Versus
	if (!Press(Controller::PAD_BUTTON_CROSS, std::chrono::milliseconds(500))) return false;  // Play Online Versus
	// The server reports the Online Versus lobby within a few seconds.
	for (int i = 0; i < 24; i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		std::lock_guard lock(g_mutex);
		if (g_model.self_status == "versus") return true;
		g_poll_now = true;
		g_wake.notify_one();
	}
	return false;
}

void IntoOnlineVersus(std::string mode) {
	if (WalkToOnlineVersus()) {
		ShowInfo("Pick your team", "Then choose " + mode + " and search. You will only meet your friend.");
	} else if (NavCancelled()) {
		ShowInfo("Stopped", "You used the controls. Open Online Versus, pick a team, choose " + mode + " and search.");
	} else {
		ShowInfo("Go to Online Versus", "Open Online Versus, pick a team, choose " + mode + " and search.");
	}
	g_nav_busy.store(false);
}

// Called with g_mutex held when a challenge has just been accepted.
bool StartIntoOnlineVersus(Model& model, const Challenge& c) {
	if (g_eboot_base == 0 || model.self_status != "online" || g_nav_busy.exchange(true)) return false;
	g_nav_mark.store(g_player_input.load(std::memory_order_relaxed), std::memory_order_relaxed);
	g_open.store(false, std::memory_order_release); // show the game
	AddToast(model, {ToastKind::Info, c.incoming ? "Challenge accepted" : c.name + " accepted",
	                 "Taking you to Online Versus. Please wait a few seconds.", c.peer, {}, {}, TOAST_SHORT, false});
	std::thread(IntoOnlineVersus, ModeLabel(c.mode)).detach();
	return true;
}

struct Seen {
	bool                               first = true;
	std::set<std::string>              requests;
	std::map<std::string, std::string> challenges; // id -> state
	std::map<std::string, int64_t>     last;       // friend id -> newest message id
	std::string                        room;
	int64_t                            room_cursor = 0;
};

void ApplyState(Model& model, Seen& seen, const Json& body, const std::string& asked_peer, bool open) {
	model.reach     = Reach::Ok;
	model.self_id   = Str(body.value("self", Json::object()), "id");
	model.self_name = Str(body.value("self", Json::object()), "name");
	model.self_status = Str(body.value("self", Json::object()), "status");

	std::vector<Friend> friends;
	for (const auto& item: body.value("friends", Json::array())) {
		if (!item.is_object()) continue;
		Friend f;
		f.id     = Str(item, "id");
		f.name   = Str(item, "name");
		f.status = Str(item, "status");
		f.mode   = Str(item, "mode");
		f.unread = static_cast<int>(Int(item, "unread"));
		if (item.contains("last") && item["last"].is_object()) {
			f.last = {Int(item["last"], "id"), Bool(item["last"], "mine"), Str(item["last"], "text")};
		}
		const bool watching = open && model.conversation == f.id;
		if (!seen.first && !f.last.mine && f.last.id > seen.last[f.id] && !watching) {
			AddToast(model, {ToastKind::Message, f.name, f.last.text, f.id, {}, {}, TOAST_SHORT, false});
		}
		seen.last[f.id] = f.last.id;
		friends.push_back(std::move(f));
	}
	model.friends = std::move(friends);

	model.incoming = Players(body.value("incoming", Json::array()));
	model.outgoing = Players(body.value("outgoing", Json::array()));
	std::set<std::string> requests;
	for (const auto& p: model.incoming) {
		if (!seen.first && !seen.requests.contains(p.id)) {
			AddToast(model, {ToastKind::Request, "Friend request", p.name + " wants to be your friend", p.id, {}, {},
			                 TOAST_LONG, false});
		}
		requests.insert(p.id);
	}
	seen.requests = std::move(requests);

	std::vector<Challenge> challenges;
	std::map<std::string, std::string> states;
	for (const auto& item: body.value("challenges", Json::array())) {
		if (!item.is_object()) continue;
		Challenge c;
		c.id          = Str(item, "id");
		c.peer        = Str(item, "peer");
		c.name        = Str(item, "name");
		c.mode        = Str(item, "mode");
		c.state       = Str(item, "state");
		c.peer_status = Str(item, "peerStatus");
		c.peer_mode   = Str(item, "peerMode");
		c.incoming    = Bool(item, "incoming");
		c.expires     = static_cast<int>(Int(item, "expires"));
		c.seen        = Clock::now();
		const auto previous = seen.challenges.find(c.id);
		const std::string before = previous == seen.challenges.end() ? std::string() : previous->second;
		if (c.state != before) {
			const std::string mode = ModeLabel(c.mode);
			if (c.incoming && c.state == "pending") {
				AddToast(model, {ToastKind::Challenge, c.name + " challenges you", "Online Versus \xC2\xB7 " + mode, c.peer, c.id,
				                 {}, TOAST_SHORT, true});
			} else if (!seen.first && c.state == "accepted" && before == "pending") {
				const auto local = g_local_accepts.find(c.id);
				const bool mine  = c.incoming && local != g_local_accepts.end() &&
				                  Clock::now() - local->second < std::chrono::minutes(2);
				if (local != g_local_accepts.end()) g_local_accepts.erase(local);
				if (!c.incoming && g_eboot_base != 0 && model.self_status == "online") {
					Toast go {ToastKind::Go, c.name + " accepted", "Go to Online Versus now? Faceoff presses the buttons for you.",
					          c.peer, c.id, {}, TOAST_LONG, true};
					go.mode = c.mode;
					go.name = c.name;
					AddToast(model, std::move(go));
				} else if (!mine || !StartIntoOnlineVersus(model, c)) {
					AddToast(model, {ToastKind::Info, c.incoming ? "Challenge accepted" : c.name + " accepted",
					                 "Open Online Versus, pick a team, choose " + mode + " and search.", c.peer, {}, {},
					                 TOAST_LONG, false});
				}
			} else if (!seen.first && !c.incoming && c.state == "declined") {
				AddToast(model, {ToastKind::Info, c.name + " declined", "Your challenge was declined.", c.peer, {}, {},
				                 TOAST_SHORT, false});
			} else if (!seen.first && c.state == "matched") {
				AddToast(model, {ToastKind::Info, "Match found", "You play " + c.name + ". Have fun!", c.peer, {}, {},
				                 TOAST_SHORT, false});
			}
		}
		states[c.id] = c.state;
		challenges.push_back(std::move(c));
	}
	seen.challenges = std::move(states);
	model.challenges = std::move(challenges);
	// A challenge notice stays only while the challenge waits for an answer; a Go notice only while it is accepted.
	std::erase_if(model.toasts, [&](const Toast& t) {
		if (t.kind != ToastKind::Challenge && t.kind != ToastKind::Go) return false;
		const auto c = std::find_if(model.challenges.begin(), model.challenges.end(),
		                            [&](const Challenge& x) { return x.id == t.challenge; });
		return c == model.challenges.end() || c->state != (t.kind == ToastKind::Go ? "accepted" : "pending");
	});

	// The open conversation (only if it is still the one this reply was asked for).
	if (!asked_peer.empty() && asked_peer == model.conversation && Str(body, "peer") == asked_peer) {
		std::erase_if(model.messages, [](const Message& m) { return m.pending && m.sent; });
		for (const auto& item: body.value("messages", Json::array())) {
			if (!item.is_object()) continue;
			const int64_t id = Int(item, "id");
			if (id <= model.cursor) continue;
			model.messages.push_back({id, Bool(item, "mine"), {}, Capped(Str(item, "text")), {}, false, false, false});
		}
		model.cursor = std::max(model.cursor, Int(body, "cursor"));
		if (model.messages.size() > MAX_MESSAGES) {
			model.messages.erase(model.messages.begin(), model.messages.end() - MAX_MESSAGES);
		}
	}

	// Match or CHEL party chat.
	const auto& room = body.contains("room") ? body["room"] : Json();
	if (!room.is_object() || !room.contains("channel") || !room["channel"].is_object()) {
		if (!model.room_id.empty()) {
			model.room_id.clear();
			model.room_messages.clear();
			model.room_cursor = 0;
			model.room_unread = 0;
			if (model.conversation == "room") model.conversation.clear();
		}
	} else {
		const std::string id = Str(room["channel"], "id");
		if (id != model.room_id) {
			model.room_id = id;
			model.room_messages.clear();
			model.room_cursor = 0;
			model.room_unread = 0;
		}
		model.room_label = Str(room["channel"], "label");
		std::erase_if(model.room_messages, [](const Message& m) { return m.pending && m.sent; });
		const bool watching = open && model.conversation == "room";
		const bool quiet    = seen.room != id; // the first messages of a room are history, not news
		for (const auto& item: room.value("messages", Json::array())) {
			if (!item.is_object()) continue;
			const int64_t id_value = Int(item, "id");
			if (id_value <= model.room_cursor) continue;
			Message m {id_value, Str(item, "from") == model.self_id, Capped(Str(item, "name")), Capped(Str(item, "text")), {}, false, false,
			           false};
			if (!m.mine && !quiet && !watching) {
				model.room_unread++;
				AddToast(model, {ToastKind::Room, model.room_label + " \xC2\xB7 " + m.name, m.text, "room", {}, {}, TOAST_SHORT,
				                 false});
			}
			model.room_messages.push_back(std::move(m));
		}
		model.room_cursor = std::max(model.room_cursor, Int(room, "cursor"));
		if (model.room_messages.size() > MAX_MESSAGES) {
			model.room_messages.erase(model.room_messages.begin(), model.room_messages.end() - MAX_MESSAGES);
		}
		seen.room = id;
	}
	seen.first = false;
}

void Worker(std::string auth) {
	Seen seen;
	auto wait = std::chrono::milliseconds(0);
	for (;;) {
		Json        action;
		std::string asked_peer;
		int64_t     cursor = 0, room_cursor = 0;
		{
			std::unique_lock lock(g_mutex);
			g_wake.wait_for(lock, wait, [] { return !g_actions.empty() || g_poll_now; });
			g_poll_now = false;
			if (!g_actions.empty()) {
				action = std::move(g_actions.front());
				g_actions.pop_front();
			}
		}
		if (!action.is_null()) {
			const Reply reply = Post(auth, action);
			const std::string op = action.value("op", "");
			std::lock_guard lock(g_mutex);
			if (op == "search") {
				if (reply.status == 200) {
					g_model.search     = Players(reply.body.value("players", Json::array()));
					g_model.search_for = action.value("query", "");
				}
			} else if (op == "send" || op == "room_send") {
				auto& list = op == "send" ? g_model.messages : g_model.room_messages;
				for (auto& m: list) {
					if (m.nonce == action.value("nonce", "")) {
						m.sent   = reply.status == 200;
						m.failed = reply.status != 200;
					}
				}
			}
			if (reply.status != 200 && op != "search") {
				Notice(g_model, reply.status == 0 ? "The server cannot be reached." : Str(reply.body, "error"));
			} else if (op == "request" && reply.status == 200) {
				Notice(g_model, Bool(reply.body, "friends") ? "You are now friends." : "Friend request sent.");
			}
			Touch();
		}
		{
			std::lock_guard lock(g_mutex);
			asked_peer  = g_model.conversation == "room" ? std::string() : g_model.conversation;
			cursor      = g_model.cursor;
			room_cursor = g_model.room_cursor;
			if (!g_actions.empty()) {
				wait = std::chrono::milliseconds(0);
				continue; // answer actions first, then refresh once
			}
		}
		Json request = {{"op", "state"}, {"after", asked_peer.empty() ? 0 : cursor}, {"room", room_cursor}};
		if (!asked_peer.empty()) request["peer"] = asked_peer;
		const Reply reply = Post(auth, request);
		{
			std::lock_guard lock(g_mutex);
			const bool open = g_open.load(std::memory_order_acquire);
			if (reply.status == 200) {
				ApplyState(g_model, seen, reply.body, asked_peer, open);
				wait = std::chrono::duration_cast<std::chrono::milliseconds>(open ? POLL_OPEN : POLL_CLOSED);
			} else if (reply.status == 0) {
				g_model.reach = Reach::Offline;
				wait = std::chrono::duration_cast<std::chrono::milliseconds>(POLL_OFFLINE);
			} else {
				g_model.reach = reply.status == 401 ? Reach::SignIn : Reach::Unsupported;
				wait = std::chrono::duration_cast<std::chrono::milliseconds>(POLL_REFUSED);
			}
			// Stale challenge counters keep counting down between replies.
		}
		Touch();
	}
}

// --- Input (event thread -> overlay) -----------------------------------------------------------

enum class InputKind { MousePos, MouseButton, Wheel, Key, Text, Focus };

struct Input {
	InputKind   kind = InputKind::MousePos;
	float       x = 0, y = 0;
	int         value = 0;
	bool        down = false;
	std::string text;
};

std::mutex          g_input_mutex;
std::vector<Input>  g_input;
std::vector<ImVec4> g_hit_rects; // clickable notices while the panel is closed (x0, y0, x1, y1)
bool                g_mouse_down_in_notice = false;
bool                g_capture_applied = false; // event thread only
bool                g_text_started    = false;
bool                g_mouse_stick_was_on = false;

void Push(Input input) {
	std::lock_guard lock(g_input_mutex);
	if (g_input.size() < 512) g_input.push_back(std::move(input));
	Touch();
}

bool OverNotice(float x, float y) {
	std::lock_guard lock(g_input_mutex);
	return std::any_of(g_hit_rects.begin(), g_hit_rects.end(),
	                   [&](const ImVec4& r) { return x >= r.x && x <= r.z && y >= r.y && y <= r.w; });
}

ImGuiKey KeyFor(SDL_Keycode key) {
	switch (key) {
		case SDLK_RETURN:
		case SDLK_RETURN2: return ImGuiKey_Enter;
		case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
		case SDLK_ESCAPE: return ImGuiKey_Escape;
		case SDLK_BACKSPACE: return ImGuiKey_Backspace;
		case SDLK_DELETE: return ImGuiKey_Delete;
		case SDLK_TAB: return ImGuiKey_Tab;
		case SDLK_LEFT: return ImGuiKey_LeftArrow;
		case SDLK_RIGHT: return ImGuiKey_RightArrow;
		case SDLK_UP: return ImGuiKey_UpArrow;
		case SDLK_DOWN: return ImGuiKey_DownArrow;
		case SDLK_HOME: return ImGuiKey_Home;
		case SDLK_END: return ImGuiKey_End;
		case SDLK_PAGEUP: return ImGuiKey_PageUp;
		case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
		case SDLK_SPACE: return ImGuiKey_Space;
		case SDLK_A: return ImGuiKey_A;
		case SDLK_C: return ImGuiKey_C;
		case SDLK_V: return ImGuiKey_V;
		case SDLK_X: return ImGuiKey_X;
		case SDLK_Y: return ImGuiKey_Y;
		case SDLK_Z: return ImGuiKey_Z;
		case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
		case SDLK_RCTRL: return ImGuiKey_RightCtrl;
		case SDLK_LSHIFT: return ImGuiKey_LeftShift;
		case SDLK_RSHIFT: return ImGuiKey_RightShift;
		case SDLK_LALT: return ImGuiKey_LeftAlt;
		case SDLK_RALT: return ImGuiKey_RightAlt;
		default: return ImGuiKey_None;
	}
}

void ApplyCapture(SDL_Window* window) {
	const bool open = g_open.load(std::memory_order_acquire);
	if (open == g_capture_applied || window == nullptr) return;
	g_capture_applied = open;
	if (open) {
		// The game must not keep keys or buttons that were held when the panel opened.
		Controller::ResetInputState();
		g_mouse_stick_was_on = Graphics::HostInputMouseToJoystickEnabled();
		if (g_mouse_stick_was_on) Graphics::HostInputToggleMouseToJoystick();
		SDL_ShowCursor();
		if (!SDL_TextInputActive(window)) {
			g_text_started = SDL_StartTextInput(window);
		}
		Push({InputKind::Focus, 0, 0, 0, true, {}});
	} else {
		// Key-ups were swallowed while the panel was open: release everything, or a key stays down in the game.
		// Not while the Online Versus presses run: the reset would cut a press short.
		if (!g_nav_busy.load()) Controller::ResetInputState();
		if (g_text_started && SDL_TextInputActive(window)) SDL_StopTextInput(window);
		g_text_started = false;
		if (g_mouse_stick_was_on && !Graphics::HostInputMouseToJoystickEnabled()) {
			Graphics::HostInputToggleMouseToJoystick();
		}
		g_mouse_stick_was_on = false;
		Push({InputKind::Focus, 0, 0, 0, false, {}});
	}
	Touch();
}

// --- Overlay (render thread) -------------------------------------------------------------------

enum class View { List, Chat, Add };

struct Ui {
	View              view = View::List;
	char              input[MAX_TEXT * 4 + 1] {};
	char              query[48] {};
	std::string       query_sent;
	Clock::time_point query_changed;
	bool              focus_input = false;
	bool              scroll_end  = false;
	size_t            shown_messages = 0;
	bool              opened_frame = false;
	bool              was_open     = false;
	std::string       menu_peer;
	std::string       chat_peer; // reopened with the panel
	float             scale = 1.0f;
	ImVec2            mode_anchor;
};

Ui g_ui;
ImFont* g_font        = nullptr; // nullptr: the overlay's default font
ImFont* g_font_strong = nullptr;

float S(float value) {
	return value * g_ui.scale;
}

void Text(ImDrawList* draw, float size, ImVec2 position, ImU32 colour, const std::string& text, float wrap = 0.0f) {
	draw->AddText(nullptr, size, position, colour, text.c_str(), text.c_str() + text.size(), wrap);
}

ImVec2 Measure(float size, const std::string& text, float wrap = -1.0f) {
	return ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, wrap, text.c_str(), text.c_str() + text.size());
}

std::string Fit(float size, const std::string& text, float width) {
	if (Measure(size, text).x <= width) return text;
	std::string result = text;
	while (!result.empty() && Measure(size, result + "...").x > width) {
		result.pop_back();
		while (!result.empty() && (static_cast<unsigned char>(result.back()) & 0xC0) == 0x80) result.pop_back();
	}
	return result + "...";
}

ImU32 StatusColour(const std::string& status) {
	if (status == "match") return COL_AMBER;
	if (status == "searching" || status == "versus") return COL_CREASE;
	if (status == "offline" || status.empty()) return COL_LINE;
	return COL_WORKS;
}

std::string StatusText(const Friend& f) {
	if (f.status == "match") return "In a match";
	if (f.status == "searching") return "Searching Online Versus" + (f.mode.empty() ? std::string() : " \xC2\xB7 " + ModeLabel(f.mode));
	if (f.status == "versus") return "In Online Versus";
	if (f.status == "chel") return "In World of CHEL";
	if (f.status == "offline" || f.status.empty()) return "Offline";
	return "Online";
}

bool Online(const Friend& f) {
	return !f.status.empty() && f.status != "offline";
}

// A flat button in the panel's style. accent: filled crease blue; quiet: text only.
bool Button(const char* label, bool accent = false, bool quiet = false, float width = 0.0f) {
	ImGui::PushStyleColor(ImGuiCol_Button, accent ? Vec(COL_CREASE) : quiet ? ImVec4(0, 0, 0, 0) : Vec(COL_SURFACE));
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, accent ? Vec(Rgba(170, 210, 248)) : Vec(COL_HOVER));
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, accent ? Vec(Rgba(120, 175, 230)) : Vec(COL_LINE));
	ImGui::PushStyleColor(ImGuiCol_Text, accent ? Vec(COL_DARK) : quiet ? Vec(COL_MUTED) : Vec(COL_TEXT));
	const bool pressed = ImGui::Button(label, {width, 0.0f});
	ImGui::PopStyleColor(4);
	return pressed;
}

enum class Icon { Close, Back, Plus };

// A small square text-free button with a drawn icon (crisp at every scale, no font glyph needed).
bool IconButton(const char* id, Icon icon) {
	const float  size    = S(24);
	const ImVec2 min     = ImGui::GetCursorScreenPos();
	const bool   pressed = ImGui::InvisibleButton(id, {size, size});
	const bool   hovered = ImGui::IsItemHovered();
	ImDrawList*  draw    = ImGui::GetWindowDrawList();
	if (hovered || ImGui::IsItemFocused()) {
		draw->AddRectFilled(min, {min.x + size, min.y + size}, ImGui::IsItemActive() ? COL_LINE : COL_HOVER, S(5));
	}
	const ImU32  colour = hovered ? COL_TEXT : COL_MUTED;
	const ImVec2 c      = {min.x + size * 0.5f, min.y + size * 0.5f};
	const float  r      = S(4.5f);
	const float  w      = std::max(1.0f, S(1.5f));
	switch (icon) {
	case Icon::Close:
		draw->AddLine({c.x - r, c.y - r}, {c.x + r, c.y + r}, colour, w);
		draw->AddLine({c.x - r, c.y + r}, {c.x + r, c.y - r}, colour, w);
		break;
	case Icon::Back:
		draw->AddPolyline(std::array<ImVec2, 3>{ImVec2{c.x + r * 0.5f, c.y - r}, ImVec2{c.x - r * 0.5f, c.y},
		                                        ImVec2{c.x + r * 0.5f, c.y + r}}.data(),
		                  3, colour, ImDrawFlags_None, w);
		break;
	case Icon::Plus:
		draw->AddLine({c.x - r, c.y}, {c.x + r, c.y}, colour, w);
		draw->AddLine({c.x, c.y - r}, {c.x, c.y + r}, colour, w);
		break;
	}
	return pressed;
}

void OpenChat(Model& model, const std::string& peer) {
	if (model.conversation != peer) {
		model.conversation = peer;
		model.messages.clear();
		model.cursor = 0;
	}
	if (peer == "room") model.room_unread = 0;
	g_ui.chat_peer      = peer;
	g_ui.view           = View::Chat;
	g_ui.focus_input    = true;
	g_ui.scroll_end     = true;
	g_ui.shown_messages = 0;
	g_ui.input[0]       = '\0';
	PollSoon();
}

void Back(Model& model) {
	if (g_ui.view == View::List) {
		g_open.store(false, std::memory_order_release);
		return;
	}
	g_ui.view = View::List;
	model.conversation.clear();
	model.messages.clear();
	model.cursor = 0;
}

void SendChallenge(const std::string& peer, const char* mode) {
	Queue({{"op", "challenge"}, {"peer", peer}, {"mode", mode}});
}

// Opens the Casual / Competitive choice right-aligned under the VS button just drawn, so it stays
// inside the panel at the screen edge.
void OpenModeMenu() {
	g_ui.mode_anchor = {ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y + S(2)};
	ImGui::OpenPopup("mode");
}

void ModeMenu(const Friend& f) {
	ImGui::SetNextWindowPos(g_ui.mode_anchor, ImGuiCond_Appearing, {1.0f, 0.0f});
	if (ImGui::BeginPopup("mode")) {
		ImGui::TextColored(Vec(COL_MUTED), "Challenge %s", f.name.c_str());
		if (ImGui::MenuItem("Casual")) SendChallenge(f.id, "casual");
		if (ImGui::MenuItem("Competitive")) SendChallenge(f.id, "competitive");
		ImGui::EndPopup();
	}
}

std::string Clock2(int seconds) {
	char text[16];
	std::snprintf(text, sizeof(text), "%d:%02d", std::max(0, seconds) / 60, std::max(0, seconds) % 60);
	return text;
}

int Remaining(const Challenge& c) {
	return c.expires - static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - c.seen).count());
}

// The active challenge, as a card at the top of the panel. Returns true when one was drawn.
void DrawChallengeCard(Model& model, float width) {
	const auto active = std::find_if(model.challenges.begin(), model.challenges.end(), [](const Challenge& c) {
		return c.state == "pending" || c.state == "accepted";
	});
	if (active == model.challenges.end()) return;
	const Challenge& c = *active;
	const std::string mode = ModeLabel(c.mode);
	std::string title, line;
	if (c.state == "pending") {
		title = c.incoming ? c.name + " challenges you" : "Challenge sent to " + c.name;
		line  = "Online Versus \xC2\xB7 " + mode + " \xC2\xB7 " + Clock2(Remaining(c));
	} else {
		title = "You vs " + c.name + " \xC2\xB7 " + mode;
		if (c.peer_status == "searching" && c.peer_mode == c.mode) {
			line = c.name + " is searching. Search " + mode + " now.";
		} else if (c.peer_status == "searching") {
			line = c.name + " searches " + ModeLabel(c.peer_mode) + ". Pick the same mode.";
		} else {
			line = "Open Online Versus, pick a team, choose " + mode + " and search. You will only meet " + c.name + ".";
		}
	}
	auto*        draw  = ImGui::GetWindowDrawList();
	const ImVec2 start = ImGui::GetCursorScreenPos();
	const float  pad   = S(9);
	const float  wrap  = width - pad * 2;
	const float  title_size = S(14), line_size = S(12.5f);
	const ImVec2 line_box   = Measure(line_size, line, wrap);
	const float  buttons    = ImGui::GetFrameHeight() + S(8);
	const float  height     = pad + title_size + S(4) + line_box.y + S(8) + buttons;
	draw->AddRectFilled(start, {start.x + width, start.y + height}, Rgba(140, 192, 242, 28), S(9));
	draw->AddRect(start, {start.x + width, start.y + height}, Rgba(140, 192, 242, 90), S(9), 0, S(1));
	Text(draw, title_size, {start.x + pad, start.y + pad}, COL_TEXT, Fit(title_size, title, wrap));
	Text(draw, line_size, {start.x + pad, start.y + pad + title_size + S(4)}, COL_MUTED, line, wrap);
	ImGui::SetCursorScreenPos({start.x + pad, start.y + height - buttons + S(2)});
	ImGui::PushID(c.id.c_str());
	if (c.incoming && c.state == "pending") {
		if (Button("Accept", true)) AcceptChallenge(c.id);
		ImGui::SameLine();
		if (Button("Decline")) Queue({{"op", "challenge_respond"}, {"id", c.id}, {"accept", false}});
	} else {
		if (Button(c.state == "pending" ? "Cancel challenge" : "Cancel")) Queue({{"op", "challenge_cancel"}, {"id", c.id}});
	}
	ImGui::PopID();
	ImGui::SetCursorScreenPos({start.x, start.y + height + S(8)});
	ImGui::Dummy({0, 0});
}

void FriendMenu(Model& model, const Friend& f) {
	if (!ImGui::BeginPopup("friend-menu")) return;
	ImGui::TextColored(Vec(COL_MUTED), "%s", f.name.c_str());
	ImGui::Separator();
	if (ImGui::MenuItem("Message")) OpenChat(model, f.id);
	const bool can_play = Online(f) && f.status != "match";
	if (ImGui::MenuItem("Challenge \xC2\xB7 Casual", nullptr, false, can_play)) SendChallenge(f.id, "casual");
	if (ImGui::MenuItem("Challenge \xC2\xB7 Competitive", nullptr, false, can_play)) SendChallenge(f.id, "competitive");
	ImGui::Separator();
	if (ImGui::MenuItem("Remove friend")) Queue({{"op", "remove"}, {"peer", f.id}});
	if (ImGui::MenuItem("Block")) Queue({{"op", "block"}, {"peer", f.id}});
	ImGui::EndPopup();
}

// One friend row: status dot, name, what they are doing, unread count; hover shows Chat and VS.
void FriendRow(Model& model, const Friend& f, float width) {
	ImGui::PushID(f.id.c_str());
	auto*        draw   = ImGui::GetWindowDrawList();
	const ImVec2 start  = ImGui::GetCursorScreenPos();
	const float  height = S(40);
	ImGui::SetNextItemAllowOverlap(); // the Chat and VS buttons sit on top of the row
	const bool   clicked = ImGui::InvisibleButton("row", {width, height});
	const bool   hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
	                             ImGui::IsItemFocused();
	if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
		g_ui.menu_peer = f.id;
		ImGui::OpenPopup("friend-menu");
	}
	if (hovered) draw->AddRectFilled(start, {start.x + width, start.y + height}, COL_HOVER, S(8));
	const ImVec2 dot {start.x + S(14), start.y + height / 2};
	if (Online(f)) {
		draw->AddCircleFilled(dot, S(4.5f), StatusColour(f.status));
	} else {
		draw->AddCircle(dot, S(4), COL_MUTED, 0, S(1.3f));
	}
	const float text_x = start.x + S(28);
	float       right  = start.x + width - S(8);
	// Hover actions.
	bool action_used = false;
	if (hovered) {
		const float button_h = S(22), vs_w = S(30), chat_w = S(38);
		const bool  can_play = Online(f) && f.status != "match";
		if (can_play) {
			ImGui::SetCursorScreenPos({right - vs_w, start.y + (height - button_h) / 2});
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(4), S(2)});
			if (Button("VS", false, false, vs_w)) {
				OpenModeMenu();
				action_used = true;
			}
			if (ImGui::IsItemHovered()) ImGui::SetTooltip("Challenge to Online Versus");
			ImGui::PopStyleVar();
			right -= vs_w + S(4);
		}
		ImGui::SetCursorScreenPos({right - chat_w, start.y + (height - button_h) / 2});
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(4), S(2)});
		if (Button("Chat", false, false, chat_w)) {
			OpenChat(model, f.id);
			action_used = true;
		}
		ImGui::PopStyleVar();
		right -= chat_w + S(6);
	} else if (f.unread > 0) {
		const std::string count = f.unread > 9 ? "9+" : std::to_string(f.unread);
		const float       size  = S(11.5f);
		const float       w     = std::max(S(18), Measure(size, count).x + S(10));
		const ImVec2      a {right - w, start.y + height / 2 - S(9)};
		draw->AddRectFilled(a, {right, a.y + S(18)}, COL_CREASE, S(9));
		Text(draw, size, {a.x + (w - Measure(size, count).x) / 2, a.y + S(2.5f)}, COL_DARK, count);
		right -= w + S(6);
	}
	const float name_w = right - text_x;
	Text(draw, S(14.5f), {text_x, start.y + S(5)}, Online(f) ? COL_TEXT : COL_MUTED, Fit(S(14.5f), f.name, name_w));
	const std::string sub = f.unread > 0 && !f.last.mine && !f.last.text.empty() ? f.last.text : StatusText(f);
	Text(draw, S(12), {text_x, start.y + S(22)}, f.unread > 0 ? COL_TEXT : COL_MUTED, Fit(S(12), sub, name_w));
	ModeMenu(f);
	FriendMenu(model, f);
	if (clicked && !action_used) OpenChat(model, f.id);
	ImGui::SetCursorScreenPos({start.x, start.y + height});
	ImGui::Dummy({0, 0});
	ImGui::PopID();
}

void SectionLabel(const char* text) {
	ImGui::Dummy({0, S(2)});
	ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
	ImGui::PushFont(nullptr, S(12));
	ImGui::TextUnformatted(text);
	ImGui::PopFont();
	ImGui::PopStyleColor();
}

void DrawList(Model& model, float width) {
	DrawChallengeCard(model, width);
	if (!model.room_id.empty()) {
		ImGui::PushID("room");
		auto*        draw   = ImGui::GetWindowDrawList();
		const ImVec2 start  = ImGui::GetCursorScreenPos();
		const float  height = S(34);
		if (ImGui::InvisibleButton("row", {width, height})) OpenChat(model, "room");
		const bool hovered = ImGui::IsItemHovered() || ImGui::IsItemFocused();
		draw->AddRectFilled(start, {start.x + width, start.y + height}, hovered ? COL_HOVER : COL_SURFACE, S(8));
		Text(draw, S(14), {start.x + S(12), start.y + S(8)}, COL_TEXT, model.room_label + " chat");
		if (model.room_unread > 0) {
			const std::string count = std::to_string(std::min(model.room_unread, 99));
			const float       w     = Measure(S(11.5f), count).x + S(10);
			const ImVec2      a {start.x + width - S(8) - w, start.y + height / 2 - S(9)};
			draw->AddRectFilled(a, {a.x + w, a.y + S(18)}, COL_CREASE, S(9));
			Text(draw, S(11.5f), {a.x + S(5), a.y + S(2.5f)}, COL_DARK, count);
		}
		ImGui::PopID();
		ImGui::Dummy({0, S(4)});
	}
	if (!model.incoming.empty()) {
		SectionLabel("Friend requests");
		for (const auto& p: model.incoming) {
			ImGui::PushID(p.id.c_str());
			ImGui::AlignTextToFramePadding();
			const float buttons = S(92);
			ImGui::TextUnformatted(Fit(ImGui::GetFontSize(), p.name, width - buttons - S(8)).c_str());
			ImGui::SameLine(width - buttons);
			if (Button("Accept", true)) Queue({{"op", "respond"}, {"peer", p.id}, {"accept", true}});
			ImGui::SameLine();
			if (IconButton("decline", Icon::Close)) Queue({{"op", "respond"}, {"peer", p.id}, {"accept", false}});
			if (ImGui::IsItemHovered()) ImGui::SetTooltip("Decline");
			ImGui::PopID();
		}
	}
	std::vector<const Friend*> online, offline;
	for (const auto& f: model.friends) (Online(f) ? online : offline).push_back(&f);
	if (model.friends.empty()) {
		ImGui::Dummy({0, S(10)});
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
		ImGui::TextUnformatted("No friends yet. Use + to find players by their online ID.");
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
		return;
	}
	if (!online.empty()) {
		SectionLabel(("Online \xC2\xB7 " + std::to_string(online.size())).c_str());
		for (const Friend* f: online) FriendRow(model, *f, width);
	}
	if (!offline.empty()) {
		SectionLabel(("Offline \xC2\xB7 " + std::to_string(offline.size())).c_str());
		for (const Friend* f: offline) FriendRow(model, *f, width);
	}
}

// Messages grouped by sender: each run starts with the sender's name ("You" on the right, the
// other player on the left), own bubbles are accent-filled on the right, theirs outlined on the left.
void DrawBubbles(const std::vector<Message>& messages, float width, const std::string& other) {
	auto*       draw = ImGui::GetWindowDrawList();
	const float size = S(13.5f), pad_x = S(9), pad_y = S(6), max_w = width * 0.8f, label = S(11.5f);
	std::string previous;
	bool        first = true;
	for (const auto& m: messages) {
		const std::string sender = m.mine ? std::string("") : m.name.empty() ? other : m.name;
		if (sender != previous) {
			ImGui::Dummy({0, first ? S(2) : S(8)});
			const ImVec2      p    = ImGui::GetCursorScreenPos();
			const std::string name = m.mine ? std::string("You") : Fit(label, sender, max_w);
			const float       x    = m.mine ? p.x + width - Measure(label, name).x - S(4) : p.x + S(4);
			Text(draw, label, {x, p.y}, m.mine ? COL_CREASE : COL_MUTED, name);
			ImGui::Dummy({0, S(15)});
		}
		previous = sender;
		first    = false;
		const ImVec2 box  = Measure(size, m.text, max_w - pad_x * 2);
		const float  w    = box.x + pad_x * 2;
		const float  h    = box.y + pad_y * 2;
		const ImVec2 p    = ImGui::GetCursorScreenPos();
		const float  left = m.mine ? p.x + width - w : p.x;
		const ImU32  fill = m.failed ? Rgba(229, 72, 79, 60) : m.mine ? COL_MINE : COL_SURFACE;
		draw->AddRectFilled({left, p.y}, {left + w, p.y + h}, fill, S(10));
		if (!m.mine && !m.failed) draw->AddRect({left, p.y}, {left + w, p.y + h}, COL_LINE, S(10), 0, S(1));
		Text(draw, size, {left + pad_x, p.y + pad_y}, m.pending && !m.sent ? COL_MUTED : COL_TEXT, m.text, max_w - pad_x * 2);
		ImGui::Dummy({width, h + S(3)});
		if (m.failed) {
			const ImVec2 q = ImGui::GetCursorScreenPos();
			Text(draw, S(11), {q.x + width - Measure(S(11), "Not sent").x, q.y - S(3)}, COL_RED, "Not sent");
			ImGui::Dummy({0, S(10)});
		}
	}
}

void DrawChat(Model& model, float width, float height) {
	const bool room = model.conversation == "room";
	const auto f    = std::find_if(model.friends.begin(), model.friends.end(),
	                               [&](const Friend& x) { return x.id == model.conversation; });
	if (!room && f == model.friends.end()) {
		Back(model);
		return;
	}
	// Header: back, name and status, challenge.
	auto*        draw  = ImGui::GetWindowDrawList();
	const ImVec2 line  = ImGui::GetCursorScreenPos();
	const float  row_h = S(32);
	ImGui::SetCursorScreenPos({line.x, line.y + (row_h - ImGui::GetFrameHeight()) / 2});
	if (IconButton("back", Icon::Back)) {
		Back(model);
		return;
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("Back (Esc)");
	const std::string title = room ? model.room_label + " chat" : f->name;
	const std::string sub   = room ? "Everyone in this " + std::string(model.room_label == "Match" ? "match" : "party")
	                               : StatusText(*f);
	const bool  can_play = !room && Online(*f) && f->status != "match";
	const float text_x   = line.x + S(30);
	const float title_w  = width - S(30) - (can_play ? S(42) : 0.0f);
	Text(draw, S(14.5f), {text_x, line.y + S(1)}, COL_TEXT, Fit(S(14.5f), title, title_w));
	Text(draw, S(11.5f), {text_x, line.y + S(18)}, COL_MUTED, Fit(S(11.5f), sub, title_w));
	if (can_play) {
		ImGui::SetCursorScreenPos({line.x + width - S(36), line.y + (row_h - ImGui::GetFrameHeight()) / 2});
		if (Button("VS", false, false, S(36))) OpenModeMenu();
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("Challenge to Online Versus");
		ModeMenu(*f);
	}
	ImGui::SetCursorScreenPos({line.x, line.y + row_h});
	ImGui::Dummy({0, S(4)});
	if (!room) DrawChallengeCard(model, width);

	const auto& messages = room ? model.room_messages : model.messages;
	const float input_h  = ImGui::GetFrameHeight() + S(8);
	const float list_h   = std::max(S(80), height - (ImGui::GetCursorScreenPos().y - ImGui::GetWindowPos().y) - input_h -
	                                              ImGui::GetStyle().WindowPadding.y - S(26));
	ImGui::BeginChild("messages", {width, list_h}, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
	if (messages.empty()) {
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
		ImGui::TextUnformatted(room ? "Say hi to everyone here." : "No messages yet.");
		ImGui::PopStyleColor();
	}
	DrawBubbles(messages, width - S(2), room ? std::string() : f->name);
	if (g_ui.scroll_end || messages.size() != g_ui.shown_messages) {
		const bool at_end = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - S(40);
		if (g_ui.scroll_end || at_end || (!messages.empty() && messages.back().mine)) ImGui::SetScrollHereY(1.0f);
		g_ui.scroll_end     = false;
		g_ui.shown_messages = messages.size();
	}
	ImGui::EndChild();

	// Input.
	ImGui::Dummy({0, S(2)});
	ImGui::SetNextItemWidth(width);
	if (g_ui.focus_input) {
		ImGui::SetKeyboardFocusHere();
		g_ui.focus_input = false;
	}
	ImGui::PushStyleColor(ImGuiCol_FrameBg, Vec(COL_SURFACE));
	const bool enter = ImGui::InputTextWithHint("##message", room ? "Message everyone" : "Message", g_ui.input,
	                                            sizeof(g_ui.input), ImGuiInputTextFlags_EnterReturnsTrue);
	ImGui::PopStyleColor();
	if (enter) {
		std::string text = g_ui.input;
		text.erase(0, text.find_first_not_of(' '));
		while (!text.empty() && text.back() == ' ') text.pop_back();
		// Count characters, not bytes, like the server.
		size_t chars = 0;
		for (unsigned char c: text) chars += (c & 0xC0) != 0x80;
		if (!text.empty() && chars <= MAX_TEXT) {
			const std::string nonce = Nonce();
			Message pending {0, true, model.self_name, text, nonce, true, false, false};
			if (room) {
				model.room_messages.push_back(pending);
				Queue({{"op", "room_send"}, {"channel", model.room_id}, {"text", text}, {"nonce", nonce}});
			} else {
				model.messages.push_back(pending);
				Queue({{"op", "send"}, {"peer", f->id}, {"text", text}, {"nonce", nonce}});
			}
			g_ui.input[0]   = '\0';
			g_ui.scroll_end = true;
		} else if (chars > MAX_TEXT) {
			Notice(model, "Messages can be up to 240 characters.");
		}
		g_ui.focus_input = true;
	}
}

void DrawAdd(Model& model, float width) {
	if (IconButton("back", Icon::Back)) {
		Back(model);
		return;
	}
	ImGui::SameLine();
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted("Add friends");
	ImGui::Dummy({0, S(2)});
	ImGui::SetNextItemWidth(width);
	if (g_ui.focus_input) {
		ImGui::SetKeyboardFocusHere();
		g_ui.focus_input = false;
	}
	ImGui::PushStyleColor(ImGuiCol_FrameBg, Vec(COL_SURFACE));
	if (ImGui::InputTextWithHint("##query", "Search online ID", g_ui.query, sizeof(g_ui.query))) {
		g_ui.query_changed = Clock::now();
	}
	ImGui::PopStyleColor();
	std::string query = g_ui.query;
	query.erase(0, query.find_first_not_of(' '));
	while (!query.empty() && query.back() == ' ') query.pop_back();
	if (!query.empty() && query != g_ui.query_sent && Clock::now() - g_ui.query_changed > SEARCH_DELAY) {
		g_ui.query_sent = query;
		Queue({{"op", "search"}, {"query", query}});
	}
	ImGui::Dummy({0, S(4)});
	// The search result and the sent-request list can show the same player: separate ID scopes.
	if (!query.empty() && model.search_for == query) {
		ImGui::PushID("search");
		if (model.search.empty()) {
			ImGui::TextColored(Vec(COL_MUTED), "No player with that name.");
		}
		for (const auto& p: model.search) {
			ImGui::PushID(p.id.c_str());
			ImGui::AlignTextToFramePadding();
			const float button_w = S(70);
			ImGui::TextUnformatted(Fit(ImGui::GetFontSize(), p.name, width - button_w - S(8)).c_str());
			ImGui::SameLine(width - button_w);
			if (p.relation == "friend") {
				ImGui::BeginDisabled();
				Button("Friend", false, true, button_w);
				ImGui::EndDisabled();
			} else if (p.relation == "sent") {
				if (Button("Cancel", false, false, button_w)) {
					Queue({{"op", "cancel_request"}, {"peer", p.id}});
					g_ui.query_sent.clear(); // search again: the result shows the new relation
				}
			} else if (Button(p.relation == "received" ? "Accept" : "Add", true, false, button_w)) {
				Queue({{"op", "request"}, {"peer", p.id}});
				g_ui.query_sent.clear();
			}
			ImGui::PopID();
		}
		ImGui::PopID();
	}
	if (!model.outgoing.empty()) {
		ImGui::Dummy({0, S(6)});
		SectionLabel("Sent requests");
		ImGui::PushID("sent");
		for (const auto& p: model.outgoing) {
			ImGui::PushID(p.id.c_str());
			ImGui::AlignTextToFramePadding();
			const float button_w = S(70);
			ImGui::TextColored(Vec(COL_MUTED), "%s", Fit(ImGui::GetFontSize(), p.name, width - button_w - S(8)).c_str());
			ImGui::SameLine(width - button_w);
			if (Button("Cancel", false, false, button_w)) Queue({{"op", "cancel_request"}, {"peer", p.id}});
			ImGui::PopID();
		}
		ImGui::PopID();
	}
}

void DrawPanel(Model& model, float width, float height, float top) {
	const float panel_w = S(296);
	const float margin  = S(14);
	const float panel_h = std::min(height - top - margin * 2, S(560));
	ImGui::SetNextWindowPos({width - panel_w - margin, top + margin});
	ImGui::SetNextWindowSize({panel_w, panel_h});
	if (g_ui.opened_frame) ImGui::SetNextWindowFocus();
	ImGui::PushStyleColor(ImGuiCol_WindowBg, Vec(COL_PANEL));
	ImGui::PushStyleColor(ImGuiCol_Border, Vec(Rgba(255, 255, 255, 20)));
	ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_TEXT));
	ImGui::PushStyleColor(ImGuiCol_PopupBg, Vec(Rgba(22, 25, 28)));
	ImGui::PushStyleColor(ImGuiCol_HeaderHovered, Vec(COL_HOVER));
	ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, Vec(COL_HOVER));
	ImGui::PushStyleColor(ImGuiCol_FrameBgActive, Vec(COL_HOVER));
	ImGui::PushStyleColor(ImGuiCol_NavCursor, Vec(COL_CREASE));
	ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, Vec(Rgba(140, 192, 242, 80)));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(12));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {S(12), S(10)});
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {S(6), S(5)});
	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(7));
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(9), S(5)});
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(8));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, S(1));
	ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, S(1));
	ImGui::PushFont(nullptr, S(14));
	constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
	                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
	                                   ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
	if (ImGui::Begin("##crosscrease-friends", nullptr, flags)) {
		const float inner = ImGui::GetContentRegionAvail().x;
		if (g_ui.view == View::List) {
			// Header: title, online count, add, close.
			const int online = static_cast<int>(std::count_if(model.friends.begin(), model.friends.end(), Online));
			ImGui::AlignTextToFramePadding();
			ImGui::PushFont(g_font_strong, S(16));
			ImGui::TextUnformatted("Friends");
			ImGui::PopFont();
			ImGui::SameLine();
			ImGui::TextColored(Vec(COL_MUTED), "%d online", online);
			ImGui::SameLine(inner - S(52));
			if (IconButton("add", Icon::Plus)) {
				g_ui.view        = View::Add;
				g_ui.focus_input = true;
			}
			if (ImGui::IsItemHovered()) ImGui::SetTooltip("Add friends");
			ImGui::SameLine();
			if (IconButton("close", Icon::Close)) g_open.store(false, std::memory_order_release);
			if (ImGui::IsItemHovered()) ImGui::SetTooltip("Close (F3)");
			ImGui::Dummy({0, S(2)});
			ImGui::BeginChild("list", {inner, ImGui::GetContentRegionAvail().y - S(18)}, ImGuiChildFlags_None,
			                  ImGuiWindowFlags_NoScrollbar);
			if (model.reach == Reach::Ok) {
				DrawList(model, inner);
			} else {
				ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
				ImGui::PushTextWrapPos(inner);
				ImGui::TextUnformatted(model.reach == Reach::Starting      ? "Connecting..."
				                       : model.reach == Reach::Offline     ? "The CrossCrease server cannot be reached."
				                       : model.reach == Reach::SignIn      ? "Sign in to CrossCrease again to see your friends."
				                                                           : "This server has no friends list yet.");
				ImGui::PopTextWrapPos();
				ImGui::PopStyleColor();
			}
			ImGui::EndChild();
		} else if (g_ui.view == View::Chat) {
			DrawChat(model, inner, panel_h);
		} else {
			ImGui::BeginChild("add", {inner, ImGui::GetContentRegionAvail().y - S(18)}, ImGuiChildFlags_None,
			                  ImGuiWindowFlags_NoScrollbar);
			DrawAdd(model, inner);
			ImGui::EndChild();
		}
		// Footer: the last notice, or the keys.
		const bool notice = !model.notice.empty() && Clock::now() - model.notice_at < std::chrono::seconds(5);
		ImGui::SetCursorPosY(ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y - S(14));
		ImGui::PushFont(nullptr, S(11.5f));
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(notice ? COL_AMBER : COL_MUTED));
		ImGui::TextUnformatted(notice ? Fit(S(11.5f), model.notice, inner).c_str() : "F3 close   Esc back   Right-click a friend for more");
		ImGui::PopStyleColor();
		ImGui::PopFont();
		if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) Back(model);
	}
	ImGui::End();
	ImGui::PopFont();
	ImGui::PopStyleVar(8);
	ImGui::PopStyleColor(9);
}

// Notices in the top right corner (only while the panel is closed). Returns their clickable areas.
std::vector<ImVec4> DrawToasts(Model& model, float width, float top) {
	std::vector<ImVec4> rects;
	const auto now = Clock::now();
	std::erase_if(model.toasts, [&](const Toast& t) { return !t.sticky && now - t.born > t.life; });
	const float toast_w = S(286), margin = S(14), pad = S(10);
	float       y       = top + margin;
	int         index   = 0;
	for (auto it = model.toasts.rbegin(); it != model.toasts.rend(); ++it, ++index) {
		Toast&       t       = *it;
		const float  age     = std::chrono::duration<float>(now - t.born).count();
		const float  left    = std::chrono::duration<float>(t.life).count() - age;
		const float  alpha   = t.sticky ? std::min(1.0f, age * 5) : std::clamp(std::min(age * 5, left * 2), 0.0f, 1.0f);
		const bool   buttons = t.kind == ToastKind::Request || t.kind == ToastKind::Challenge || t.kind == ToastKind::Go;
		const float  wrap    = toast_w - pad * 2;
		const float  body_h  = std::min(Measure(S(12.5f), t.body, wrap).y, S(12.5f) * 2.6f);
		const float  height  = pad + S(17) + body_h + (buttons ? S(32) : 0.0f) + pad;
		const ImVec2 a {width - toast_w - margin, y};
		const ImVec2 b {a.x + toast_w, y + height};
		rects.push_back({a.x, a.y, b.x, b.y});
		ImGui::SetNextWindowPos(a);
		ImGui::SetNextWindowSize({toast_w, height});
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {pad, pad});
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(10));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, S(1));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(7));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(9), S(4)});
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, Vec(COL_PANEL));
		ImGui::PushStyleColor(ImGuiCol_Border, Vec(t.kind == ToastKind::Challenge ? Rgba(140, 192, 242, 110)
		                                                                          : Rgba(255, 255, 255, 20)));
		const std::string name = "##crosscrease-notice" + std::to_string(index);
		ImGui::Begin(name.c_str(), nullptr,
		             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
		                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
		ImGui::PushFont(nullptr, S(13));
		auto*       draw   = ImGui::GetWindowDrawList();
		const ImU32 accent = t.kind == ToastKind::Challenge ? COL_CREASE : t.kind == ToastKind::Request ? COL_WORKS : COL_MUTED;
		draw->AddCircleFilled({a.x + pad + S(3), a.y + pad + S(7.5f)}, S(3.5f), accent);
		Text(draw, S(14), {a.x + pad + S(12), a.y + pad}, COL_TEXT, Fit(S(14), t.title, wrap - S(12)));
		draw->PushClipRect({a.x, a.y}, {b.x, a.y + pad + S(17) + body_h}, true);
		Text(draw, S(12.5f), {a.x + pad, a.y + pad + S(17)}, COL_MUTED, t.body, wrap);
		draw->PopClipRect();
		bool handled = false;
		if (buttons) {
			// The answer buttons first: they take the click over the notice itself.
			ImGui::SetCursorPos({pad, height - pad - ImGui::GetFrameHeight()});
			const auto answer = [&](bool accept) {
				if (t.kind == ToastKind::Request) {
					Queue({{"op", "respond"}, {"peer", t.peer}, {"accept", accept}});
				} else if (t.kind == ToastKind::Go) {
					if (accept) {
						Challenge go;
						go.id   = t.challenge;
						go.peer = t.peer;
						go.mode = t.mode;
						go.name = t.name;
						g_go_pending = go; // started after the loop: it adds a notice to the list being drawn
					}
				} else if (accept) {
					AcceptChallenge(t.challenge);
				} else {
					Queue({{"op", "challenge_respond"}, {"id", t.challenge}, {"accept", false}});
				}
				t.sticky = false;
				t.life   = std::chrono::duration_cast<Clock::duration>(now - t.born);
				handled  = true;
			};
			if (Button(t.kind == ToastKind::Go ? "Go" : "Accept", true)) answer(true);
			ImGui::SameLine();
			if (Button(t.kind == ToastKind::Go ? "Not now" : "Decline")) answer(false);
		}
		ImGui::SetCursorPos({0, 0});
		const float open_h = buttons ? height - pad - ImGui::GetFrameHeight() - S(4) : height;
		if (!handled && ImGui::InvisibleButton("open", {toast_w, open_h})) {
			g_open.store(true, std::memory_order_release);
			if (t.kind == ToastKind::Message || t.kind == ToastKind::Room) {
				g_ui.chat_peer = t.peer;
				g_ui.view      = View::Chat;
			}
			t.sticky = false;
			t.life   = std::chrono::duration_cast<Clock::duration>(now - t.born);
		}
		ImGui::PopFont();
		ImGui::End();
		ImGui::PopStyleColor(2);
		ImGui::PopStyleVar(6);
		y = b.y + S(8);
	}
	return rects;
}

const Challenge* OpenOutgoingOrAccepted(const Model& model) {
	const auto c = std::find_if(model.challenges.begin(), model.challenges.end(), [](const Challenge& x) {
		return x.state == "accepted" || (x.state == "pending" && !x.incoming);
	});
	return c == model.challenges.end() ? nullptr : &*c;
}

// While the panel is closed, an open challenge stays visible as one slim line at the top.
float DrawChallengePill(const Model& model, float width, float top) {
	const Challenge* c = OpenOutgoingOrAccepted(model);
	if (c == nullptr) return top;
	const std::string text = c->state == "pending" ? "Waiting for " + c->name + " to accept \xC2\xB7 " + Clock2(Remaining(*c))
	                         : c->peer_status == "searching" && c->peer_mode == c->mode
	                             ? "You vs " + c->name + " \xC2\xB7 " + c->name + " is searching " + ModeLabel(c->mode)
	                             : "You vs " + c->name + " \xC2\xB7 search Online Versus " + ModeLabel(c->mode);
	auto*        draw = ImGui::GetForegroundDrawList();
	const float  size = S(12.5f);
	const ImVec2 box  = Measure(size, text);
	const float  w = box.x + S(30), h = S(26);
	const ImVec2 a {(width - w) / 2, top + S(10)};
	draw->AddRectFilled(a, {a.x + w, a.y + h}, COL_PANEL, h / 2);
	draw->AddRect(a, {a.x + w, a.y + h}, Rgba(140, 192, 242, 110), h / 2, 0, S(1));
	draw->AddCircleFilled({a.x + S(13), a.y + h / 2}, S(3.5f), c->state == "accepted" ? COL_CREASE : COL_MUTED);
	Text(draw, size, {a.x + S(22), a.y + (h - box.y) / 2}, COL_TEXT, text);
	return top;
}

} // namespace

// --- Public ------------------------------------------------------------------------------------

void Start(uint64_t eboot_base) {
	if (g_enabled.load()) return;
	std::string title, version;
	if (!CrossCreaseOnline::Enabled() || !Loader::SystemContentParamSfoGetString("TITLE_ID", &title) ||
	    title != "PPSA34063" || CrossCreaseOnline::HttpRouteFor(URL) != CrossCreaseOnline::HttpRoute::Gateway) {
		return;
	}
	char auth[257] {};
	if (!CrossCreaseOnline::AuthorizationCode("crosscrease-social", auth, sizeof(auth), nullptr)) return;
	if (Sign(auth, "crosscrease-social-signer-check").empty()) return;
	if (Loader::SystemContentParamSfoGetString("APP_VER", &version) && version == "01.003.001") {
		g_eboot_base = eboot_base; // the main menu layout used by the Online Versus shortcut
	}
	g_enabled.store(true);
	std::thread(Worker, std::string(auth)).detach();
	::printf("CrossCrease friends: started (F3 opens the friends panel)\n");
}

bool Capturing() {
	return g_enabled.load(std::memory_order_acquire) && g_open.load(std::memory_order_acquire);
}

void Tick(SDL_Window* window) {
	if (g_enabled.load(std::memory_order_acquire)) ApplyCapture(window);
}

// SDL reports mouse positions in window coordinates; the overlay draws in pixels. They differ when
// Windows display scaling is not 100 %.
ImVec2 ToPixels(SDL_Window* window, float x, float y) {
	int w = 0, h = 0, pw = 0, ph = 0;
	if (window != nullptr && SDL_GetWindowSize(window, &w, &h) && SDL_GetWindowSizeInPixels(window, &pw, &ph) &&
	    w > 0 && h > 0) {
		return {x * static_cast<float>(pw) / static_cast<float>(w), y * static_cast<float>(ph) / static_cast<float>(h)};
	}
	return {x, y};
}

bool ProcessInput(SDL_Window* window, const SDL_Event& event) {
	if (!g_enabled.load(std::memory_order_acquire)) return false;
	if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN ||
	    (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && !(event.key.key >= SDLK_F1 && event.key.key <= SDLK_F12))) {
		g_player_input.fetch_add(1, std::memory_order_relaxed);
	}
	ApplyCapture(window);
	const bool open = g_open.load(std::memory_order_acquire);
	switch (event.type) {
		case SDL_EVENT_KEY_DOWN:
		case SDL_EVENT_KEY_UP: {
			if (event.key.key == SDLK_F3) {
				if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat) {
					g_open.store(!open, std::memory_order_release);
					ApplyCapture(window);
				}
				return true;
			}
			if (!open) return false;
			// Other function keys (fullscreen, performance overlay) keep working.
			if (event.key.key >= SDLK_F1 && event.key.key <= SDLK_F12) return false;
			const ImGuiKey key = KeyFor(event.key.key);
			if (key != ImGuiKey_None) Push({InputKind::Key, 0, 0, static_cast<int>(key), event.type == SDL_EVENT_KEY_DOWN, {}});
			return true;
		}
		case SDL_EVENT_TEXT_INPUT:
			if (!open) return false;
			Push({InputKind::Text, 0, 0, 0, false, event.text.text != nullptr ? event.text.text : ""});
			return true;
		case SDL_EVENT_TEXT_EDITING: return open;
		case SDL_EVENT_MOUSE_MOTION: {
			const ImVec2 at = ToPixels(window, event.motion.x, event.motion.y);
			Push({InputKind::MousePos, at.x, at.y, 0, false, {}});
			return open;
		}
		case SDL_EVENT_MOUSE_BUTTON_DOWN:
		case SDL_EVENT_MOUSE_BUTTON_UP: {
			const bool   down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
			const ImVec2 at   = ToPixels(window, event.button.x, event.button.y);
			bool       mine = open;
			if (!open) {
				if (down && event.button.button == SDL_BUTTON_LEFT && OverNotice(at.x, at.y)) {
					g_mouse_down_in_notice = true;
					mine                   = true;
				} else if (!down && g_mouse_down_in_notice) {
					g_mouse_down_in_notice = false;
					mine                   = true;
				}
			}
			if (!mine) return false;
			const int button = event.button.button == SDL_BUTTON_LEFT ? 0 : event.button.button == SDL_BUTTON_RIGHT ? 1
			                   : event.button.button == SDL_BUTTON_MIDDLE                                          ? 2
			                                                                                                       : -1;
			Push({InputKind::MousePos, at.x, at.y, 0, false, {}});
			if (button >= 0) Push({InputKind::MouseButton, 0, 0, button, down, {}});
			return true;
		}
		case SDL_EVENT_MOUSE_WHEEL:
			if (!open) return false;
			Push({InputKind::Wheel, event.wheel.x, event.wheel.y, 0, false, {}});
			return true;
		default: return false;
	}
}

bool Visible() {
	if (!g_enabled.load(std::memory_order_acquire)) return false;
	if (g_open.load(std::memory_order_acquire)) return true;
	std::lock_guard lock(g_mutex);
	return !g_model.toasts.empty() || OpenOutgoingOrAccepted(g_model) != nullptr;
}

uint64_t Revision() {
	// While anything is shown the overlay redraws every frame: ImGui hands queued input to the
	// widgets over several frames, and hover, focus and countdowns change without a new reply.
	if (Visible()) return g_revision.fetch_add(1, std::memory_order_relaxed) + 1;
	return g_revision.load(std::memory_order_relaxed);
}

void FeedInput() {
	if (!g_enabled.load(std::memory_order_acquire)) return;
	std::vector<Input> input;
	{
		std::lock_guard lock(g_input_mutex);
		input.swap(g_input);
	}
	auto& io = ImGui::GetIO();
	for (const auto& event: input) {
		switch (event.kind) {
			case InputKind::MousePos: io.AddMousePosEvent(event.x, event.y); break;
			case InputKind::MouseButton: io.AddMouseButtonEvent(event.value, event.down); break;
			case InputKind::Wheel: io.AddMouseWheelEvent(event.x, event.y); break;
			case InputKind::Text: io.AddInputCharactersUTF8(event.text.c_str()); break;
			case InputKind::Focus: io.ClearInputKeys(); break;
			case InputKind::Key: {
				const auto key = static_cast<ImGuiKey>(event.value);
				io.AddKeyEvent(key, event.down);
				if (key == ImGuiKey_LeftCtrl || key == ImGuiKey_RightCtrl) io.AddKeyEvent(ImGuiMod_Ctrl, event.down);
				if (key == ImGuiKey_LeftShift || key == ImGuiKey_RightShift) io.AddKeyEvent(ImGuiMod_Shift, event.down);
				if (key == ImGuiKey_LeftAlt || key == ImGuiKey_RightAlt) io.AddKeyEvent(ImGuiMod_Alt, event.down);
				break;
			}
		}
	}
	// Keyboard navigation (arrows, Tab, Enter) only inside the open panel.
	if (Capturing()) {
		io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	} else {
		io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
	}
}

void AddFonts(ImGuiIO& io) {
	// Segoe UI on Windows; the closest common sans font elsewhere. Each falls back to the overlay's
	// default font for characters it lacks (merged by the overlay for the console language).
	const auto load = [&](std::initializer_list<const char*> paths) -> ImFont* {
		for (const char* path: paths) {
			std::error_code error;
			if (std::filesystem::is_regular_file(path, error)) {
				ImFontConfig config;
				config.Flags = ImFontFlags_NoLoadError;
				if (ImFont* font = io.Fonts->AddFontFromFileTTF(path, 0.0f, &config)) return font;
			}
		}
		return nullptr;
	};
	g_font = load({"C:/Windows/Fonts/segoeui.ttf", "/System/Library/Fonts/SFNS.ttf",
	               "/System/Library/Fonts/Supplemental/Arial.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
	               "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf"});
	g_font_strong = load({"C:/Windows/Fonts/seguisb.ttf", "C:/Windows/Fonts/segoeuib.ttf",
	                      "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
	                      "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
	                      "/usr/share/fonts/noto/NotoSans-Bold.ttf"});
	if (g_font_strong == nullptr) g_font_strong = g_font;
}

void Draw(float width, float height, float top) {
	if (!g_enabled.load(std::memory_order_acquire)) return;
	g_ui.scale = std::clamp(height / 800.0f, 0.95f, 2.6f);
	ImGui::PushFont(g_font, 0.0f);
	const bool open   = g_open.load(std::memory_order_acquire);
	g_ui.opened_frame = open && !g_ui.was_open;
	const bool closed = !open && g_ui.was_open;
	g_ui.was_open     = open;
	std::vector<ImVec4> rects;
	bool                poke = false;
	{
		std::lock_guard lock(g_mutex);
		if (g_ui.opened_frame && g_ui.view == View::Chat) OpenChat(g_model, g_ui.chat_peer);
		if (closed) {
			// A closed panel shows nothing of the conversation, so it stops reading it (unread counts work).
			g_model.conversation.clear();
			g_model.messages.clear();
			g_model.cursor = 0;
		}
		if (open) {
			DrawPanel(g_model, width, height, top);
		} else {
			DrawChallengePill(g_model, width, top);
			rects = DrawToasts(g_model, width, top + (OpenOutgoingOrAccepted(g_model) != nullptr ? S(32) : 0.0f));
			if (g_go_pending) {
				const Challenge go = *g_go_pending;
				g_go_pending.reset();
				if (!StartIntoOnlineVersus(g_model, go)) {
					AddToast(g_model, {ToastKind::Info, "Go to Online Versus",
					                   "Open Online Versus, pick a team, choose " + ModeLabel(go.mode) + " and search.", go.peer,
					                   {}, {}, TOAST_LONG, false});
				}
			}
		}
		poke   = g_poke;
		g_poke = false;
	}
	ImGui::PopFont();
	if (poke) g_wake.notify_one();
	std::lock_guard lock(g_input_mutex);
	g_hit_rects = std::move(rects);
}

} // namespace Libs::CrossCreaseSocial
