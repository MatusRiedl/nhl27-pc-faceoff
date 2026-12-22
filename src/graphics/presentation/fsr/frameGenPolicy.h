#pragma once

// DLSS frame generation (KYTY_DLSSG, v0.30.0, experimental): the decisions, free of Vulkan and
// Streamline so frame_gen_tests can check them. frameGen.cpp feeds them and acts on the result.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string_view>
#include <utility>

namespace Libs::Graphics::FrameGen {

// The production DLLs of Streamline 2.14.16 (bin/x64) that frame generation loads, next to the exe.
// NvLowLatencyVk.dll is left out: sl.common only falls back to it without VK_NV_low_latency2, and
// its licence does not list it as distributable.
inline constexpr std::array<std::string_view, 6> RequiredDlls = {
    "sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "nvngx_dlssg.dll", "sl.reflex.dll", "sl.pcl.dll",
};

enum class Loader : uint8_t { Plain, Streamline };

struct LoaderInputs {
	bool             frame_gen_switch = false; // KYTY_DLSSG=1
	bool             built_with_dlssg = false; // KYTY_ENABLE_DLSSG
	bool             dlss             = false; // KYTY_DLSS=1: the depth / motion tags come with it
	std::string_view missing_dll;              // the first of RequiredDlls not found, empty when all are
};

struct LoaderDecision {
	Loader           loader = Loader::Plain;
	std::string_view reason;
};

// Before the Vulkan instance exists: Streamline's loader or the plain one (SDL's, exactly as
// before). The adapter check comes later (slIsFeatureSupported needs the physical device); a
// failure there keeps the Streamline loader with frame generation off.
[[nodiscard]] constexpr LoaderDecision DecideLoader(const LoaderInputs& in) {
	if (!in.frame_gen_switch) {
		return {Loader::Plain, "off"};
	}
	if (!in.built_with_dlssg) {
		return {Loader::Plain, "not-built"};
	}
	if (!in.dlss) {
		return {Loader::Plain, "needs-KYTY_DLSS=1"};
	}
	if (!in.missing_dll.empty()) {
		return {Loader::Plain, "dll-missing"};
	}
	return {Loader::Streamline, "ok"};
}

// KYTY_DLSSG_FRAMES (1..3, default 1): generated frames per game frame, within what the driver
// reports (DLSSGState::numFramesToGenerateMax; 0 = not reported yet, then 1).
[[nodiscard]] constexpr uint32_t FramesToGenerate(uint32_t requested, uint32_t reported_max) {
	const uint32_t max = reported_max == 0 ? 1u : reported_max;
	return std::clamp(requested == 0 ? 1u : requested, 1u, std::min(max, 3u));
}

// Frame generation allocates and frees its resources when it turns on and off, so never per frame: it
// turns on after on_after eligible game frames in a row and off after off_after ineligible ones. A
// failure reported by Streamline turns it off for the rest of the session.
class ModeGate {
public:
	struct Config {
		uint32_t on_after  = 60;
		uint32_t off_after = 30;
		bool     hold      = false; // KYTY_DLSSG_HOLD=1: Streamline loaded, frame generation never on
	};
	struct Inputs {
		bool tags_ready = false; // the upscale pass gave depth and motion vectors this frame
		bool window_ok  = false; // not minimized, at least DLSSGState::minWidthOrHeight
	};
	struct Step {
		bool             on      = false;
		bool             changed = false;
		std::string_view reason;
	};

	ModeGate() = default;
	explicit ModeGate(Config config): m_config(config) {}

