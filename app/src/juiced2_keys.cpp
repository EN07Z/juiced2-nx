// juiced2-nx: definitions for CVARs and hooks referenced by engine/renderer code whose game-specific files
// from banjo-nx (audio reverb/SRC, frameHooks, banjo_me_hooks) are not compiled.

#include <rex/audio/downmix.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>

#include <algorithm>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>

#include "profiler/profiler.h"
#include "renut_engine/display_sync.h"
#include "renut_engine/limiter_spin.h"  // port 698

// Port 698 (Street12-NX v0.91.0): see renut_engine/limiter_spin.h.
REXCVAR_DEFINE_BOOL(renut_limiter_spin_hint, false, "Juiced2/Performance",
                    "The frame limiter's last 50 us before a release spin on the CPU's yield hint, not 400 us of kernel yields "
                    "(65,000 syscalls a second at a 30 fps cap). false: as before. Read at start")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(banjo_native_reverb, false, "Juiced2/Not built", "N&B's native XAudio reverb (not in this port)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_native_reverb_verify, false, "Juiced2/Not built", "Verify mode of the above (not in this port)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_native_xaudio_src, false, "Juiced2/Not built", "N&B's native XAudio SRC (not in this port)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_native_xaudio_src_verify, false, "Juiced2/Not built", "Verify mode of the above (not in this port)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(disable_msaa, false, "Juiced2/Graphics",
                    "Not read in this port (N&B's key): msaa_level sets the samples (4, 2 or 1)");

REXCVAR_DEFINE_STRING(frame_cap, "30", "Juiced2/Performance",
                      "Frame rate cap: 30 (default), Game (the game's own presentation interval), "
                      "Off (no cap: up to the display's refresh) or a number of frames a second")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

static std::atomic<int> g_game_interval_fps{0};
void renutSetPresentationInterval(uint32_t interval) {
  const int fps = interval == 2 ? 30 : interval == 4 ? 20 : interval == 8 ? 15 : 0;
  static std::atomic<bool> logged{false};
  if (g_game_interval_fps.exchange(fps, std::memory_order_relaxed) != fps || fps ||
      !logged.exchange(true, std::memory_order_relaxed))
    REXLOG_INFO("[renut] the game's presentation interval {:08X}: frame_cap \"Game\" paces {}", interval,
                fps ? std::to_string(fps) + " frames a second" : std::string("as \"Off\" (the display's refresh)"));
}
namespace {
int FrameCapSetting() {
  const std::string &v = REXCVAR_GET(frame_cap);
  if (v == "Game" || v == "game")
    return -1;
  return v.empty() || v == "Off" ? 0 : std::atoi(v.c_str());
}
}  // namespace

static std::atomic<int> g_frame_cap_live{-1};
void BlurSetFrameCapLive(int fps) {
  g_frame_cap_live.store(fps == -2 ? -2 : fps < 0 ? 0 : fps, std::memory_order_relaxed);
}
int BlurFrameCapNow() {
  const int live = g_frame_cap_live.load(std::memory_order_relaxed);
  if (live >= 0)
    return live;
  const int setting = live == -2 ? -1 : FrameCapSetting();
  return setting < 0 ? g_game_interval_fps.load(std::memory_order_relaxed) : setting;
}

// Port 742 (blacklight_reswitch; renut_lsfg_low_latency): the rate LSFG holds the game to (30, 25 or 20; 0: none).
std::atomic<int> g_renut_lsfg_hold_fps{0};

void renutFrameLimit() {
  using clock = std::chrono::steady_clock;
  static const int configured = FrameCapSetting();
  const int live = g_frame_cap_live.load(std::memory_order_relaxed);
  int fps = live >= 0 ? live
            : (live == -2 || configured < 0) ? g_game_interval_fps.load(std::memory_order_relaxed)
                                             : configured;
  if (const int held = g_renut_lsfg_hold_fps.load(std::memory_order_relaxed); held > 0 && (fps <= 0 || fps > held))
    fps = held;
  if (fps <= 0) {
    static const bool pacing = banjo::display_sync::FramePacingOn();
    if (pacing)
      banjo::display_sync::WaitForFrameStart();
    return;
  }
  static const bool drain = banjo::display_sync::QueueDrainOn();
  const bool hold = drain && banjo::display_sync::TakeHold();
  constexpr uint64_t kRefreshNs = 16'666'667ull;
  banjo::display_sync::Start();
  static clock::time_point next = clock::now();
  static uint64_t previous_release = 0;
  const clock::time_point wait_start = clock::now();
  clock::time_point now = wait_start;
  const auto frame = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / fps));
  const bool spin_hint = renut::limiter::SpinHintOn();  // port 698
  const auto kTail = renut::limiter::Tail(spin_hint);
  const auto wait_until = [&](clock::time_point target) {
    for (;;) {
      now = clock::now();
      if (now >= target)
        break;
      if (target - now > kTail)
        std::this_thread::sleep_for(target - now - kTail);
      else
        renut::limiter::SpinPause(spin_hint);
    }
  };
  bool anchored = false;
  uint64_t release = banjo::display_sync::NextRelease(
      uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count()), previous_release,
      uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(frame).count()), &anchored);
  if (release && hold)
    release += kRefreshNs;
  if (release) {
    previous_release = release;
    next = clock::time_point(std::chrono::duration_cast<clock::duration>(std::chrono::nanoseconds(release)));
    wait_until(next);
    banjo::display_sync::NoteRelease(release, anchored);
  } else {
    previous_release = 0;
    next += frame;
    if (next <= now)
      next = now;
    else
      wait_until(next);
  }
  banjo::profiler::RecordLimiterWait(std::chrono::duration<double, std::milli>(clock::now() - wait_start).count());
}

