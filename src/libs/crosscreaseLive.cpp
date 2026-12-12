#include "libs/crosscreaseLive.h"

#include "common/virtualMemory.h"
#include "kernel/memory.h"
#include "libs/crosscreaseOnline.h"
#include "loader/systemContent.h"

#include "kytyGitVersion.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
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

namespace Libs::CrossCreaseLive {
namespace {

using Clock = std::chrono::steady_clock;
using Json  = nlohmann::json;

constexpr const char* URL = "https://update.layer.ea.com/crosscrease/live/v1";
// Which Faceoff build a player runs, for troubleshooting (see SendClientInfo).
constexpr const char* CLIENT_URL = "https://update.layer.ea.com/crosscrease/client/v1";

// Static data of NHL 27 PPSA34063 v01.003.001, as offsets from the main executable's base (vaddr).
constexpr uint64_t RINK_HALF = 0x104adcb4; // float half width (12.954 m), float half length (30.48 m)
constexpr uint64_t TICKS     = 0x104adcd0; // int32: clock ticks left in the period, 30 per displayed second
constexpr uint64_t PERIOD    = 0x103e1888; // int32: period, counted from 0
constexpr uint64_t PUCK      = 0x103e30a0; // float X, 0, Z: game-logic puck position (metres)
constexpr uint64_t SLOTS     = 0x1047ec80; // 12 x 0x30: int32 active, 0, pointer, float X, 0, Z
constexpr int      SLOT_COUNT = 12;
constexpr int      SLOT_SIZE  = 0x30;
constexpr int      HOME_SLOTS = 6; // slots 0-5 home, 6-11 away (goalies are not in the array)

// Read 60 times a second, but keep a frame only when the game moved something (or every quarter second
// while it stands still), so the frames follow the game's own updates instead of beating against them.
constexpr auto    SAMPLE_EVERY   = std::chrono::milliseconds(16);
constexpr int64_t STOPPED_MS     = 1500; // clock still this long: a stoppage (the next tick is a faceoff drop)
constexpr int64_t STILL_FRAME_MS = 250;
constexpr auto    SEND_EVERY     = std::chrono::milliseconds(500);
constexpr size_t  MAX_FRAMES     = 120; // per kind; older frames are dropped while the server cannot be reached

// A goal: the puck inside a net (behind a goal line at +-27.13 m, between the posts at +-0.915 m, less than
// the net's 1.12 m depth) while the clock runs, and the clock stops within two seconds after.
constexpr float   GOAL_LINE = 27.13f, NET_DEPTH = 1.12f, NET_HALF_WIDTH = 0.95f;
constexpr int64_t GOAL_STOP_MS = 2000, GOAL_STILL_MS = 500;

// Team stats. The game keeps named team attributes in heap objects: +0 a static vtable, +8 a pointer to
// the name, +0x10 the FNV-1 (32-bit) hash of the name, +0x60 a pointer to the value record, whose
// [home, away] int32 pair sits at +0x20. There are two tables with the same names; the one in use has
// the score clock colours set. Found by scanning guest memory once per match (about a second).
constexpr uint64_t ATTRIBUTE_VTABLE = 0x0e9786a8; // vaddr
constexpr uint64_t HEAP_FROM = 0x1000000000, HEAP_TO = 0x1300000000;
constexpr auto     STATS_EVERY = std::chrono::milliseconds(250);
constexpr auto     STATS_RETRY = std::chrono::seconds(5);
struct StatName {
	const char* key;  // in the report
	const char* name; // the game's attribute
};
constexpr std::array<StatName, 11> STATS {{{"score", "Team_Score"},
                                           {"shots", "Team_TotalShots"},
                                           {"hits", "Team_Hits"},
                                           {"blocked", "Team_BlockedShots"},
                                           {"passes", "Team_PassAttempts"},
                                           {"passesDone", "Team_PassCompletions"},
                                           {"faceoffs", "Team_FaceoffsWon"},
                                           {"attack", "Team_TimeOfPosession"}, // seconds
                                           {"pim", "Team_PenaltyMin"},
                                           {"ppGoals", "Team_PPGoals"},
                                           {"ppChances", "Team_PPChances"}}};
constexpr const char* STATS_ANCHOR = "Team_ScoreClock_PrimaryColor";

struct Sample {
	bool    in_match = false;
	int32_t ticks    = 0;
	int32_t period   = 0;
	float   puck_x = 0, puck_z = 0;
};

struct Batch {
	int32_t           period = -1;
	int32_t           ticks  = 0;
	std::string       home_defends; // "+z", "-z" or "" (not known yet this period)
	std::vector<Json> puck;
	std::vector<Json> skaters;
	std::vector<Json> goals; // [ms, period, ticks, "+z"/"-z" net]
	std::vector<Json> stats; // [ms, {"score": [home, away], ...}] whenever a value changed
};

std::mutex              g_mutex;
Batch                   g_batch;
std::atomic<bool>       g_started {false};
std::atomic<uint32_t>   g_match {0}; // counts matches the sampler has seen begin; 0 while none runs
Match                   g_current;   // for Current(); under g_mutex

bool ReadGuest(uint64_t address, void* out, uint64_t size) {
	if (Libs::LibKernel::Memory::TryReadBacking(address, out, size)) return true;
	if (!Common::VirtualMemory::IsReadable(address, size)) return false;
	std::memcpy(out, reinterpret_cast<const void*>(address), size);
	return true;
}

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
	return {}; // No live reports until this platform has a native signer.
#endif
}

int Decimetres(float metres) {
	return static_cast<int>(std::lround(metres * 10.0f));
}

bool Plausible(float x, float z) {
	return std::isfinite(x) && std::isfinite(z) && std::fabs(x) <= 13.5f && std::fabs(z) <= 31.0f;
}

bool ReadSample(uint64_t base, Sample* sample) {
	float half[2] {};
	if (!ReadGuest(base + RINK_HALF, half, sizeof(half)) || std::fabs(half[0] - 12.954f) > 0.001f ||
	    std::fabs(half[1] - 30.48f) > 0.001f) {
		return false; // Menus (the values are 0 there), another game version, or another layout.
	}
	float puck[3] {};
	if (!ReadGuest(base + TICKS, &sample->ticks, 4) || !ReadGuest(base + PERIOD, &sample->period, 4) ||
	    !ReadGuest(base + PUCK, puck, sizeof(puck))) {
		return false;
	}
	if (sample->ticks < 0 || sample->ticks > 216000 || sample->period < 0 || sample->period > 9 ||
	    !Plausible(puck[0], puck[2])) {
		return false;
	}
	sample->puck_x = puck[0];
	sample->puck_z = puck[2];
	return true;
}

// Active skaters as [x, z, x, z, ...] in decimetres per team, plus each team's mean Z in metres.
bool ReadSkaters(uint64_t base, Json* home, Json* away, float* home_z, float* away_z, int* home_n, int* away_n) {
	std::array<uint8_t, SLOT_COUNT * SLOT_SIZE> raw {};
	if (!ReadGuest(base + SLOTS, raw.data(), raw.size())) return false;
	*home = Json::array();
	*away = Json::array();
	float sum[2] {};
	int   count[2] {};
	for (int slot = 0; slot < SLOT_COUNT; slot++) {
		int32_t active = 0;
		float   x = 0, z = 0;
		std::memcpy(&active, raw.data() + slot * SLOT_SIZE, 4);
		std::memcpy(&x, raw.data() + slot * SLOT_SIZE + 16, 4);
		std::memcpy(&z, raw.data() + slot * SLOT_SIZE + 24, 4);
		if (active != 1 || !Plausible(x, z)) continue;
		const int team = slot < HOME_SLOTS ? 0 : 1;
		Json&     list = team == 0 ? *home : *away;
		list.push_back(Decimetres(x));
		list.push_back(Decimetres(z));
		sum[team] += z;
		count[team]++;
	}
	*home_n = count[0];
	*away_n = count[1];
	*home_z = count[0] > 0 ? sum[0] / static_cast<float>(count[0]) : 0.0f;
	*away_z = count[1] > 0 ? sum[1] / static_cast<float>(count[1]) : 0.0f;
	return true;
}

// At a faceoff drop the teams stand in a known way. Centre ice: each team in its own half. End-zone dot:
// the defending team stands deeper towards its own goal. Returns "+z"/"-z" for the end the home team
// defends, or "" when this drop does not tell.
std::string HomeDefendsFromDrop(float puck_x, float puck_z, float home_z, float away_z) {
	if (std::fabs(puck_x) < 1.5f && std::fabs(puck_z) < 1.5f) {
		return home_z > away_z ? "+z" : "-z";
	}
	if (std::fabs(puck_z) > 15.0f) {
		const float end         = puck_z > 0 ? 1.0f : -1.0f;
		const bool  home_deeper = end * (home_z - away_z) > 0;
		return (home_deeper == (end > 0)) ? "+z" : "-z";
	}
	return {};
}

void SampleLoop(uint64_t base, Clock::time_point start) {
	int32_t     last_ticks  = -1;
	int32_t     last_period = -1;
	int64_t     tick_ms     = 0; // when the clock last moved
	bool        in_match    = false;
	std::string home_defends;
	Json        last_frame;    // [ticks, x, z, home, away] of the last kept frame
	int64_t     last_kept = 0; // its time
	int64_t     net_ms = -1;   // when the puck was last seen in a net with the clock running
	int         net_end = 0;   // which net: +1 (+Z end) or -1
	int32_t     net_ticks = 0;
	bool        goal_sent = false;
	auto        next = Clock::now();
	for (;;) {
		next += SAMPLE_EVERY;
		const auto late = Clock::now();
		if (next < late) next = late; // Fell behind (the PC was busy): carry on from now, do not catch up.
		std::this_thread::sleep_until(next);
		Sample sample;
		if (!ReadSample(base, &sample)) {
			if (in_match) {
				in_match = false;
				g_match.store(0);
				std::lock_guard lock(g_mutex);
				g_batch   = Batch {};
				g_current = Match {};
			}
			last_ticks = -1;
			last_frame = Json();
			net_ms     = -1;
			continue;
		}
		if (!in_match) {
			in_match = true;
			static uint32_t matches = 0;
			g_match.store(++matches);
			::printf("CrossCrease live: match layout found\n");
		}
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
		if (sample.period != last_period) {
			last_period  = sample.period;
			home_defends.clear(); // Ends swap every period.
		}
		Json  home, away;
		float home_z = 0, away_z = 0;
		int   home_n = 0, away_n = 0;
		const bool moving  = last_ticks >= 0 && sample.ticks != last_ticks;
		const bool dropped = moving && ms - tick_ms >= STOPPED_MS;
		const bool skaters = ReadSkaters(base, &home, &away, &home_z, &away_z, &home_n, &away_n);
		if (dropped && skaters && home_n >= 3 && away_n >= 3) {
			const auto side = HomeDefendsFromDrop(sample.puck_x, sample.puck_z, home_z, away_z);
			if (!side.empty()) home_defends = side;
		}
		if (moving || last_ticks < 0) tick_ms = ms;
		last_ticks = sample.ticks;

		// Goals: remember the puck in a net while the clock runs (or has just stopped); it is a goal once the
		// clock has stood still for half a second.
		const float depth = std::fabs(sample.puck_z) - GOAL_LINE;
		if (ms - tick_ms < 250 && depth > 0.0f && depth < NET_DEPTH && std::fabs(sample.puck_x) < NET_HALF_WIDTH) {
			if (net_ms < 0 || ms - net_ms > GOAL_STOP_MS) goal_sent = false;
			net_ms    = ms;
			net_end   = sample.puck_z > 0 ? 1 : -1;
			net_ticks = sample.ticks;
		}
		Json goal;
		if (net_ms >= 0 && !goal_sent && ms - net_ms <= GOAL_STOP_MS && ms - tick_ms >= GOAL_STILL_MS) {
			goal_sent = true;
			goal      = Json::array({net_ms, sample.period, net_ticks, net_end > 0 ? "+z" : "-z"});
			::printf("CrossCrease live: goal in the %s net\n", net_end > 0 ? "+z" : "-z");
		}
		if (net_ms >= 0 && ms - net_ms > GOAL_STOP_MS) net_ms = -1;

		Json frame = Json::array({sample.ticks, Decimetres(sample.puck_x), Decimetres(sample.puck_z), home, away});
		const bool moved = frame != last_frame;
		std::lock_guard lock(g_mutex);
		g_batch.period       = sample.period;
		g_batch.ticks        = sample.ticks;
		g_current.period     = sample.period;
		g_current.ticks      = sample.ticks;
		g_batch.home_defends = home_defends;
		if (!goal.is_null()) g_batch.goals.push_back(std::move(goal));
		if (!moved && ms - last_kept < STILL_FRAME_MS) continue;
		last_frame = std::move(frame);
		last_kept  = ms;
		g_batch.puck.push_back(Json::array({ms, sample.ticks, Decimetres(sample.puck_x), Decimetres(sample.puck_z)}));
		if (g_batch.puck.size() > MAX_FRAMES) g_batch.puck.erase(g_batch.puck.begin());
		if (skaters) {
			g_batch.skaters.push_back(Json::array({ms, std::move(home), std::move(away)}));
			if (g_batch.skaters.size() > MAX_FRAMES) g_batch.skaters.erase(g_batch.skaters.begin());
		}
	}
}

uint32_t Fnv1(const char* text) {
	uint32_t hash = 0x811c9dc5u;
	for (; *text != 0; text++) hash = (hash * 0x01000193u) ^ static_cast<uint8_t>(*text);
	return hash;
}

struct StatSlot {
	uint64_t object = 0;
	uint64_t record = 0;
};

#if defined(_WIN32)
// Reads that fail instead of faulting: the game may unmap memory while this thread scans it.
bool ReadSafe(uint64_t address, void* out, size_t size) {
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), out, size, &got) != 0 && got == size;
}

