// Tests for the list of game files that failed (common/failedFiles.h) for the empty indirect SH entry rule (pm4.h),
// the damaged register tables (damagedTables.h), the empty list entry of a crash (nullSlots.h), the next packet after a
// hole in a command buffer (pm4Resync.h) and the files a game folder must have (gameFiles.h).

#include "common/failedFiles.h"
#include "graphics/guest_gpu/command_processor/damagedTables.h"
#include "graphics/guest_gpu/command_processor/pm4Resync.h"
#include "graphics/guest_gpu/pm4.h"
#include "loader/gameFiles.h"
#include "loader/nullSlots.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failed = 0;

void Check(bool ok, const char* what) {
	if (!ok) {
		std::printf("FAILED: %s\n", what);
		g_failed++;
	}
}

size_t Lines(const std::string& text) {
	size_t n = 0;
	for (size_t at = text.find("NHL27FILE "); at != std::string::npos; at = text.find("NHL27FILE ", at + 1)) {
		n++;
	}
	return n;
}

} // namespace

int main() {
	namespace FF = Common::FailedFiles;
	constexpr int ENOENT_RESULT = static_cast<int>(0x80020002u);

	FF::Clear();
	Check(FF::Text().empty(), "an empty list gives no text");

	FF::Record("open", "/app0/Data/layout.toc", ENOENT_RESULT);
	FF::Record("open", "/app0/Data/layout.toc", ENOENT_RESULT);
	FF::Record("stat", "/app0/Data/layout.toc", ENOENT_RESULT);
	auto text = FF::Text();
	Check(Lines(text) == 2, "the same failure is one line, another call is a second line");
	Check(text.find("open 0x80020002 x2 /app0/Data/layout.toc") != std::string::npos, "count and result");
	Check(text.find("last 2 of 3") != std::string::npos, "title counts entries and failures");

	FF::Clear();
	for (int i = 0; i < 100; i++) {
		FF::Record("open", ("/app0/f" + std::to_string(i)).c_str(), ENOENT_RESULT);
	}
	text = FF::Text();
	Check(Lines(text) == FF::CAPACITY, "the list holds CAPACITY entries");
	Check(text.find("/app0/f35\n") == std::string::npos && text.find("/app0/f36\n") != std::string::npos,
	      "the oldest entries go first");
	Check(text.find("/app0/f98\n") < text.find("/app0/f99\n"), "the newest is last");

	FF::Record("open", "/app0/f36", ENOENT_RESULT); // seen again: now the newest
	FF::Record("open", "/app0/new", ENOENT_RESULT); // pushes out f37
	text = FF::Text();
	Check(text.find("/app0/f36\n") != std::string::npos && text.find("/app0/f37\n") == std::string::npos,
	      "a repeated failure moves to the end");

	FF::Clear();
	FF::Record("open", "C:/Users/somebody/game/x.bin", ENOENT_RESULT);
	text = FF::Text();
	Check(text.find("somebody") == std::string::npos && text.find(" x.bin") != std::string::npos,
	      "a host path keeps only its file name");
	FF::Clear();
	FF::Record("open", ("/app0/" + std::string(400, 'a') + "/end.bin").c_str(), ENOENT_RESULT);
	Check(FF::Text().find("a/end.bin\n") != std::string::npos, "a long path keeps its end");
	FF::Record("open", nullptr, ENOENT_RESULT);
	FF::Record(nullptr, "/app0/x", ENOENT_RESULT);
	FF::Record("open", "", ENOENT_RESULT);
	Check(Lines(FF::Text()) == 1, "empty input is ignored");

	namespace Pm4 = Libs::Graphics::Pm4;
	Check(Pm4::IsEmptyIndirectShEntry(0, 0), "two zero words are an empty entry");
	Check(!Pm4::IsEmptyIndirectShEntry(0, 1), "a value is not an empty entry");
	Check(!Pm4::IsEmptyIndirectShEntry(0x2bb, 0), "a register with the value 0 is not an empty entry");
	Check(!Pm4::IsEmptyIndirectShEntry(0xffffffffu, 0), "the padding offset is not an empty entry");
	Check(Pm4::DropWholeIndirectTable(10, 10), "a table of unknown registers only is dropped");
	Check(Pm4::DropWholeIndirectTable(5, 10), "half of the entries unknown: dropped");
	Check(!Pm4::DropWholeIndirectTable(1, 10), "one unknown entry of ten: the others are used");
	Check(Pm4::DropWholeIndirectTable(1, 1), "a table of one unknown entry is dropped");

	{
		Libs::Graphics::DamagedTables tables;
		const uint32_t                words[4] = {0, 0x1fe53e70, 0, 0x100};
		const auto                    hash     = Libs::Graphics::DamagedTables::Hash(words, 4);
		Check(tables.Skip(0x1fe0021c00, 2, hash) == 0, "a table that never failed is not skipped");
		tables.Add(0x1fe0021c00, 2, hash);
		Check(tables.Skip(0x1fe0021c00, 2, hash) == 1 && tables.Skip(0x1fe0021c00, 2, hash) == 2, "skips are counted");
		Check(tables.Skip(0x1fe0021c00, 2, hash + 1) == 0, "other words at the address are a new table");
		Check(tables.Skip(0x1fe0021c08, 2, hash) == 0, "the same words elsewhere are a new table");
		for (uint64_t i = 0; i < Libs::Graphics::DamagedTables::Capacity; i++) {
			tables.Add(0x1000 + i * 16, 2, hash);
		}
		Check(tables.Skip(0x1fe0021c00, 2, hash) == 0 && tables.Skip(0x1000, 2, hash) == 1, "the oldest table makes room");
	}
	{
		// The list and the registers of a player's crash: entry 1097 of 3431 is empty.
		constexpr uint64_t    list = 0x2b2e6b0018;
		std::vector<uint64_t> entries(3431, 0x29be011dd0);
		entries[1097]   = 0;
		const auto read = [&](uint64_t address, uint64_t& value) {
			if (address < list || address >= list + entries.size() * 8) {
				return false;
			}
			value = entries[(address - list) / 8];
			return true;
		};
		uint64_t         regs[] = {0, 0x2b2e6b0000, 0x12de803ac0, 0xd67, 0x6b38, list, 0x2248, 0};
		Loader::NullSlot slots[4];
		Check(Loader::FindNullSlots(regs, 8, slots, 4, read) == 1 && slots[0].base == 5 && slots[0].index == 6 &&
		          slots[0].address == list + 0x2248,
		      "the empty entry is found from the registers");
		Check(slots[0].empty_before == 0 && slots[0].empty_after == 0 && slots[0].looked_at == 2333 && slots[0].filled_later == 2333,
		      "one hole: the list goes on after it");
		std::fill(entries.begin() + 1097, entries.end(), 0);
		// The end of the list is now empty too, so the register with its size (0x6b38) gives a second candidate.
		Check(Loader::FindNullSlots(regs, 8, slots, 4, read) == 2 && slots[1].address == list + 0x2248 &&
		          slots[1].empty_after == 2333 && slots[1].filled_later == 0,
		      "a list that ends early");
		std::fill(entries.begin(), entries.end(), 1);
		Check(Loader::FindNullSlots(regs, 8, slots, 4, read) == 0, "a filled entry is not reported");
	}

	// The next packet after a hole.
	{
		namespace Pm4 = Libs::Graphics::Pm4;
		const auto next = [](const std::vector<uint32_t>& words, uint32_t from) {
			return Pm4::FindNextPacket([&](uint32_t i) { return words.at(i); }, from, static_cast<uint32_t>(words.size()),
			                           [](uint32_t opcode) { return opcode == Pm4::IT_NOP || opcode == Pm4::IT_CLEAR_STATE; });
		};
		const uint32_t nop3  = KYTY_PM4(3, Pm4::IT_NOP, 0u);
		const uint32_t clear = KYTY_PM4(2, Pm4::IT_CLEAR_STATE, 0u);
		Check(next({0, 0, 0, clear, 1, clear, 2}, 0) == 3, "zeros, then packets up to the end");
		Check(next({clear, 0, 0, 0}, 1) == 4, "zeros up to the end: the rest is lost");
		Check(next({0, 0, 7, 9, nop3, 5, 6, clear, 1}, 0) == 4, "the rest of a packet without its header");
		Check(next({0, clear, nop3, 5, 6, clear, 1, clear, 1, clear, 1}, 0) == 2,
		      "a value that looks like a header is not taken when nothing follows it");
		Check(next({0, nop3, 5, 6, nop3, 5}, 0) == 6, "a packet that goes past the end is none");
		Check(next({0, KYTY_PM4(2, 0x77u, 0u), 1, clear, 1}, 0) == 3, "an unknown command is none");
		Check(next({0, 0x80000000u, clear, 1}, 0) == 1, "filler words are packets of their own");
		Check(next({0, clear, 1, clear, 1, clear, 1, clear, 1, 0, 0}, 0) == 1, "four packets are enough before another hole");
	}

	// The files the game cannot start without.
	{
		const auto missing = [](std::vector<std::string> absent) {
			return Loader::MissingGameFiles([&](std::string_view path) {
				return std::find(absent.begin(), absent.end(), path) == absent.end();
			});
		};
		Check(missing({}).empty(), "a complete folder");
		Check(missing({"sce_module/libc.prx"}) == std::vector<std::string_view> {"sce_module/libc.prx"}, "no libc.prx");
		Check(missing({"Scripts/BootIni/MemoryInit.ini"}) == std::vector<std::string_view> {"Scripts/BootIni/MemoryInit.ini"},
		      "no MemoryInit.ini");
		Check(missing({"Data/initfs_Ps5"}).empty(), "the file in Patch is enough");
		Check(missing({"Data/layout.toc"}) == std::vector<std::string_view> {"Data/layout.toc"},
		      "layout.toc only in Patch: the game crashes while it loads");
		Check(missing({"Patch/layout.toc", "Patch/initfs_Ps5"}).empty(), "no Patch folder");
		Check(missing({"Data/layout.toc", "Patch/layout.toc", "Data/initfs_Ps5", "Patch/initfs_Ps5"}).size() == 2,
		      "the main files of Data");

		// The same from the log of a game that ran without the check.
		const std::string start = "return from main = 0\n--- Game files that failed (last 15 of 17, newest last) ---\n";
		Check(Loader::MissingGameFilesInLog(start + "NHL27FILE stat 0x80020002 x1 /app0/Patch/layout.toc\n"
		                                            "NHL27FILE apr 0x80020002 x1 /app0/Data/layout.toc\r\n"
		                                            "NHL27FILE stat 0x80020002 x1 /app0/Patch/initfs_Ps5\n"
		                                            "NHL27FILE apr 0x80020002 x1 /app0/Data/initfs_Ps5")
		              .size() == 2,
		      "a log of an incomplete folder");
		Check(Loader::MissingGameFilesInLog(start + "NHL27FILE stat 0x80020002 x1 /app0/Patch/layout.toc\n"
		                                            "NHL27FILE stat 0x80020002 x1 /app0/Patch/initfs_Ps5\n"
		                                            "NHL27FILE open 0x80020002 x2 /app0/Data/layout.toc.old\n")
		          .empty(),
		      "a complete folder without Patch");
		Check(Loader::MissingGameFilesInLog("opened /app0/Data/layout.toc\nNHL27FILE open 0x8002000d x1 /app0/Data/layout.toc\n")
		          .empty(),
		      "only lines of files that are not there count");
	}

	std::printf(g_failed == 0 ? "failed_files_tests: all passed\n" : "failed_files_tests: %d failed\n", g_failed);
	return g_failed == 0 ? 0 : 1;
}
