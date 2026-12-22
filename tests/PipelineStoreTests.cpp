// The pipeline store after a start-up that did not finish building (no GPU).
#define XXH_INLINE_ALL
#define FMT_HEADER_ONLY
#include "graphics/host_gpu/renderer/pipeline/pipelineStore.h"

#include <cstdio>
#include <filesystem>
#include <memory>

// The one helper of the store that lives in the emulator's common library.
namespace Common {
bool File::CreateDirectories(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::create_directories(path, error);
    return std::filesystem::is_directory(path, error);
}
} // namespace Common

using Libs::Graphics::PipelineStore;
using Libs::Graphics::StoredPipeline;

static int failures = 0;
#define CHECK(x) ((x) ? void() : (failures++, void(std::printf("FAILED line %d: %s\n", __LINE__, #x))))

static StoredPipeline Record(uint64_t uid) {
	StoredPipeline record;
	record.compute     = true;
	record.program_uid = uid;
	record.input_info.resize(sizeof(Libs::Graphics::ShaderComputeInputInfo));
	return record;
}

int main() {
	const auto directory = std::filesystem::temp_directory_path() / "kyty_pipeline_store_tests";
	const auto path      = directory / "a.pipelines";
	auto       mark      = path;
	mark += ".building";
	std::filesystem::remove(path);
	std::filesystem::remove(mark);
	const auto open = [&](size_t want, bool discarded, uint32_t dropped, int line) {
		auto       store = std::make_unique<PipelineStore>();
		const auto got   = store->Open(path, 1, 2);
		if (got.size() != want || store->Discarded() != discarded || store->Dropped() != dropped || !store->IsOpen()) {
			failures++;
			std::printf("FAILED line %d: %zu records, discarded %d, dropped %u\n", line, got.size(), store->Discarded(), store->Dropped());
		}
		return store;
	};
	const auto fill = [&](PipelineStore& store) {
		for (uint64_t uid = 1; uid <= 100; uid++) {
			store.Append(Record(uid));
		}
	};
	fill(*open(0, false, 0, __LINE__));
	// A start-up that finished.
	{
		auto store = open(100, false, 0, __LINE__);
		store->BeginPrebuild();
		store->BeginRecord(PipelineStore::Identity(Record(5)));
		store->EndRecord(PipelineStore::Identity(Record(5)));
		store->EndPrebuild();
		CHECK(!std::filesystem::exists(mark));
	}
	// The player closed the game while records 7 and 9 were being built.
	{
		auto store = open(100, false, 0, __LINE__);
		store->BeginPrebuild();
		for (const uint64_t uid: {6, 7, 8, 9}) store->BeginRecord(PipelineStore::Identity(Record(uid)));
		for (const uint64_t uid: {6, 8}) store->EndRecord(PipelineStore::Identity(Record(uid)));
	}
	{
		auto store = open(98, false, 2, __LINE__);
		CHECK(store->Append(Record(7))); // the game used it again
		CHECK(!store->Append(Record(6)));
		store->BeginPrebuild();
		store->EndPrebuild();
	}
	// Closed before anything was being built: nothing is lost.
	{
		auto store = open(99, false, 0, __LINE__);
		store->BeginPrebuild();
	}
	// The second and the third unfinished start in a row: then the file starts empty.
	open(99, false, 0, __LINE__)->BeginPrebuild();
	open(99, false, 0, __LINE__)->BeginPrebuild();
	open(0, true, 0, __LINE__);
	// A mark of an older build (empty), and one from before a restart of the PC.
	for (const char* text: {"", "KytyBuilding1:12345:0\n", "KytyBuilding1:"}) {
		fill(*open(0, false, 0, __LINE__));
		auto* file = std::fopen(mark.string().c_str(), "wb");
		std::fputs(text, file);
		std::fclose(file);
		open(0, true, 0, __LINE__);
		CHECK(!std::filesystem::exists(mark));
	}
	std::printf(failures == 0 ? "pipeline store tests: all passed\n" : "pipeline store tests: %d FAILED\n", failures);
	return failures;
}