// Every attribute object whose name is one of the wanted ones (and the anchor), by scanning the guest heap.
bool FindStats(uint64_t base, std::array<StatSlot, STATS.size()>* slots) {
	const uint64_t vtable = base + ATTRIBUTE_VTABLE;
	std::array<uint32_t, STATS.size() + 1> hashes {};
	for (size_t i = 0; i < STATS.size(); i++) hashes[i] = Fnv1(STATS[i].name);
	hashes[STATS.size()] = Fnv1(STATS_ANCHOR);
	std::array<std::vector<StatSlot>, STATS.size() + 1> found;
	std::vector<uint64_t> chunk(512 * 1024); // 4 MB
	MEMORY_BASIC_INFORMATION info {};
	for (uint64_t at = HEAP_FROM; at < HEAP_TO && VirtualQuery(reinterpret_cast<LPCVOID>(at), &info, sizeof(info)) != 0;
	     at = reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize) {
		if (info.State != MEM_COMMIT || (info.Protect != PAGE_READWRITE && info.Protect != PAGE_EXECUTE_READWRITE)) continue;
		const uint64_t from = reinterpret_cast<uint64_t>(info.BaseAddress), to = from + info.RegionSize;
		for (uint64_t part = from; part < to; part += chunk.size() * 8) {
			const size_t words = static_cast<size_t>(std::min<uint64_t>(chunk.size(), (to - part) / 8));
			if (!ReadSafe(part, chunk.data(), words * 8)) continue;
			for (size_t w = 0; w + 12 < words; w++) {
				if (chunk[w] != vtable) continue;
				const auto hash = static_cast<uint32_t>(chunk[w + 2]);
				for (size_t k = 0; k < hashes.size(); k++) {
					if (hash != hashes[k]) continue;
					char name[64] {};
					const char* want = k < STATS.size() ? STATS[k].name : STATS_ANCHOR;
					if (ReadSafe(chunk[w + 1], name, std::strlen(want) + 1) && std::strcmp(name, want) == 0) {
						found[k].push_back({part + w * 8, chunk[w + 12]});
					}
				}
			}
		}
	}
	// The table in use: the one whose score clock colour is set. Each stat from the same table (nearest).
	uint64_t anchor = 0;
	for (const auto& slot: found[STATS.size()]) {
		int32_t pair[2] {};
		if (ReadSafe(slot.record + 0x20, pair, sizeof(pair)) && (pair[0] != 0 || pair[1] != 0)) anchor = slot.object;
	}
	if (anchor == 0) return false;
	for (size_t i = 0; i < STATS.size(); i++) {
		if (found[i].empty()) return false;
		const auto distance = [&](const StatSlot& s) { return s.object > anchor ? s.object - anchor : anchor - s.object; };
		(*slots)[i] = *std::min_element(found[i].begin(), found[i].end(),
		                                [&](const StatSlot& a, const StatSlot& b) { return distance(a) < distance(b); });
	}
	return true;
}