REXCVAR_DEFINE_BOOL(banjo_d3d_api_clear, false, "Juiced2/Not built", "banjo-nx's PM4 renderer: Clear markers (not in this port)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_d3d_api_resolve, false, "Juiced2/Not built", "banjo-nx's PM4 renderer: Resolve markers (not in this port)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_d3d_native_draw_indexed, false, "Juiced2/Not built", "banjo-nx's PM4 renderer: native DrawIndexed (not in this port)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_d3d_native_draw_vertices, false, "Juiced2/Not built", "banjo-nx's PM4 renderer: native DrawVertices (not in this port)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

std::atomic<uint64_t> g_banjo_game_frames{0};

REXCVAR_DEFINE_DOUBLE(juiced2_audio_center_gain, 1.35, "Juiced2/Audio",
                      "5.1-to-stereo fold weight for the Center channel (where Juiced 2 routes 100% of NPC speech "
                      "via sub_82380808; ITU default 0.7071 attenuates dialogue by -7.7 dB on Switch)")
    .range(0.5, 2.5)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_DOUBLE(juiced2_audio_fold_scale, 0.0, "Juiced2/Audio",
                      "5.1-to-stereo fold global scale (0.0 = platform default: 0.5858 on Switch paired with "
                      "audio_output_gain + soft limiter, 1.0 on PC)")
    .range(0.0, 2.0)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

void ApplyJuiced2AudioMix() {
  const float center = static_cast<float>(std::clamp(REXCVAR_GET(juiced2_audio_center_gain), 0.5, 2.5));
  const double cfg_scale = REXCVAR_GET(juiced2_audio_fold_scale);
#if REX_PLATFORM_SWITCH
  const float scale = cfg_scale > 0.0 ? static_cast<float>(std::clamp(cfg_scale, 0.1, 2.0)) : 0.58578644f;
#else
  const float scale = cfg_scale > 0.0 ? static_cast<float>(std::clamp(cfg_scale, 0.1, 2.0)) : 1.0f;
#endif
  rex::audio::StereoFold fold;
  fold.center = center;
  fold.surround = 0.70710678f;
  fold.lfe = 0.0f;
  fold.scale = scale;
  rex::audio::SetStereoFold(fold);
  REXLOG_INFO("[audio] Juiced2 StereoFold applied: center={:.3f} surround={:.3f} lfe={:.3f} scale={:.4f}",
              fold.center, fold.surround, fold.lfe, fold.scale);
}

void RenutSaveConfig() {}
