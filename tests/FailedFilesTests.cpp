// Tests for the list of game files that failed (common/failedFiles.h) and for the empty indirect SH entry rule (pm4.h).

#include "common/failedFiles.h"
#include "graphics/guest_gpu/pm4.h"

#include <cstdio>
#include <string>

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

	std::printf(g_failed == 0 ? "failed_files_tests: all passed\n" : "failed_files_tests: %d failed\n", g_failed);
	return g_failed == 0 ? 0 : 1;
}