// The current values, or false when an object moved or a value is out of range (then scan again).
bool ReadStats(uint64_t base, const std::array<StatSlot, STATS.size()>& slots, Json* values) {
	*values = Json::object();
	for (size_t i = 0; i < STATS.size(); i++) {
		uint64_t head[13] {};
		int32_t  pair[2] {};
		if (!ReadSafe(slots[i].object, head, sizeof(head)) || head[0] != base + ATTRIBUTE_VTABLE || head[12] != slots[i].record ||
		    !ReadSafe(slots[i].record + 0x20, pair, sizeof(pair)) || pair[0] < 0 || pair[1] < 0 || pair[0] > 100000 ||
		    pair[1] > 100000) {
			return false;
		}
		(*values)[STATS[i].key] = Json::array({pair[0], pair[1]});
	}
	return true;
}

void StatsLoop(uint64_t base, Clock::time_point start) {
	std::array<StatSlot, STATS.size()> slots {};
	uint32_t          found_for = 0; // the match the slots belong to
	Clock::time_point next_scan = Clock::now();
	Json              last;
	for (;;) {
		std::this_thread::sleep_for(STATS_EVERY);
		const uint32_t match = g_match.load();
		if (match == 0) {
			found_for = 0;
			last      = Json();
			continue;
		}
		Json values;
		if (found_for != match || !ReadStats(base, slots, &values)) {
			found_for = 0;
			if (Clock::now() < next_scan) continue;
			next_scan = Clock::now() + STATS_RETRY;
			if (!FindStats(base, &slots) || !ReadStats(base, slots, &values)) continue;
			found_for = match;
			::printf("CrossCrease live: team stats found\n");
		}
		if (values == last) continue;
		last          = values;
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
		std::lock_guard lock(g_mutex);
		const Json score = values.value("score", Json());
		if (score.is_array() && score.size() == 2 && score[0].is_number_integer() && score[1].is_number_integer()) {
			g_current.home_score = score[0].get<int32_t>();
			g_current.away_score = score[1].get<int32_t>();
		}
		g_batch.stats.push_back(Json::array({ms, values}));
		if (g_batch.stats.size() > 20) g_batch.stats.erase(g_batch.stats.begin());
	}
}
#endif