	// Once per present: in play a present is a game frame; a repeat, a blank frame or a frame
	// without the upscale pass is not eligible, so a pause turns the mode off after off_after.
	Step Update(const Inputs& in) {
		if (m_failed) {
			return {false, false, m_fail_reason};
		}
		if (m_config.hold) {
			return {false, false, "hold"};
		}
		const bool eligible = in.tags_ready && in.window_ok;
		std::string_view why = eligible ? "eligible" : (!in.window_ok ? "window" : "no-tags");
		if (eligible) {
			m_ineligible = 0;
			if (!m_on && ++m_eligible >= m_config.on_after) {
				m_on       = true;
				m_eligible = 0;
				return {true, true, why};
			}
		} else {
			m_eligible = 0;
			if (m_on && ++m_ineligible >= m_config.off_after) {
				m_on         = false;
				m_ineligible = 0;
				return {false, true, why};
			}
		}
		return {m_on, false, why};
	}
	// Returns true when this turned the mode off. The first reason is kept. reason must outlive the
	// gate (a literal).
	bool Fail(std::string_view reason) {
		const bool was_on = m_on;
		if (!m_failed) {
			m_fail_reason = reason;
		}
		m_failed = true;
		m_on     = false;
		return was_on;
	}
	[[nodiscard]] bool On() const { return m_on; }
	[[nodiscard]] bool Failed() const { return m_failed; }

private:
	Config           m_config {};
	bool             m_on         = false;
	bool             m_failed     = false;
	uint32_t         m_eligible   = 0;
	uint32_t         m_ineligible = 0;
	std::string_view m_fail_reason;
};

// What one present does. Repeats (pause, overlay refresh, blank frames) and frames without the
// upscale pass get a frame token with null tags, so no frame is generated from stale inputs.
struct PresentPlan {
	bool tag      = false; // depth / motion vectors / constants for this frame
	bool generate = false;
	bool reset    = false; // history broken: camera cut, size change, first frame after turning on
};

[[nodiscard]] constexpr PresentPlan PlanPresent(bool mode_on, bool new_game_frame, bool tags_this_frame,
                                                bool history_broken, bool first_after_on) {
	if (!mode_on || !new_game_frame || !tags_this_frame) {
		return {};
	}
	return {true, true, history_broken || first_after_on};
}

// Which frame index a present carries. Streamline links the tags and constants of a frame to its
// present through the frame token. The upscale pass (GPU thread) picks the index and tags it; the
// flip that follows it in GPU order (FlipQueue::Prepare, GPU thread) binds it to its request id; the
// present of that request takes it. The GPU thread can record frame N before flip N-1 is presented,
// so "the newest tag" would be wrong: the binding goes with the flip. Indices only grow (a second
// upscale pass before a flip gets the next index and the flip takes the newest). Callers hold one
// mutex around these calls (slGetNewFrameToken's thread safety is unclear).
class FrameLedger {
public:
	// The index Tag(started) would give, for tagging before committing (a failed tag commits nothing).
	[[nodiscard]] uint64_t PeekTag(uint64_t started) const { return std::max(started, m_last_tagged + 1); }
	// started: the frame the flip-submit side last started (0 = none yet).
	uint64_t Tag(uint64_t started) {
		m_last_tagged = PeekTag(started);
		m_unbound     = m_last_tagged;
		return m_last_tagged;
	}
	// A flip was prepared in GPU order: it shows the frame tagged since the previous flip, if any.
	void BindFlip(uint64_t request) {
		if (m_unbound == 0 || request == 0) {
			return;
		}
		m_bound.emplace_back(request, m_unbound);
		m_unbound = 0;
		while (m_bound.size() > MaxBound) {
			m_bound.pop_front();
		}
	}
	struct Take {
		uint64_t index     = 0;     // 0: nothing presented with tags yet
		bool     new_frame = false; // false: a repeat, a blank frame or a flip without an upscale pass
	};
	// request: the flip being presented, 0 for a present that is not a flip.
	Take TakeForPresent(uint64_t request) {
		while (!m_bound.empty() && m_bound.front().first < request) {
			m_bound.pop_front(); // flips that were never presented
		}
		if (request != 0 && !m_bound.empty() && m_bound.front().first == request) {
			m_presented = m_bound.front().second;
			m_bound.pop_front();
			return {m_presented, true};
		}
		return {m_presented, false};
	}
	[[nodiscard]] uint64_t LastTagged() const { return m_last_tagged; }

private:
	static constexpr size_t MaxBound = 16;

