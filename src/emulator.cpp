#include "emulator.h"
#include "libs/crosscreaseDiscord.h"

#include "common/abi.h"
#include "common/assert.h"
#include "common/crashReport.h"
#include "common/emulatorConfig.h"
#include "common/failedFiles.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/pakOverlay.h"
#include "common/processExit.h"
#include "common/profiler.h"
#include "common/runtimeFlags.h"
#include "common/singleton.h"
#include "common/startClock.h"
#include "common/stringUtils.h"
#include "common/subsystems.h"
#include "common/systemInfo.h"
#include "common/threads.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/window.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "kytyGitVersion.h"
#include "libs/agc.h"
#include "libs/audio.h"
#include "libs/controller.h"
#include "libs/crosscreaseOnline.h"
#include "libs/rosterDescription.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "libs/network.h"
#include "loader/additionalContent.h"
#include "loader/gameFiles.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"
#include "loader/timer.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

namespace Libs::Graphics {
void NvxSelfTest(const char* where);
} // namespace Libs::Graphics

namespace Emulator {

static void PrintSystemInfo() {
	const Common::SystemInfo info = Common::GetSystemInfo();

#if defined(__APPLE__)
	static constexpr auto platform_name = "macOS";
#elif KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	static constexpr auto platform_name = "Windows";
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	static constexpr auto platform_name = "Linux";
#else
	static constexpr auto platform_name = "Unknown";
#endif

	LOGF("Build\n"
	     "  version: %s\n\n"
	     "Host\n"
	     "  os:      %s\n"
	     "  cpu:     %s\n"
	     "  threads: %u\n\n",
	     KYTY_BUILD_LABEL, platform_name, info.ProcessorName.c_str(),
	     std::thread::hardware_concurrency());
}

static void KytyClose() {
	auto* rt = Common::Singleton<Loader::RuntimeLinker>::Instance();

	rt->Clear();

	LOGF("done!\n");

	Common::Subsystems::EmergencyShutdownActive();
}

static void MountOrCreateDir(const std::filesystem::path& dir, const std::string& point) {
	if (!Common::File::IsDirectoryExisting(dir)) {
		Common::File::CreateDirectories(dir);
	}

	// The emulator keeps the game's downloads and temporary files in folders of its own, next to where it runs.
	// It used to end here with "Not implemented" (crash report 241), which told the player nothing. The folder
	// is named as given (relative, no personal path); the number is the system's own error for a second try.
	if (!Common::File::IsDirectoryExisting(dir)) {
		std::error_code error;
		std::filesystem::create_directories(dir, error);
		if (!Common::File::IsDirectoryExisting(dir)) {
			EXIT("The emulator could not create its folder \"%s\" (the game's %s) in the folder it runs from "
			     "(system error %d).\n"
			     "That folder is write-protected, the disk is full, a file with that name is in the way, or security "
			     "software blocks it (for example Windows \"Controlled folder access\").\n"
			     "Move the emulator to a folder you can write to, for example in Documents or on another drive, or "
			     "allow it in the security software, and start again.\n",
			     Common::PathToGenericString(dir).c_str(), point.c_str(), error.value());
		}
	}

	Libs::LibKernel::FileSystem::Mount(dir, point);
	auto dir_text = Common::PathToString(dir);
	LOGF("Mounted %s -> %s\n", point.c_str(), dir_text.c_str());
}

static void MountSandboxDirs() {
	std::string title_id;
	if (!Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id) || title_id.empty()) {
		title_id = "UNKNOWN";
	}

	MountOrCreateDir("_DownloadData/" + title_id, "/download0");
	MountOrCreateDir("_TempData/" + title_id, "/temp0");
	MountOrCreateDir("_TempData/" + title_id, "/temp");
}

static void Init(const Config::ConfigOptions& cfg, const std::filesystem::path& param_json,
                 Common::Subsystems& subsystems) {
	EXIT_IF(!Common::Thread::IsMainThread());

	subsystems.Initialize<Config::Lifecycle>();
	Config::Load(cfg);
	subsystems.Initialize<Log::Lifecycle>();

	if (Common::File::IsFileExisting(param_json)) {
		Loader::SystemContentLoadParamSfo(param_json);
		if (const auto flexible_memory_size = Loader::SystemContentGetFlexibleMemorySize();
		    flexible_memory_size != 0) {
			Libs::LibKernel::Memory::SetFlexibleMemorySize(flexible_memory_size);
		}
	} else {
		Common::FailedFiles::Record("start", "sce_sys/param.json", Libs::LibKernel::KERNEL_ERROR_ENOENT);
	}
	if (cfg.splash_enabled) {
		Libs::Graphics::InitializeSplashScreen(param_json.parent_path());
	}

	// Initialization order is explicit; destruction is automatic and reversed.
	subsystems.Initialize<Loader::Timer::Lifecycle>();
	subsystems.Initialize<Libs::LibKernel::PthreadLifecycle>();
	subsystems.Initialize<Profiler::Lifecycle>();
	subsystems.Initialize<Libs::Network::Lifecycle>();
	::Libs::Graphics::NvxSelfTest("T2_premem");
	subsystems.Initialize<Libs::LibKernel::Memory::Lifecycle>();
	::Libs::Graphics::NvxSelfTest("T3_mem");
	subsystems.Initialize<Libs::LibKernel::FileSystem::Lifecycle>();
	subsystems.Initialize<Libs::Controller::Lifecycle>();
	subsystems.Initialize<Libs::Audio::Lifecycle>();
	Common::StartMark("graphics init begin");
	subsystems.Initialize<Libs::Graphics::Lifecycle>();
	Common::StartMark("graphics init end");
}