std::string RunId() {
	std::random_device rd;
	std::mt19937_64    random((static_cast<uint64_t>(rd()) << 32) ^ rd() ^
	                          static_cast<uint64_t>(Clock::now().time_since_epoch().count()));
	char text[17] {};
	std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(random()));
	return text;
}

void SendLoop(std::string auth, Clock::time_point start) {
	const std::string run = RunId();
	uint64_t          seq = 0;
	std::chrono::milliseconds wait = SEND_EVERY;
	bool              live = false;
	for (;;) {
		std::this_thread::sleep_for(wait);
		Batch batch;
		{
			std::lock_guard lock(g_mutex);
			if (g_batch.puck.empty()) {
				wait = SEND_EVERY;
				continue;
			}
			batch = std::move(g_batch);
			g_batch = Batch {};
			g_batch.period       = batch.period;
			g_batch.ticks        = batch.ticks;
			g_batch.home_defends = batch.home_defends;
		}
		if (batch.goals.size() > 4) batch.goals.erase(batch.goals.begin(), batch.goals.end() - 4);
		if (batch.stats.size() > 20) batch.stats.erase(batch.stats.begin(), batch.stats.end() - 20);
		const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
		Json payload = {{"run", run},           {"seq", ++seq},           {"now", now},
		                {"period", batch.period}, {"ticks", batch.ticks}, {"homeDefends", batch.home_defends},
		                {"puck", batch.puck},   {"skaters", batch.skaters},
		                {"goals", batch.goals},   {"stats", batch.stats}};
		const auto timestamp =
		    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
		const std::string text = payload.dump();
		CrossCreaseOnline::HttpExchange exchange;
		exchange.method             = "POST";
		exchange.url                = URL;
		exchange.headers            = {{"Content-Type", "application/json"}};
		exchange.body               = Json {{"onlineId", CrossCreaseOnline::OnlineId("")},
		                                    {"time", timestamp},
		                                    {"payload", text},
		                                    {"signature", Sign(auth, "crosscrease-live-v1\n" + std::to_string(timestamp) +
		                                                                 "\n" + text)}}
		                    .dump();
		exchange.connect_timeout_ms = 2000;
		exchange.recv_timeout_ms    = 2000;
		CrossCreaseOnline::HttpPerform(&exchange);

		bool now_live = false;
		if (exchange.error != CrossCreaseOnline::HttpExchange::Error::None) {
			wait = std::chrono::milliseconds(5000);
		} else if (exchange.status == 200) {
			try {
				now_live = Json::parse(exchange.response_body).value("live", false);
			} catch (...) {
				now_live = false;
			}
			// Not in an online match (offline modes, menus): ask again now and then.
			wait = now_live ? SEND_EVERY : std::chrono::milliseconds(5000);
		} else if (exchange.status == 429) {
			wait = std::chrono::milliseconds(3000);
		} else {
			wait = std::chrono::milliseconds(60000); // 401/400/404: an older server or a sign-in problem.
		}
		if (now_live != live) {
			live = now_live;
			::printf("CrossCrease live: %s\n", live ? "reporting this match" : "not reporting (no online match)");
		}
	}
}

