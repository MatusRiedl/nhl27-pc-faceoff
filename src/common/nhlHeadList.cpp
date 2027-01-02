// NHL 27 (PPSA34063 v01.003.001): the full list of heads for the player editor of Franchise Mode.
//
// What the editor offers is described in a text file of the game, gamemodes/creation_zone/creation_world.json. For
// Franchise Mode it lists only the player's own head and one grey bust. When a player is created, the same page offers
// every head of the table playerheads.csv. This puts these heads into the list for Franchise Mode.
//
// Nothing of the game is changed on disk and nothing of it is part of this source: the changed text is made in memory
// from the user's own game files, when the game reads the menu for the first time. It keeps its size (the new entries
// take the room of indentation), so it fits in its place in the file. The bytes of both sources and of the result are
// checked; if one differs, the game gets its own file.
#include "common/nhlHeadList.h"

#include "common/file.h"
#include "common/stringUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace Common::NhlHeadList {

namespace {

// Both are stored uncompressed: pieces of 256 KiB, each behind a head of 8 bytes that starts with its size (big-endian).
constexpr size_t PieceSize = 0x40000;
constexpr size_t PieceHead = 8;

constexpr std::string_view MenuFile    = "/patch/ps5/superbundlelayout/nhl_installpackage_00/cas_05.cas";
constexpr uint64_t         MenuOffset  = 0xdab42da;
constexpr uint32_t         MenuSize    = 5199592;
constexpr uint64_t         MenuHash    = 0xeddb430fd0968edaull;
constexpr uint64_t         ResultHash  = 0x28e66f8d031129c9ull;
constexpr const char*      HeadsFile   = "cas_09.cas";
constexpr uint64_t         HeadsOffset = 0x36c4f82;
constexpr uint32_t         HeadsSize   = 32139;
constexpr uint64_t         HeadsHash   = 0x67ca2cb7968cf345ull;

std::atomic_bool     g_enabled {false};
std::once_flag       g_once;
std::vector<uint8_t> g_menu; // empty: the game gets its own file
thread_local bool    t_building = false;

uint64_t Fnv1a64(const uint8_t* data, size_t size) {
	uint64_t hash = 14695981039346656037ull;
	for (size_t i = 0; i < size; i++) {
		hash = (hash ^ data[i]) * 1099511628211ull;
	}
	return hash;
}

bool ReadPart(const std::filesystem::path& path, uint64_t offset, uint32_t size, uint64_t hash,
              std::vector<uint8_t>* out) {
	File     file(path, File::Mode::Read);
	uint32_t got = 0;
	if (file.IsInvalid() || !file.Seek(offset)) {
		return false;
	}
	out->resize(size);
	file.Read(out->data(), size, &got);
	return got == size && Fnv1a64(out->data(), size) == hash;
}

std::vector<std::vector<std::string_view>> ReadTable(std::string_view text) {
	std::vector<std::vector<std::string_view>> rows;
	while (!text.empty()) {
		const auto end  = text.find("\r\n");
		auto       line = text.substr(0, end);
		text.remove_prefix(end == std::string_view::npos ? text.size() : end + 2);
		auto& row = rows.emplace_back();
		while (true) {
			const auto comma = line.find(',');
			row.push_back(line.substr(0, comma));
			if (comma == std::string_view::npos) {
				break;
			}
			line.remove_prefix(comma + 1);
		}
	}
	return rows;
}

bool IsSpace(char c) {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Replaces the one list `"Choices" : [ "<only>" ]` by the heads, sorted by their number.
bool ReplaceList(std::string* text, const std::string& only, const std::vector<std::string>& names) {
	constexpr std::string_view Key   = "\"Choices\" :";
	const auto                 entry = '"' + only + '"';
	size_t                     found = std::string::npos;
	size_t                     begin = 0;
	size_t                     open  = 0;
	for (auto at = text->find(entry); at != std::string::npos; at = text->find(entry, at + 1)) {
		size_t bracket = at;
		while (bracket > 0 && IsSpace((*text)[bracket - 1])) {
			bracket--;
		}
		if (bracket == 0 || (*text)[bracket - 1] != '[') {
			continue;
		}
		size_t key = --bracket;
		while (key > 0 && IsSpace((*text)[key - 1])) {
			key--;
		}
		if (key < Key.size() || text->compare(key - Key.size(), Key.size(), Key) != 0) {
			continue;
		}
		size_t end = at + entry.size();
		while (end < text->size() && IsSpace((*text)[end])) {
			end++;
		}
		if (end == text->size() || (*text)[end] != ']') {
			continue;
		}
		if (found != std::string::npos) {
			return false;
		}
		found = at;
		begin = key - Key.size();
		open  = bracket;
	}
	if (found == std::string::npos) {
		return false;
	}
	size_t tabs = begin;
	while (tabs > 0 && (*text)[tabs - 1] == '\t') {
		tabs--;
	}
	const auto  indent = text->substr(tabs, begin - tabs);
	const auto  space  = text->substr(open + 1, found - open - 1);
	std::string list   = "\"ChoicesSortOrder\" : \"AlphabeticalAscending\",\r\n" + indent +
	                   text->substr(begin, open + 1 - begin);
	for (size_t i = 0; i < names.size(); i++) {
		list += (i == 0 ? "" : ",") + space + '"' + names[i] + '"';
	}
	text->replace(begin, found + entry.size() - begin, list);
	return true;
}

std::vector<uint8_t> Build(const std::filesystem::path& menu_path) {
	std::vector<uint8_t> menu;
	std::vector<uint8_t> heads;
	if (!ReadPart(menu_path, MenuOffset, MenuSize, MenuHash, &menu) ||
	    !ReadPart(menu_path.parent_path() / HeadsFile, HeadsOffset, HeadsSize, HeadsHash, &heads)) {
		::printf("NHL27HEADS: list of heads not changed: the game files differ (other game version?)\n");
		return {};
	}

	std::string text;
	text.reserve(menu.size() * 2);
	for (size_t at = 0; at < menu.size(); at += PieceHead + PieceSize) {
		const auto size = std::min(PieceSize, menu.size() - at - PieceHead);
		text.append(reinterpret_cast<const char*>(menu.data()) + at + PieceHead, size);
	}
	const size_t length = text.size();

	// The entries have the values the game gives them when a player is created.
	struct Role {
		const char* name;
		int         first_guid; // a range the menu does not use
	};
	constexpr std::array<Role, 2>        Roles   = {{{"Skater", 1300000}, {"Goalie", 1310000}}};
	constexpr std::array<const char*, 2> Genders = {"Male", "Female"}; // column "gender": 0, 1
	constexpr const char* Callback = R"(["UpdateAppearanceSelectablesAndChoicesCallback"])";
	const auto  rows = ReadTable({reinterpret_cast<const char*>(heads.data()), heads.size()});
	std::string entries;
	for (const auto& role: Roles) {
		const std::string pro    = std::string("Pro") + role.name;
		const std::string parent = pro + "HeadAllChoiceParent";
		entries += "\t\t\"" + parent + R"(" : {"Default":{"Bio":{"IsParent":true,"Type":"Choice","ParentIdentifier":"Reload)" +
		           role.name + R"(ModelChoiceParent","Name":"$TXT_HEAD_X","NameLocType":"StringFormattedByOrder","SortGroup":1},)" +
		           R"("Properties":{"ArtType":"appearance_head"},"Rules":{"Callbacks":{"Selected":)" + Callback +
		           R"(,"Focused":)" + Callback + "}}}},\r\n";
		for (size_t gender = 0; gender < Genders.size(); gender++) {
			std::vector<std::string> names;
			for (size_t i = 1; i < rows.size(); i++) {
				// index, identifier, name, filter, assetid, renderassetid, skintone, gender, oldassetid
				const auto& row = rows[i];
				if (row.size() != 9 || row[7] != (gender == 0 ? "0" : "1")) {
					continue;
				}
				const auto value = [](std::string_view v) { return R"({"Value":)" + std::string(v) + "}"; };
				const auto name  = pro + "Head" + Genders[gender] + "All" + std::string(row[1]) + "Choice";
				const auto guid  = role.first_guid + std::atoi(std::string(row[0]).c_str());
				entries += "\t\t\"" + name + R"(" : {"Default":{"Bio":{"ParentIdentifier":")" + parent + R"(","Identifier":")" +
				           name + R"(","GUID":)" + std::to_string(guid) + R"(},"Properties":{"ArtId":)" + std::string(row[4]) +
				           R"(,"Values":[)" + value(row[5]) + "," + value(row[5]) + "," + value(row[6]) + "," +
				           value(row[7]) + "]}}},\r\n";
				names.push_back(name);
			}
			if (!ReplaceList(&text, pro + "StockHead" + Genders[gender] + "ChoiceNoEmpty", names)) {
				::printf("NHL27HEADS: list of heads not changed: the list was not found\n");
				return {};
			}
		}
	}
	constexpr std::string_view Section = "\r\n\t\"Choices\" :\r\n\t{\r\n";
	const auto                 section = text.find(Section);
	if (section == std::string::npos || text.find(Section, section + 1) != std::string::npos) {
		::printf("NHL27HEADS: list of heads not changed: the section was not found\n");
		return {};
	}
	text.insert(section + Section.size(), entries);

	// Back to the old length: leave out indentation, from the start of the text.
	size_t      surplus = text.size() - length;
	std::string result;
	result.reserve(length);
	for (size_t i = 0; i < text.size(); i++) {
		if (surplus != 0 && text[i] == '\t' && i != 0 && (text[i - 1] == '\n')) {
			while (surplus != 0 && i < text.size() && text[i] == '\t') {
				i++;
				surplus--;
			}
			if (i == text.size()) {
				break;
			}
		}
		result += text[i];
	}
	if (result.size() != length) {
		::printf("NHL27HEADS: list of heads not changed: no room\n");
		return {};
	}
	for (size_t at = 0, from = 0; at < menu.size(); at += PieceHead + PieceSize) {
		const auto size = std::min(PieceSize, menu.size() - at - PieceHead);
		std::memcpy(menu.data() + at + PieceHead, result.data() + from, size);
		from += size;
	}
	if (Fnv1a64(menu.data(), menu.size()) != ResultHash) {
		::printf("NHL27HEADS: list of heads not changed: unexpected result\n");
		return {};
	}
	::printf("NHL27HEADS: the player editor of Franchise Mode offers all heads\n");
	return menu;
}

} // namespace

void Enable() {
	g_enabled = true;
}

bool IsMenuFile(const std::filesystem::path& host_path) {
	if (!g_enabled.load(std::memory_order_relaxed) || t_building) {
		return false;
	}
	auto path = PathToGenericString(host_path);
	if (path.size() < MenuFile.size()) {
		return false;
	}
	path.erase(0, path.size() - MenuFile.size());
	std::transform(path.begin(), path.end(), path.begin(),
	               [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
	return path == MenuFile;
}

void PatchRead(const std::filesystem::path& host_path, uint64_t offset, void* data, uint32_t size) {
	if (offset >= MenuOffset + MenuSize || offset + size <= MenuOffset) {
		return;
	}
	std::call_once(g_once, [&host_path] {
		t_building = true;
		g_menu     = Build(host_path);
		t_building = false;
	});
	if (g_menu.empty()) {
		return;
	}
	const auto from = std::max(offset, MenuOffset);
	const auto to   = std::min(offset + size, MenuOffset + MenuSize);
	std::memcpy(static_cast<uint8_t*>(data) + (from - offset), g_menu.data() + (from - MenuOffset), to - from);
}

} // namespace Common::NhlHeadList