static void LoadElf(const std::filesystem::path& elf, bool dbg_print_reloc = false,
                    const std::filesystem::path& save_name = {}) {
	auto* rt = Common::Singleton<Loader::RuntimeLinker>::Instance();

	auto* program = rt->LoadProgram(
	    Libs::LibKernel::FileSystem::GetRealFilename(Common::PathToGenericString(elf)));

	if (dbg_print_reloc) {
		program->dbg_print_reloc = true;
	}

	if (!save_name.empty()) {
		rt->SaveProgram(program, Libs::LibKernel::FileSystem::GetRealFilename(
		                             Common::PathToGenericString(save_name)));
	}
}

// KYTY_PREPARE_SHADERS=1: builds the stored shaders and pipelines, saves the driver's cache and ends. No game code is
// loaded or run. Faceoff's "Prepare shaders" fills the stores before (from the player's own game files).
static bool PrepareShadersOnly() {
	static const bool only = [] {
		const char* value = std::getenv("KYTY_PREPARE_SHADERS");
		return value != nullptr && value[0] == '1';
	}();
	return only;
}

static void PrepareShaders() {
	Common::StartStage().store("preparing shaders");
	if (const auto& wait = Common::ShaderStartupWait(); wait) {
		wait("prepare shaders only");
	}
	std::printf("NHL27PREPARE: done\n");
	std::fflush(stdout);
	// The window's thread saves the cache and ends the process.
	Libs::Graphics::WindowClose();
	for (;;) {
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
}

// The game's load, then the wait for the shader start-up.
static void LoadGame(const std::filesystem::path& elf) {
	Common::StartStage().store("preparing the game's code");
	Common::StartMark("game load begin");
	LoadElf(elf);
	Common::StartMark("game load end");
	// The shader start-up ran beside the load; the game runs when it has ended. A long start-up
	// (cold driver cache after a driver update) is then a wait before the game's first picture,
	// not a stop after it (the freeze watchdog counted that as a freeze: NHL27STALL, 2026-12-13).
	// KYTY_SHADER_STARTUP_GATE=request (test): no wait here; the game's first shader request waits.
	if (const char* gate = std::getenv("KYTY_SHADER_STARTUP_GATE"); gate == nullptr || gate[0] != 'r') {
		if (const auto& wait = Common::ShaderStartupWait(); wait) {
			Common::StartStage().store("preparing shaders");
			wait("game load end, shaders ready");
		}
	}
	Common::StartStage().store(nullptr);
	::Libs::Graphics::NvxSelfTest("T4_elf");
}

struct GameStart {
	std::filesystem::path elf;
	std::vector<std::filesystem::path> patches;
	std::string           title_id;
	bool                  load_here = false;
};

// The load and the wait run on the game's thread, not on the window's: they take 15 to 80 s on players' PCs
// (crash reports 216, 219, 220, 224, 236), and a window whose thread handles no messages for 5 s is marked
// "Not responding" by Windows, which then offers to close the program. The window's thread now handles its
// messages from the start, and the title says what the start is doing.
// KYTY_START_LOAD_THREAD=window: the load and the wait on the window's thread, as before.
static void Execute(const std::filesystem::path&              elf,
                    const std::vector<std::filesystem::path>& game_patches,
                    const std::string&                        title_id) {
	const char* where = std::getenv("KYTY_START_LOAD_THREAD");
	GameStart   start {elf, game_patches, title_id, where == nullptr || where[0] != 'w'};
	std::printf("NHL27STARTUP: the game loads on %s thread\n", start.load_here ? "its own" : "the window's");
	std::fflush(stdout);
	if (!start.load_here && !PrepareShadersOnly()) {
		LoadGame(start.elf);
	}
	Common::Thread guest_thread(
	    [](void* param) {
		    const auto* start = static_cast<const GameStart*>(param);
		    if (PrepareShadersOnly()) {
			    PrepareShaders();
		    }
		    if (start->load_here) {
			    LoadGame(start->elf);
		    }
		    auto* rt = Common::Singleton<Loader::RuntimeLinker>::Instance();
		    auto discord = CrossCrease::StartDiscord(start->title_id);
		    rt->Execute(start->patches);
	    },
	    &start);
	Libs::Graphics::WindowRun();
	Common::CrashReport::NoteClosing();
	if (Common::TerminateOnExit()) {
		// quick_exit ends in ExitProcess too: Streamline's DLL detach would crash (processExit.h). DbgExit runs the
		// same emergency flush as the at_quick_exit handler, then TerminateProcess.
		Common::DbgExit(0);
	}
	std::quick_exit(0);
}

// A game folder that lacks one of its main files: say which, instead of a crash or a quiet end some seconds later.
// It is no crash, so no crash report is sent. KYTY_GAME_FILE_CHECK=0 starts the game anyway.
static void CheckGameFiles(const std::string& title_id) {
	const char* setting = std::getenv("KYTY_GAME_FILE_CHECK");
	// Without sce_sys/param.json there is no title ID. An unfinished copy often lacks that file too, and 13 reports of
	// v0.72.1 came from such folders because the check did not run for them.
	if ((title_id != "PPSA34063" && !title_id.empty()) || (setting != nullptr && setting[0] == '0')) {
		return;
	}
	const auto missing = Loader::MissingGameFiles([](std::string_view path) {
		// An empty file, or one that another program keeps locked, ends the game in the same way as a missing one.
		const auto   name = Libs::LibKernel::FileSystem::GetRealFilename("/app0/" + std::string(path));
		Common::File file;
		return Common::File::IsFileExisting(name) && file.Open(name, Common::File::Mode::Read) && file.Size() != 0;
	});
	if (missing.empty()) {
		return;
	}
	std::string text = "--- Error ---\nThe game folder is not complete. These files are missing, empty or locked by another program:\n";
	if (title_id.empty()) {
		text += "  sce_sys/param.json\n"; // alone it is no reason to stop
	}
	for (const auto path: missing) {
		text += fmt::format("  {}\n", path);
	}
	text += "The game cannot start without them. The copy of the game was not finished, or files were left out or "
	        "removed later.\n"
	        "Copy the whole game folder again from your own dump, with all its folders, and start again.\n";
	Common::CrashReport::NoteSetupProblem();
	Log::WriteFatal(text);
	Common::DbgExit(321);
}

void Run(const RunOptions& options) {
	(void)Common::StartClockMs();
	if (options.app0_dir.empty()) {
		EXIT("app0 directory is required\n");
	}

	if (options.elf.empty()) {
		EXIT("ELF is required\n");
	}

	const auto         param_json = options.app0_dir / "sce_sys" / "param.json";
	Common::Subsystems subsystems(true);
	Init(options.config, param_json, subsystems);

	// Publish the initial runtime flag snapshot before anything reads it, so a
	// control file can drive flags from the first frame. See common/runtimeFlags.h.
	Common::RuntimeFlags::Refresh(true);

	PrintSystemInfo();
	std::string title_id;
	Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id);
	if (title_id.empty()) {
		std::string content_id;
		if (Loader::SystemContentParamSfoGetString("CONTENT_ID", &content_id) &&
		    content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_') {
			title_id = content_id.substr(7, 9);
		}
	}
	if (!title_id.empty()) {
		Log::WriteToConsoleAndLog(fmt::format("Title ID: {}\n", title_id));
	}

	int ok = atexit(KytyClose);
	EXIT_NOT_IMPLEMENTED(ok != 0);

	// Guest threads are still running, so skip KytyClose() and only flush emergency state.
	ok = at_quick_exit(Common::Subsystems::EmergencyShutdownActive);
	EXIT_NOT_IMPLEMENTED(ok != 0);

	// A game folder stored as an AMPRZPK1 pak set (ampr_zstd.index + .pak files): serve its files from the paks.
	Common::PakOverlay::Init(options.app0_dir);
	Libs::LibKernel::FileSystem::Mount(options.app0_dir, "/app0");
	Libs::LibKernel::FileSystem::Mount(options.app0_dir, "/hostapp");

	CheckGameFiles(title_id);
	std::string game_version;
	Loader::SystemContentParamSfoGetString("APP_VER", &game_version);
	Libs::RosterDescription::draft.Enable(title_id == "PPSA34063" && game_version == "01.003.001" &&
	                                     Libs::CrossCreaseOnline::Enabled());

	MountSandboxDirs();

	Loader::AddContentLoad(options.addcont_dir, title_id);
	auto* rt = Common::Singleton<Loader::RuntimeLinker>::Instance();
	Libs::InitAll(rt->Symbols());

	Execute(options.elf, options.game_patches, title_id);
}

} // namespace Emulator