// The host system, for troubleshooting: "Windows 10.0.26200", and Wine's version when running on Wine or
// Proton ("" otherwise).
void HostSystem(std::string* os, std::string* wine) {
	*os   = "unknown";
	*wine = "";
#if defined(_WIN32)
	if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr) {
		using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
		if (const auto get = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")); get != nullptr) {
			OSVERSIONINFOW info {};
			info.dwOSVersionInfoSize = sizeof(info);
			if (get(&info) == 0) {
				*os = "Windows " + std::to_string(info.dwMajorVersion) + "." + std::to_string(info.dwMinorVersion) + "." +
				      std::to_string(info.dwBuildNumber);
			}
		}
		using WineVersionFn = const char*(__cdecl*)();
		if (const auto wine_version = reinterpret_cast<WineVersionFn>(GetProcAddress(ntdll, "wine_get_version"));
		    wine_version != nullptr) {
			const char* text = wine_version();
			*wine            = text != nullptr && *text != 0 ? std::string(text).substr(0, 40) : "unknown";
		}
	}
#endif
}

// Tells the CrossCrease server which Faceoff build this player runs (the build label, release tag and
// commit), with the game's title and version and the host system. Signed like the live reports, sent
// once a run after sign-in and again every hour. A server without this endpoint answers 404: then it
// stops. Nothing here is personal: no paths, hardware ids or addresses.
void SendClientInfo(std::string auth, std::string title, std::string game_version, bool live) {
	std::string os, wine;
	HostSystem(&os, &wine);
	const Json payload = {{"build", KYTY_BUILD_LABEL}, {"version", KYTY_GIT_VERSION}, {"commit", KYTY_GIT_HASH},
	                      {"game", title},             {"gameVersion", game_version}, {"os", os},
	                      {"wine", wine},              {"live", live}};
	const std::string text = payload.dump();
	int failures = 0;
	for (;;) {
		const auto timestamp =
		    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
		CrossCreaseOnline::HttpExchange exchange;
		exchange.method             = "POST";
		exchange.url                = CLIENT_URL;
		exchange.headers            = {{"Content-Type", "application/json"}};
		exchange.body               = Json {{"onlineId", CrossCreaseOnline::OnlineId("")},
		                                    {"time", timestamp},
		                                    {"payload", text},
		                                    {"signature", Sign(auth, "crosscrease-client-v1\n" + std::to_string(timestamp) +
		                                                                 "\n" + text)}}
		                    .dump();
		exchange.connect_timeout_ms = 5000;
		exchange.recv_timeout_ms    = 5000;
		CrossCreaseOnline::HttpPerform(&exchange);
		if (exchange.error == CrossCreaseOnline::HttpExchange::Error::None && exchange.status == 200) {
			failures = 0;
			std::this_thread::sleep_for(std::chrono::hours(1));
		} else if (exchange.error == CrossCreaseOnline::HttpExchange::Error::None && exchange.status != 429 &&
		           exchange.status < 500) {
			return; // 404: an older server; 401/400: nothing to retry
		} else if (++failures > 20) {
			return;
		} else {
			std::this_thread::sleep_for(std::chrono::seconds(30)); // the server is not reachable yet
		}
	}
}

} // namespace