	uint64_t                                     m_last_tagged = 0;
	uint64_t                                     m_unbound     = 0;
	uint64_t                                     m_presented   = 0;
	std::deque<std::pair<uint64_t, uint64_t>>    m_bound; // (request, index) in request order
};

// When a bad Streamline status ends frame generation for the session (DLSS-G guide 14.3): after Limit
// presents of marked frames. A present without the upscale pass (a cut, a menu) has no PresentStart
// marker, so Streamline says eFailReflexNotDetectedAtRuntime for it. That is no failure: the ModeGate
// turns the mode off after its off_after, and on again later. Before 2026-12-22 ten such presents in a
// row ended frame generation until the next start (7 of 17 test games).
class StatusWatch {
public:
	static constexpr uint32_t Limit = 10;

	// Once per present, before it. status_ok is about the present before this one; marked: this present
	// shows a new frame with a token. True: give up.
	bool Update(bool mode_on, bool status_ok, bool marked) {
		const bool judged = m_marked;
		m_marked          = marked;
		if (!mode_on || status_ok) {
			m_bad = 0;
			return false;
		}
		return judged && ++m_bad >= Limit;
	}

private:
	bool     m_marked = false;
	uint32_t m_bad    = 0;
};

// KYTY_DLSSG_DBG_TOGGLE=n (n > 0): blocks of n presents that count as eligible and not, in turn, so one
// run switches frame generation many times through the real gate. Above on_after + off_after.
[[nodiscard]] constexpr bool ToggleAllows(uint64_t present, uint32_t block) {
	return block == 0 || (present / block) % 2 == 0;
}

// When the swapchain is recreated for a switch (KYTY_DLSSG_RECREATE). Streamline's proxy swapchain is
// there from the first create and DLSS-G is never unloaded, so a recreate changes only the present
// mode; a pause or a menu is a plain options call (DLSS-G guide 6.4). One recreate beside a working
// render thread ended in a lost device (RTX 5060 Ti, second switch-on), so as few as possible.
enum class SwitchRecreate : uint8_t {
	Never,   // the default (0): the swapchain has a frame-generation present mode from the start
	FirstOn, // first: at the first switch-on; the present mode stays after it (v0.50 - v0.55)
	Always,  // 1: at each switch on and off (before v0.50)
};

// KYTY_DLSSG_RECREATE. The first switch-on of v0.55 recreated the swapchain beside a working render
// thread and Streamline's create of the feature, also when the present mode stayed the same; a card
// was lost right there (RTX 5060 Ti, 4x). So no recreate for a switch, unless a test asks for one.
[[nodiscard]] constexpr SwitchRecreate SwitchRecreateFor(std::string_view value) {
	if (value == "1") {
		return SwitchRecreate::Always;
	}
	if (value == "first") {
		return SwitchRecreate::FirstOn;
	}
	return SwitchRecreate::Never;
}

// Turning frame generation on and off (present thread). Always: on = recreate in a frame-generation
// present mode, then switch Streamline's mode on; off = switch the mode off (it takes effect at the
// next present), present once, recreate in the requested mode. The others: the options call alone,
// when the live swapchain has the present mode. A recreate for any other reason (resize, out of date,
// minimize) turns it off first and waits `cooldown` presents before turning on again (DLSS-G guide:
// off before window changes).
class ModeSequencer {
public:
	enum class State : uint8_t { Off, WaitRecreateOn, On, WaitPresentOff, WaitRecreateOff };
	struct Output {
		bool set_options      = false; // call slDLSSGSetOptions with options_on
		bool options_on       = false;
		bool request_recreate = false; // recreate the swapchain before presenting
	};

