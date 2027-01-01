#include "common/profiler.h"
#include "common/emulatorConfig.h"

#include "common/assert.h"
#include "common/experiments.h"
#include "common/threads.h"
#include "common/debugCounters.h"
#include "common/spscQueue.h"

#include <algorithm>
#include <array>
#include <cpuid.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

namespace Config {

static std::unique_ptr<ConfigOptions> g_config;

void Initialize() {
	EXIT_IF(g_config != nullptr);

	g_config = std::make_unique<ConfigOptions>();
}

void Shutdown() {
	Common::DebugCounters::SetEnabled(false);
	g_config.reset();
}

void Load(const ConfigOptions& cfg) {
	EXIT_IF(g_config == nullptr);
	EXIT_IF(cfg.user_name.empty() || cfg.user_name.size() > MAX_USER_NAME_LENGTH);
	EXIT_IF(!IsConfiguredUserIdValid(cfg.user_id));
	EXIT_IF(cfg.controller_speaker_volume > 100 || cfg.controller_vibration_intensity > 100);
	EXIT_IF(cfg.keyboard_player > static_cast<uint32_t>(MAX_PLAYERS));

	*g_config = cfg;
	Common::DebugCounters::SetEnabled(cfg.perf_overlay_enabled);
}

uint32_t GetScreenWidth() {
	return g_config->screen_width;
}

uint32_t GetScreenHeight() {
	return g_config->screen_height;
}

const std::string& GetUserName() {
	return g_config->user_name;
}

int32_t GetUserId() {
	return g_config->user_id;
}

const std::string& GetAudioInputDevice() {
	return g_config->audio_input_device;
}

const std::optional<ControllerColor>& GetControllerColor() {
	return g_config->controller_color;
}

uint32_t GetControllerSpeakerVolume() {
	return g_config->controller_speaker_volume;
}

uint32_t GetControllerVibrationIntensity() {
	return g_config->controller_vibration_intensity;
}

uint32_t GetKeyboardPlayer() {
	return g_config->keyboard_player;
}

int32_t GetPlayerUserId(int player) {
	return g_config->user_id + player * PLAYER_USER_ID_STEP;
}

int GetPlayerFromUserId(int32_t user_id) {
	for (int player = 0; player < MAX_PLAYERS; player++) {
		if (user_id == GetPlayerUserId(player)) {
			return player;
		}
	}
	return -1;
}

bool IsGuestUserId(int32_t user_id) {
	return GetPlayerFromUserId(user_id) > 0;
}

PresentMode GetPresentMode() {
	return g_config->present_mode;
}

int32_t GetGpuIndex() {
	return g_config->gpu_index;
}

bool FullscreenEnabled() {
	return g_config->fullscreen_enabled;
}

bool HdrEnabled() {
	return g_config->hdr_enabled;
}

bool HideCursorEnabled() {
	return g_config->hide_cursor_enabled;
}

bool VrEnabled() {
	return g_config->vr_enabled;
}

bool AmdCpuEnabled() {
	return g_config->amd_cpu_enabled;
}

uint32_t GetVblankFrequency() {
	// Benchmarking: KYTY_VBLANK_HZ overrides the configured rate (a paused NHL 27 match renders every
	// second vblank, so 100 lifts its 30 fps cap above what the emulator reaches).
	static const uint32_t forced = [] {
		const char* value = std::getenv("KYTY_VBLANK_HZ");
		return value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
	}();
	return std::clamp(forced != 0 ? forced : g_config->vblank_frequency, 30u, 360u);
}

uint32_t GetConsoleLanguage() {
	return g_config->console_language;
}

bool VulkanValidationEnabled() {
	return g_config->vulkan_validation_enabled;
}

bool PreGenEnabled() {
	return g_config->pre_gen_enabled;
}

bool IsNetworkConnected() {
	return g_config->network_connected;
}

bool ShaderValidationEnabled() {
	return g_config->shader_validation_enabled;
}

ShaderOptimizationType GetShaderOptimizationType() {
	return g_config->shader_optimization_type;
}

LogDirection GetShaderLogDirection() {
	return g_config->shader_log_direction;
}

std::filesystem::path GetShaderLogFolder() {
	return g_config->shader_log_folder;
}

bool CommandBufferDumpEnabled() {
	return g_config->command_buffer_dump_enabled;
}

std::filesystem::path GetCommandBufferDumpFolder() {
	return g_config->command_buffer_dump_folder;
}

bool GraphicsDebugDumpEnabled() {
	return g_config->graphics_debug_dump_enabled;
}

LogDirection GetPrintfDirection() {
	return g_config->printf_direction;
}

std::filesystem::path GetPrintfOutputFile() {
	return g_config->printf_output_file;
}

bool ProfilerEnabled() {
	return g_config->profiler_enabled;
}

bool SpirvDebugPrintfEnabled() {
	return g_config->spirv_debug_printf_enabled;
}

bool GpuAssistedValidationEnabled() {
	return g_config->gpu_assisted_validation_enabled && g_config->vulkan_validation_enabled;
}

bool RenderDocEnabled() {
	return g_config->renderdoc_enabled;
}

bool ReadbackLinearImagesEnabled() {
	return g_config->readback_linear_images;
}

bool ReadbackTiledImagesEnabled() {
	return g_config->readback_tiled_images;
}

bool SyncRawImageBuffersEnabled() {
	return g_config->sync_raw_image_buffers;
}

bool TessellationEnabled() {
	return g_config->tessellation_enabled;
}

bool TrophyEnabled() {
	return g_config->trophy_enabled;
}

uint32_t GetTrophyDurationSeconds() {
	return std::clamp(g_config->trophy_duration_seconds, 5u, 10u);
}

bool PlayGoHackEnabled() {
	return g_config->playgo_hack_enabled;
}

bool SkipNoticeScreen() {
	return g_config->skip_notice_screen;
}

uint32_t ParseGpuPipelineStages(const char* value) {
	char*      end    = nullptr;
	const auto parsed = std::strtoul(value, &end, 0);
	if (end == value || *end != '\0') {
		EXIT("invalid GPU pipeline stages: %s\n", value);
	}
	return parsed == 1 ? GPU_PIPELINE_ALL : static_cast<uint32_t>(parsed) & GPU_PIPELINE_ALL;
}

static const std::array<int, 7>& GpuStageCpus();

int GpuStageCpu(GpuStageThread stage) {
	return GpuStageCpus()[static_cast<uint32_t>(stage)];
}

void ConfigureGpuStageThread(GpuStageThread stage) {
	// KYTY_PERF_SAMPLE=1: sample this GPU stage thread (NHL27SAMPLE lines).
	static constexpr const char* stage_names[] = {"cp", "exec", "record", "resolve", "hostcopy", "dispres", "drawres"};
	Common::Sampler::RegisterCurrentThread(stage_names[static_cast<uint32_t>(stage) % 7u]);
	const auto& cpus = GpuStageCpus();
	static const bool high_priority = [] {
		const char* value = std::getenv("KYTY_GPU_THREAD_PRIORITY");
		return value == nullptr || std::string_view(value) != "0";
	}();
	if (high_priority) {
		Common::Thread::RaiseCurrentPriority();
	}
	// Where a stage may run (KYTY_GPU_THREAD_PIN):
	// core:  (default) the CPUs of one physical core. A stage leaves a CPU that another program holds, and no stage comes to the
	//        core of another one.
	// hard:  one CPU, as every build before v0.50. A thread of a higher priority on that CPU stopped the whole pipeline: frames
	//        of 50 ms.
	// ideal: any CPU, its own is a wish. On 6 cores the stages then share cores with other threads (51 fps, not 60), and they can
	//        come to the slow cores of a hybrid CPU or to a core with another L3.
	// The stages must never share CPUs: with the same few CPUs for all of them they blocked each other (13 fps).
	static const std::string_view pin = [] {
		const char* value = std::getenv("KYTY_GPU_THREAD_PIN");
		return std::string_view(value == nullptr ? "core" : value);
	}();
	const auto cpu     = cpus[static_cast<uint32_t>(stage)];
	uint64_t   allowed = 0;
	if (cpu >= 0 && cpu < 64 && pin != "ideal") {
		allowed = (uint64_t {1} << static_cast<uint32_t>(cpu)) | (pin == "core" ? Common::Thread::GetCpuTopology().core_mask[cpu] : 0);
	}
	Common::Thread::PinCurrent(cpu, allowed);
	// For profilers that sample one thread (KytyPS5-tools/prof-stage.sh): which OS thread runs
	// which stage.
	static constexpr const char* Names[] = {"command-processor", "execution", "recording", "resolve",
	                                        "host-copy", "dispatch-resolve", "draw-resolve"};
	Profiler::SetThreadName(Names[static_cast<uint32_t>(stage)]);
	std::printf("NHL27STAGE: %s tid=%s cpu=%d pin=%.*s\n", Names[static_cast<uint32_t>(stage)],
	            Common::Thread::GetThreadId().c_str(), cpu, static_cast<int>(pin.size()), pin.data());
	std::fflush(stdout);
}

// Host CPU for crash reports: vendor, model string and SSE4a (Intel has none, so the guest's SSE4a
// instructions trap to the emulator there). Diagnostics only; kept out of the caller's profile.
[[gnu::noinline]] static std::string HostCpuDescription() {
	unsigned int regs[4] {};
	char         vendor[13] {};
	__get_cpuid(0, &regs[0], &regs[1], &regs[2], &regs[3]);
	std::memcpy(vendor, &regs[1], 4);
	std::memcpy(vendor + 4, &regs[3], 4);
	std::memcpy(vendor + 8, &regs[2], 4);
	char brand[49] {};
	bool sse4a = false;
	const unsigned int max_extended = __get_cpuid_max(0x80000000u, nullptr);
	if (max_extended >= 0x80000001u) {
		__get_cpuid(0x80000001u, &regs[0], &regs[1], &regs[2], &regs[3]);
		sse4a = (regs[2] & (1u << 6u)) != 0;
	}
	if (max_extended >= 0x80000004u) {
		for (unsigned int leaf = 0; leaf < 3; leaf++) {
			__get_cpuid(0x80000002u + leaf, &regs[0], &regs[1], &regs[2], &regs[3]);
			std::memcpy(brand + leaf * 16, regs, 16);
		}
	}
	std::string_view model(brand);
	while (!model.empty() && model.front() == ' ') {
		model.remove_prefix(1);
	}
	while (!model.empty() && model.back() == ' ') {
		model.remove_suffix(1);
	}
	return std::string("; host ") + vendor + " \"" + std::string(model) + "\" sse4a=" + (sse4a ? "yes" : "no");
}

static const std::array<int, 7>& GpuStageCpus() {
	// Five physical cores of the first CCD of a Ryzen 9 5900X (SMT siblings are adjacent), away
	// from core 0: the stages share its L3.
	// The dispatch resolver (experiment DispatchResolver) on a sixth core, the second draw resolver
	// (experiment DrawResolver) on a seventh.
	// The picks are physical fast cores 2, 3, 4, 5, 1, 6 and 7 (first logical CPU of each), so
	// a uniform CPU with adjacent SMT siblings keeps {4, 6, 8, 10, 2, 12, 14}; a stage whose
	// core is missing (fewer fast cores) or is an E-core stays unpinned; and CPUs without SMT get
	// real cores instead of pins that failed.
	static const std::array<int, 7> cpus = [] {
		std::array<int, 7> result {4, 6, 8, 10, 2, 12, 14};
		const auto&        topology = Common::Thread::GetCpuTopology();
		if (topology.valid) {
			static constexpr std::array<uint32_t, 7> FastCore {2, 3, 4, 5, 1, 6, 7};
			for (size_t stage = 0; stage < result.size(); stage++) {
				result[stage] = FastCore[stage] < topology.fast_cores ? topology.fast_core_first[FastCore[stage]] : -1;
			}
		}
		const char* value = std::getenv("KYTY_GPU_THREAD_CPUS");
		std::printf("NHL27CPU: %u logical CPUs, %u cores, %u fast%s%s; stage wait %u us; stage CPUs %d,%d,%d,%d,%d,%d,%d%s%s\n",
		            topology.logical, topology.cores, topology.fast_cores, topology.hybrid ? " (hybrid)" : "",
		            topology.valid ? "" : " (topology unknown)",
		            static_cast<unsigned>(Common::SpinBudget().count() / 1000), result[0], result[1], result[2], result[3],
		            result[4], result[5], result[6], value != nullptr ? " (KYTY_GPU_THREAD_CPUS overrides)" : "",
		            HostCpuDescription().c_str());
		std::fflush(stdout);
		if (value == nullptr) {
			return result;
		}
		if (std::string_view(value) == "off") {
			return std::array<int, 7> {-1, -1, -1, -1, -1, -1, -1};
		}
		// Stages without a listed CPU keep their default.
		for (auto& cpu: result) {
			if (*value == '\0') {
				break;
			}
			char* end = nullptr;
			cpu       = static_cast<int>(std::strtol(value, &end, 10));
			if (end == value) {
				EXIT("invalid KYTY_GPU_THREAD_CPUS: %s\n", std::getenv("KYTY_GPU_THREAD_CPUS"));
			}
			value = *end == ',' ? end + 1 : end;
		}
		return result;
	}();
	return cpus;
}

uint32_t GpuPipelineStages() {
	if (const char* value = std::getenv("KYTY_GPU_PIPELINE"); value != nullptr) {
		return ParseGpuPipelineStages(value);
	}
	// Tools and tests that do not load a configuration run the GPU inline.
	return g_config != nullptr ? g_config->gpu_pipeline_stages : 0;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
bool RedZoneProtectionEnabled() {
	return g_config->red_zone_protection_enabled;
}
#endif

const Keymap& GetKeymap() {
	return g_config->keymap;
}

const std::vector<std::string>& GetGuestArguments() {
	return g_config->guest_arguments;
}

} // namespace Config