bool Current(Match* match) {
	if (g_match.load() == 0) return false;
	std::lock_guard lock(g_mutex);
	*match = g_current;
	return true;
}

void Start(uint64_t eboot_base) {
	if (eboot_base == 0 || g_started.exchange(true)) return;
	std::string title, version;
	if (!CrossCreaseOnline::Enabled() || CrossCreaseOnline::HttpRouteFor(URL) != CrossCreaseOnline::HttpRoute::Gateway) {
		return;
	}
	Loader::SystemContentParamSfoGetString("TITLE_ID", &title);
	Loader::SystemContentParamSfoGetString("APP_VER", &version);
	char auth[257] {};
	if (!CrossCreaseOnline::AuthorizationCode("crosscrease-live", auth, sizeof(auth), nullptr)) return;
	if (Sign(auth, "crosscrease-live-signer-check").empty()) return;
	// The live rink only knows this game and version; the build info is sent for any.
	const bool live = title == "PPSA34063" && version == "01.003.001";
	std::thread(SendClientInfo, std::string(auth), title.substr(0, 20), version.substr(0, 20), live).detach();
	if (!live) return;
	const auto start = Clock::now();
	std::thread(SampleLoop, eboot_base, start).detach();
	std::thread(SendLoop, std::string(auth), start).detach();
#if defined(_WIN32)
	std::thread(StatsLoop, eboot_base, start).detach();
#endif
	::printf("CrossCrease live: started\n");
}

} // namespace Libs::CrossCreaseLive