	explicit ModeSequencer(uint32_t cooldown = 30, SwitchRecreate recreate = SwitchRecreate::Always)
	    : m_cooldown(cooldown), m_recreate(recreate) {}

	// Each swapchain creation: the live present mode is one frame generation runs with.
	void SwapchainCreated(bool frame_gen_mode) { m_live_mode = frame_gen_mode; }

	// Before each present.
	Output BeforePresent(bool gate_on) {
		if (m_wait > 0) {
			m_wait--;
		}
		switch (m_state) {
			case State::Off:
				if (gate_on && m_wait == 0) {
					if (OptionsOnly()) {
						m_state = State::On;
						return {true, true, false};
					}
					m_state = State::WaitRecreateOn;
					return {false, false, true};
				}
				return {};
			case State::WaitRecreateOn: return {}; // the recreate is pending
			case State::On:
				if (!gate_on) {
					m_state = m_recreate == SwitchRecreate::Always ? State::WaitPresentOff : State::Off;
					return {true, false, false};
				}
				return {};
			case State::WaitPresentOff: m_state = State::WaitRecreateOff; return {false, false, true};
			case State::WaitRecreateOff: return {};
		}
		return {};
	}
	// After a swapchain recreate this sequencer asked for. Returns the options call to make.
	Output Recreated(bool gate_on) {
		if (m_state == State::WaitRecreateOn) {
			m_was_on = true;
			if (gate_on) {
				m_state = State::On;
				return {true, true, false};
			}
			if (m_recreate != SwitchRecreate::Always) {
				m_state = State::Off; // the present mode stays
				return {};
			}
			m_state = State::WaitRecreateOff; // the gate went off while waiting: back to the plain mode
			return {false, false, true};
		}
		if (m_state == State::WaitRecreateOff) {
			m_state = State::Off;
		}
		return {};
	}
	// Before a recreate for another reason. Returns the options call to make first (mode off).
	Output OutsideRecreate() {
		const bool was_on = m_state == State::On || m_state == State::WaitPresentOff;
		m_state           = State::Off;
		m_wait            = m_cooldown;
		return was_on ? Output {true, false, false} : Output {};
	}
	// The present mode the next swapchain is created with: a frame-generation mode from the moment
	// turning on is decided until turning off is complete (Always), for good after the first switch-on
	// (FirstOn), or from the start (Never).
	[[nodiscard]] bool FrameGenPresentMode() const {
		if (m_recreate == SwitchRecreate::Never || (m_recreate == SwitchRecreate::FirstOn && m_was_on)) {
			return true;
		}
		return m_state == State::WaitRecreateOn || m_state == State::On || m_state == State::WaitPresentOff;
	}
	[[nodiscard]] State Current() const { return m_state; }

private:
	[[nodiscard]] bool OptionsOnly() const {
		return m_live_mode && (m_recreate == SwitchRecreate::Never ||
		                       (m_recreate == SwitchRecreate::FirstOn && m_was_on));
	}

	State          m_state = State::Off;
	uint32_t       m_cooldown;
	SwitchRecreate m_recreate;
	uint32_t       m_wait      = 0;
	bool           m_was_on    = false; // the recreate of the first switch-on is done
	bool           m_live_mode = false;
};

// Frame generation on Vulkan does not run with FIFO (VSync): mailbox when the surface has it,
// otherwise immediate. Returns the requested mode when frame generation is off.
enum class PresentMode : uint8_t { Fifo, FifoRelaxed, Mailbox, Immediate };
[[nodiscard]] constexpr PresentMode PresentModeFor(bool frame_gen_on, PresentMode requested, bool mailbox_supported,
                                                   bool immediate_supported) {
	if (!frame_gen_on || requested == PresentMode::Mailbox || requested == PresentMode::Immediate) {
		return requested;
	}
	if (mailbox_supported) {
		return PresentMode::Mailbox;
	}
	return immediate_supported ? PresentMode::Immediate : requested;
}

} // namespace Libs::Graphics::FrameGen
