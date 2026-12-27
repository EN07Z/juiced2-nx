// juiced2-nx: Host synchronization hooks replacing tight guest busy-wait spin-loops.
//
// In Juiced 2, Main Thread (sub_822AD3C0) and Render Thread (sub_822AD2B8) synchronize each frame
// through a 2-thread 4-state rendezvous barrier on guest words 0x82583804 and 0x82583800:
//   v = InterlockedIncrement(barrier)
//   if (v == 1) { while (*barrier != 3) { drain_queue(); } *barrier = 0; }
//   else if (v == 2) { InterlockedIncrement(barrier); while (*barrier != 0) { drain_queue(); } }
//
// On Xbox 360 (6 HW threads) spinning Main Thread while waiting for Render Thread was hidden.
// On Nintendo Switch (3 game cores, Core 1 pinned to renut render), the original tight loop calls
// sub_82336780 + sub_82336F78 millions of times per second while the queue is empty, burning ~75-92%
// of a full CPU core and starving Render Thread and World View Render threads.
//
// These hooks preserve the exact big-endian guest atomic state transitions and still drain any
// pending async work (sub_82336F78 / sub_8233EA08) whenever non-empty, but park on a host
// condition_variable (waking immediately when the peer reaches the barrier, with a 400 us fallback
// timeout in case another thread enqueues async work).

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/xmemory.h>
#include <rex/types.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

REXCVAR_DEFINE_BOOL(juiced2_barrier_sleep, true, "Juiced2/CPU",
                    "Replace Main/Render Thread frame rendezvous spin-loops (sub_822AD3C0 / sub_822AD2B8) "
                    "with a host condition_variable wait when the async queue is empty");

REXCVAR_DEFINE_BOOL(juiced2_xaudio_barrier_sleep, true, "Juiced2/Audio",
                    "Replace XAudio's 2-thread phase spin-barrier (sub_823A5FB0) with a brief pause + host "
                    "condition_variable wait so Switch Horizon yield backoff never sleeps 1 ms mid-audio-frame");

REXCVAR_DEFINE_BOOL(juiced2_compact_pin_locked, true, "Juiced2/Memory",
                    "Pin CPU-locked D3D resources (Common lock count bits 8..11 != 0) during HeapCompact "
                    "(sub_8233EA08) so async DXT5 livery compression jobs (sub_822BB618) never write to stale "
                    "physical addresses after compaction moves their textures");

REX_EXTERN(sub_82336780);
REX_EXTERN(__imp__sub_822BE1F8);
REX_EXTERN(__imp__sub_822BE2E8);
REX_EXTERN(sub_82336F78);
REX_EXTERN(__imp__sub_8233EA08);
REX_EXTERN(__imp__sub_8233E188);
REX_EXTERN(__imp__RtlEnterCriticalSection);
REX_EXTERN(__imp__RtlLeaveCriticalSection);
REX_EXTERN(__imp__sub_822AD3C0);
REX_EXTERN(__imp__sub_822AD2B8);
REX_EXTERN(__imp__sub_823A5FB0);

namespace {
void RunHeapCompact(PPCContext& ctx, uint8_t* base);
}  // namespace

namespace {

std::mutex g_barrier_mu;
std::condition_variable g_barrier_cv;
std::mutex g_xaudio_barrier_mu;
std::condition_variable g_xaudio_barrier_cv;
std::atomic<int32_t> g_xaudio_barrier_waiters{0};

inline uint32_t LoadBe32(const uint8_t* base, uint32_t va) {
  uint32_t raw;
  std::memcpy(&raw, base + va, 4);
  return __builtin_bswap32(raw);
}

inline uint32_t AtomicLoadBe32(const uint8_t* base, uint32_t va) {
  const auto* p = reinterpret_cast<const uint32_t*>(base + va);
  return __builtin_bswap32(std::atomic_ref<const uint32_t>(*p).load(std::memory_order_acquire));
}

inline void AtomicStoreBe32(uint8_t* base, uint32_t va, uint32_t val) {
  auto* p = reinterpret_cast<uint32_t*>(base + va);
  std::atomic_ref<uint32_t>(*p).store(__builtin_bswap32(val), std::memory_order_release);
}

inline uint32_t AtomicIncBe32(uint8_t* base, uint32_t va) {
  auto* p = reinterpret_cast<uint32_t*>(base + va);
  std::atomic_ref<uint32_t> word(*p);
  uint32_t raw = word.load(std::memory_order_relaxed);
  for (;;) {
    const uint32_t next = __builtin_bswap32(raw) + 1u;
    if (word.compare_exchange_weak(raw, __builtin_bswap32(next), std::memory_order_acq_rel))
      return next;
  }
}

// Fast exact check matching sub_82336F78's entry/empty check:
// returns true if either the global flag at 0x82577E54 is non-zero or the ring queue has an item.
inline bool QueueHasWork(const uint8_t* base, uint32_t queue_va) {
  if (LoadBe32(base, 0x82577E54u) != 0u)
    return true;
  if (!queue_va)
    return false;
  const uint32_t head = LoadBe32(base, queue_va + 0x2000Cu);
  const int32_t next = static_cast<int32_t>(LoadBe32(base, queue_va + head + 8u));
  return next != -1;
}

inline float LoadGuestF32(const uint8_t* base, uint32_t va) {
  const uint32_t bits = LoadBe32(base, va);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

inline void DrainMainQueue(PPCContext& ctx, uint8_t* base) {
  // Singleton holder at 0x82591AC8 (initialized on first call by sub_82336780).
  uint32_t queue_va = LoadBe32(base, 0x82591AC8u);
  if (!queue_va) {
    sub_82336780(ctx, base);
    queue_va = ctx.r3.u32 ? LoadBe32(base, ctx.r3.u32) : 0u;
  }
  if (QueueHasWork(base, queue_va)) {
    ctx.r3.u64 = queue_va;
    ctx.f1.f64 = static_cast<double>(LoadGuestF32(base, 0x824CBF68u));
    sub_82336F78(ctx, base);
  }
}

inline void DrainRenderQueue(PPCContext& ctx, uint8_t* base, uint32_t queue_holder_ptr_va) {
  if (LoadBe32(base, 0x82577EFCu) != 0u) {
    RunHeapCompact(ctx, base);
  }
  const uint32_t holder = queue_holder_ptr_va ? LoadBe32(base, queue_holder_ptr_va) : 0u;
  const uint32_t queue_va = holder ? LoadBe32(base, holder) : 0u;
  if (QueueHasWork(base, queue_va)) {
    ctx.r3.u64 = queue_va;
    ctx.f1.f64 = static_cast<double>(LoadGuestF32(base, 0x824CBF68u));
    sub_82336F78(ctx, base);
  }
}

template <typename DrainFn>
inline void WaitBarrierValue(uint8_t* base, uint32_t barrier_va, uint32_t target, DrainFn&& drain) {
  // Quick spin check (handles immediate rendezvous with zero mutex overhead).
  for (int i = 0; i < 8; ++i) {
    if (AtomicLoadBe32(base, barrier_va) == target)
      return;
  }
  while (AtomicLoadBe32(base, barrier_va) != target) {
    drain();
    if (AtomicLoadBe32(base, barrier_va) == target)
      return;
    std::unique_lock lock(g_barrier_mu);
    g_barrier_cv.wait_for(lock, std::chrono::microseconds(400), [&] {
      return AtomicLoadBe32(base, barrier_va) == target;
    });
  }
}

}  // namespace

// Main Thread half of frame rendezvous barrier (called from sub_822ACCF8 on 0x82583804 & 0x82583800).
REX_HOOK_RAW(sub_822AD3C0) {
  if (!REXCVAR_GET(juiced2_barrier_sleep)) {
    __imp__sub_822AD3C0(ctx, base);
    return;
  }
  const uint32_t barrier_va = ctx.r3.u32;
  const uint32_t v = AtomicIncBe32(base, barrier_va);
  if (v == 1u) {
    WaitBarrierValue(base, barrier_va, 3u, [&] { DrainMainQueue(ctx, base); });
    {
      std::lock_guard lock(g_barrier_mu);
      AtomicStoreBe32(base, barrier_va, 0u);
    }
    g_barrier_cv.notify_all();
  } else if (v == 2u) {
    {
      std::lock_guard lock(g_barrier_mu);
      AtomicIncBe32(base, barrier_va);
    }
    g_barrier_cv.notify_all();
    WaitBarrierValue(base, barrier_va, 0u, [&] { DrainMainQueue(ctx, base); });
  }
}

// Render Thread half of frame rendezvous barrier (called from sub_822ACAA8 on 0x82583804 & 0x82583800).
REX_HOOK_RAW(sub_822AD2B8) {
  if (!REXCVAR_GET(juiced2_barrier_sleep)) {
    __imp__sub_822AD2B8(ctx, base);
    return;
  }
  const uint32_t barrier_va = ctx.r3.u32;
  const uint32_t queue_holder_ptr_va = ctx.r4.u32;
  const uint32_t v = AtomicIncBe32(base, barrier_va);
  if (v == 1u) {
    WaitBarrierValue(base, barrier_va, 3u, [&] { DrainRenderQueue(ctx, base, queue_holder_ptr_va); });
    {
      std::lock_guard lock(g_barrier_mu);
      AtomicStoreBe32(base, barrier_va, 0u);
    }
    g_barrier_cv.notify_all();
  } else if (v == 2u) {
    {
      std::lock_guard lock(g_barrier_mu);
      AtomicIncBe32(base, barrier_va);
    }
    g_barrier_cv.notify_all();
    WaitBarrierValue(base, barrier_va, 0u, [&] { DrainRenderQueue(ctx, base, queue_holder_ptr_va); });
  }
}

REXCVAR_DEFINE_BOOL(juiced2_native_draw_sort, true, "Juiced2/CPU",
                    "Replace World View Render's 240-byte draw-item std::sort (sub_822BE1F8) with a native "
                    "indirect-key std::sort + O(N) in-place cycle permutation");

namespace {
struct Juiced2DrawSortKey {
  uint32_t k4;
  float f228;
  float f224;
  uint32_t idx;
};

static inline uint32_t LoadBe32Fast(const uint8_t* p) noexcept {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}

static inline float LoadBeF32Fast(const uint8_t* p) noexcept {
  const uint32_t u = LoadBe32Fast(p);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
}  // namespace

// Native C++ replacement for sub_822BE1F8 (std::sort of 240-byte draw-item records on World View Render threads).
// Exact comparator from sub_822BF410 / sub_822BE608: (be32(+4), be_f32(+228), be_f32(+224)) ascending.
REX_HOOK_RAW(sub_822BE1F8) {
  if (!REXCVAR_GET(juiced2_native_draw_sort)) {
    __imp__sub_822BE1F8(ctx, base);
    return;
  }
  const uint32_t first_va = ctx.r3.u32;
  const uint32_t last_va = ctx.r4.u32;
  if (last_va <= first_va) return;
  const uint32_t bytes = last_va - first_va;
  if ((bytes % 240u) != 0u) {
    __imp__sub_822BE1F8(ctx, base);
    return;
  }
  const uint32_t n = bytes / 240u;
  if (n <= 1u || n >= 0x40000000u) return;

  uint8_t* const arr = base + first_va;
  // Stack-allocate keys for all normal bucket sizes (cap is 4000) to avoid Switch PIC __aarch64_read_tp TLS calls.
  Juiced2DrawSortKey stack_keys[4096];
  std::vector<Juiced2DrawSortKey> heap_keys;
  Juiced2DrawSortKey* keys = stack_keys;
  if (n > 4096u) [[unlikely]] {
    heap_keys.resize(n);
    keys = heap_keys.data();
  }

  bool already_sorted = true;
  for (uint32_t i = 0; i < n; ++i) {
    const uint8_t* const e = arr + i * 240u;
    const uint32_t k4 = LoadBe32Fast(e + 4);
    const float f228 = LoadBeF32Fast(e + 228);
    const float f224 = LoadBeF32Fast(e + 224);
    if (std::isnan(f228) || std::isnan(f224)) [[unlikely]] {
      __imp__sub_822BE1F8(ctx, base);
      return;
    }
    keys[i] = {k4, f228, f224, i};
    if (already_sorted && i > 0) {
      const auto& p = keys[i - 1];
      if (k4 < p.k4 || (k4 == p.k4 && (f228 < p.f228 || (f228 == p.f228 && f224 < p.f224)))) {
        already_sorted = false;
      }
    }
  }
  if (already_sorted) return;

  std::sort(keys, keys + n, [](const Juiced2DrawSortKey& a, const Juiced2DrawSortKey& b) {
    if (a.k4 != b.k4) return a.k4 < b.k4;
    if (a.f228 != b.f228) return a.f228 < b.f228;
    return a.f224 < b.f224;
  });

  uint8_t tmp[240];
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t src = keys[i].idx;
    if (src == i || (src & 0x80000000u)) continue;
    std::memcpy(tmp, arr + i * 240u, 240u);
    uint32_t dst = i;
    for (;;) {
      src = keys[dst].idx & 0x7FFFFFFFu;
      keys[dst].idx |= 0x80000000u;
      if (src == i) {
        std::memcpy(arr + dst * 240u, tmp, 240u);
        break;
      }
      std::memcpy(arr + dst * 240u, arr + src * 240u, 240u);
      dst = src;
    }
  }
  rex::memory::MarkStoreCards(first_va, bytes);
}

// Native C++ replacement for sub_822BE2E8 (transparent back-to-front std::sort of 240-byte draw-item records).
// Exact comparator from sub_822BF580: be_f32(+224) DESC, then be32(+4) ASC.
REX_HOOK_RAW(sub_822BE2E8) {
  if (!REXCVAR_GET(juiced2_native_draw_sort)) {
    __imp__sub_822BE2E8(ctx, base);
    return;
  }
  const uint32_t first_va = ctx.r3.u32;
  const uint32_t last_va = ctx.r4.u32;
  if (last_va <= first_va) return;
  const uint32_t bytes = last_va - first_va;
  if ((bytes % 240u) != 0u) {
    __imp__sub_822BE2E8(ctx, base);
    return;
  }
  const uint32_t n = bytes / 240u;
  if (n <= 1u || n >= 0x40000000u) return;

  struct TransSortKey {
    float f224;
    uint32_t k4;
    uint32_t idx;
  };

  uint8_t* const arr = base + first_va;
  TransSortKey stack_keys[2048];
  std::vector<TransSortKey> heap_keys;
  TransSortKey* keys = stack_keys;
  if (n > 2048u) [[unlikely]] {
    heap_keys.resize(n);
    keys = heap_keys.data();
  }

  bool already_sorted = true;
  for (uint32_t i = 0; i < n; ++i) {
    const uint8_t* const e = arr + i * 240u;
    const float f224 = LoadBeF32Fast(e + 224);
    const uint32_t k4 = LoadBe32Fast(e + 4);
    if (std::isnan(f224)) [[unlikely]] {
      __imp__sub_822BE2E8(ctx, base);
      return;
    }
    keys[i] = {f224, k4, i};
    if (already_sorted && i > 0) {
      const auto& p = keys[i - 1];
      if (f224 > p.f224 || (f224 == p.f224 && k4 < p.k4)) {
        already_sorted = false;
      }
    }
  }
  if (already_sorted) return;

  std::sort(keys, keys + n, [](const TransSortKey& a, const TransSortKey& b) {
    if (a.f224 != b.f224) return a.f224 > b.f224;
    return a.k4 < b.k4;
  });

  uint8_t tmp[240];
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t src = keys[i].idx;
    if (src == i || (src & 0x80000000u)) continue;
    std::memcpy(tmp, arr + i * 240u, 240u);
    uint32_t dst = i;
    for (;;) {
      src = keys[dst].idx & 0x7FFFFFFFu;
      keys[dst].idx |= 0x80000000u;
      if (src == i) {
        std::memcpy(arr + dst * 240u, tmp, 240u);
        break;
      }
      std::memcpy(arr + dst * 240u, arr + src * 240u, 240u);
      dst = src;
    }
  }
  rex::memory::MarkStoreCards(first_va, bytes);
}

REXCVAR_DEFINE_BOOL(juiced2_view_diag, false, "Juiced2/Diag",
                    "Log active RenderTargetNode Prepare calls (sub_822B12F8) for a few frames");

REXCVAR_DEFINE_INT32(juiced2_cube_interval, 1, "Juiced2/GPU",
                     "Frame update interval for each of the 3 active car reflection cubemap face slots per frame "
                     "(1 = 3 faces/frame as Xbox 360; 3 = 1 face/frame cycling all 6 faces every 6 frames)")
    .range(1, 16);

REXCVAR_DEFINE_INT32(juiced2_shadow_interval, 1, "Juiced2/GPU",
                     "Frame update interval for the 1024x1024 shadow map RenderTargetNode "
                     "(1 = every frame; 2 = every 2nd frame with matching shadow VP matrix kept in between)")
    .range(1, 8);

REXCVAR_DEFINE_INT32(juiced2_jumbotron_interval, 1, "Juiced2/GPU",
                     "Frame update interval for offscreen 3D world-view RTT cameras such as the track jumbotron "
                     "(1 = every frame; 4 = every 4th frame staggered on odd frames)")
    .range(1, 16);

REXCVAR_DEFINE_INT32(juiced2_shadow_min_indices, 0, "Juiced2/GPU",
                     "Cull small submeshes with fewer than this many indices during the shadow map pass only "
                     "(0 = off; 240 culls tiny props/debris while preserving cars, buildings, bridges, and trees)")
    .range(0, 4096);

REXCVAR_DEFINE_BOOL(juiced2_native_morph_saxpy, true, "Juiced2/CPU",
                    "Replace sub_822597F0 (Main Thread morph/deformation 2-pass float SAXPY) with native NEON/C++");

REX_EXTERN(__imp__sub_822B12F8);

namespace {
std::atomic<uint32_t> g_diag_last_frame{0};
std::atomic<uint32_t> g_diag_frames_logged{0};
std::atomic<uint32_t> g_main_rt_va{0};

inline void StoreBe32(uint8_t* base, uint32_t va, uint32_t val) {
  const uint32_t be = __builtin_bswap32(val);
  std::memcpy(base + va, &be, 4);
}

inline bool IsValidGuestPtr(uint32_t va) noexcept {
  return va >= 0x40000000u && va < 0xB0000000u;
}

inline bool IsValidCodeDataPtr(uint32_t va) noexcept {
  return va >= 0x82000000u && va < 0x82600000u;
}

thread_local int g_prep_depth = 0;
thread_local uint32_t g_cube_slot_frame = 0;
thread_local uint32_t g_cube_slot_idx = 0;

struct PrepDepthGuard {
  PrepDepthGuard() noexcept { ++g_prep_depth; }
  ~PrepDepthGuard() noexcept { --g_prep_depth; }
};

void ApplyNodeSchedule(uint8_t* base, uint32_t node, uint32_t desired_interval, uint32_t desired_phase) {
  if (desired_interval < 1u) desired_interval = 1u;
  const uint32_t cur_int = LoadBe32(base, node + 68u);
  const uint32_t cur_phase = LoadBe32(base, node + 76u);
  if (cur_int != desired_interval || cur_phase != desired_phase) {
    StoreBe32(base, node + 68u, desired_interval);
    StoreBe32(base, node + 76u, desired_phase);
    rex::memory::MarkStoreCards(node + 68u, 12u);
  }
}
}  // namespace

// Engine-native RenderTargetNode scheduler hook on sub_822B12F8 (Prepare).
// Both Prepare (sub_822B12F8) and Render (sub_822B1408) evaluate (frame + phase) % interval == 0
// from node+76 and node+68, so updating these native fields skips both queuing and rendering in lockstep.
REX_HOOK_RAW(sub_822B12F8) {
  const uint32_t node = ctx.r3.u32;
  const int depth = g_prep_depth;
  const uint32_t cube_int = static_cast<uint32_t>(std::max(1, static_cast<int>(REXCVAR_GET(juiced2_cube_interval))));
  const uint32_t shadow_int = static_cast<uint32_t>(std::max(1, static_cast<int>(REXCVAR_GET(juiced2_shadow_interval))));
  const uint32_t jumbo_int = static_cast<uint32_t>(std::max(1, static_cast<int>(REXCVAR_GET(juiced2_jumbotron_interval))));
  const bool diag = REXCVAR_GET(juiced2_view_diag);

  if (IsValidGuestPtr(node) && (diag || cube_int > 1u || shadow_int > 1u || jumbo_int > 1u)) {
    const uint32_t frame = LoadBe32(base, 0x82577D18u);
    const uint32_t flags = LoadBe32(base, node + 12u);
    const uint32_t rt = LoadBe32(base, node + 20u);
    const uint32_t rend48 = LoadBe32(base, node + 48u);
    const uint32_t rend52 = LoadBe32(base, node + 52u);
    const uint32_t rend = rend48 ? rend48 : rend52;
    uint32_t vt = 0;
    if (IsValidGuestPtr(rend)) {
      vt = LoadBe32(base, rend);
    }

    // Latch the primary 1280x720 display RT handle (main scene renderer vt = 0x82047A80).
    if (vt == 0x82047A80u && rt != 0u) {
      g_main_rt_va.store(rt, std::memory_order_relaxed);
    }

    // Only throttle a node after it has rendered at least once (node+56 != 0) so newly allocated
    // shadow maps, cubemap faces, and RTTs are always populated on their first frame.
    const uint32_t last_rendered = LoadBe32(base, node + 56u);
    if (last_rendered != 0u) {
      if (vt == 0x82047BA4u) {
        // 1024x1024 Shadow Map: run on even frames (phase 0) so odd frames keep the matching VP matrix.
        if (shadow_int > 1u) {
          ApplyNodeSchedule(base, node, shadow_int, 0u);
        }
      } else if (vt == 0x820489F4u) {
        const uint32_t main_rt = g_main_rt_va.load(std::memory_order_relaxed);
        if (main_rt != 0u && rt != main_rt) {
          if (depth > 0) {
            // Dependency 3D world views (car reflection cubemap faces): assign staggered phases 0..cube_int-1
            // once per newly active face node so 1 face updates per frame across the even/odd face triplets.
            if (cube_int > 1u) {
              const uint32_t cur_int = LoadBe32(base, node + 68u);
              if (cur_int != cube_int) {
                if (g_cube_slot_frame != frame) {
                  g_cube_slot_frame = frame;
                  g_cube_slot_idx = 0u;
                }
                const uint32_t slot_n = g_cube_slot_idx++;
                const uint32_t step = (cube_int >= 6u && (cube_int & 1u) == 0u) ? 2u : 1u;
                const uint32_t phase = (slot_n * step) % cube_int;
                ApplyNodeSchedule(base, node, cube_int, phase);
              }
            }
          } else {
            // Top-level offscreen 3D world views (flags == 0: track jumbotron / PIP; flags == 1: garage floor mirror).
            // Phase 1 staggers these onto odd frames so they never collide with the shadow map on even frames.
            if (jumbo_int > 1u) {
              const uint32_t desired = (flags == 0u) ? jumbo_int : std::min(jumbo_int, 2u);
              ApplyNodeSchedule(base, node, desired, 1u);
            }
          }
        }
      }
    }

    if (diag && frame >= 100u && (frame % 4000u) < 2u) {
      uint32_t fn4 = 0, fn8 = 0;
      if (IsValidCodeDataPtr(vt)) {
        fn4 = LoadBe32(base, vt + 4u);
        fn8 = LoadBe32(base, vt + 8u);
      }
      const uint32_t prev = g_diag_last_frame.load(std::memory_order_relaxed);
      if (prev != frame) {
        g_diag_last_frame.store(frame, std::memory_order_relaxed);
        g_diag_frames_logged.fetch_add(1, std::memory_order_relaxed);
      }
      if (g_diag_frames_logged.load(std::memory_order_relaxed) <= 40u) {
        const uint32_t interval = LoadBe32(base, node + 68u);
        const uint32_t phase = LoadBe32(base, node + 76u);
        REXLOG_INFO("[j2view] f={} d={} node={:08X} flags={:X} rt={:08X} rend={:08X} vt={:08X} render={:08X} prep={:08X} int={} phase={}",
                    frame, depth, node, flags, rt, rend, vt, fn4, fn8, interval, phase);
      }
    }
  }

  PrepDepthGuard depth_guard;
  __imp__sub_822B12F8(ctx, base);
}

namespace juiced2 {

// Host condition_variable replacement for sub_823A5FB0 (XAUDIO::CEngine::ThreadSync).
// Eliminates ~8,000 yields/s and ~743 Horizon 1 ms yield-backoff sleeps/s between XAudio
// Supervisor (XT@823A5678) and Peon (XT@823A5740) inside every 5.33 ms audio frame.
bool XAudioBarrierOverride(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(juiced2_xaudio_barrier_sleep)) [[unlikely]] {
    return false;
  }
  const uint32_t engine_va = ctx.r3.u32;
  const uint32_t barrier_va = ctx.r4.u32;
  if (!IsValidGuestPtr(engine_va) || !IsValidGuestPtr(barrier_va) || (barrier_va & 7u) != 0u) {
    return false;
  }
  const uint32_t num_threads = LoadBe32(base, engine_va + 304u);
  if (num_threads == 0u) {
    return true;
  }
  const uint8_t cpu = base[ctx.r13.u32 + 268u];
  if (cpu >= 6u) {
    return false;
  }

  // Exact match to sub_823A5FB0: byte i of the 8-byte barrier word is 1 when active thread on CPU i arrives.
  uint64_t expected_raw = 0;
  for (uint32_t i = 0; i < 6u; ++i) {
    if (LoadBe32(base, engine_va + 308u + i * 4u) != 0u) {
      expected_raw |= (uint64_t(1u) << (i * 8u));
    }
  }
  if (expected_raw == 0u) {
    return false;
  }

  auto* const slot_byte = reinterpret_cast<uint8_t*>(base + barrier_va + cpu);
  auto* const barrier_word = reinterpret_cast<uint64_t*>(base + barrier_va);
  std::atomic_ref<uint8_t> my_flag(*slot_byte);
  std::atomic_ref<uint64_t> word(*barrier_word);

  my_flag.store(1u, std::memory_order_seq_cst);
  rex::memory::MarkStoreCards(barrier_va, 8u);

  auto try_release_unlocked = [&]() noexcept -> bool {
    uint64_t cur = word.load(std::memory_order_acquire);
    if (cur == 0u || my_flag.load(std::memory_order_acquire) == 0u) {
      return true;
    }
    if (cur == expected_raw) {
      if (word.compare_exchange_strong(cur, 0ull, std::memory_order_seq_cst)) {
        rex::memory::MarkStoreCards(barrier_va, 8u);
        if (g_xaudio_barrier_waiters.load(std::memory_order_seq_cst) > 0) {
          {
            std::lock_guard<std::mutex> lk(g_xaudio_barrier_mu);
          }
          g_xaudio_barrier_cv.notify_all();
        }
      }
      return true;
    }
    return false;
  };

  if (try_release_unlocked()) {
    return true;
  }

  // Brief CPU-only spin (~1-2 us, zero syscalls) for parallel Core 3 / Core 2 peers.
  for (int spin = 0; spin < 64; ++spin) {
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#endif
    if (try_release_unlocked()) {
      return true;
    }
  }

  g_xaudio_barrier_waiters.fetch_add(1, std::memory_order_seq_cst);
  bool need_notify = false;
  {
    std::unique_lock<std::mutex> lk(g_xaudio_barrier_mu);
    for (;;) {
      uint64_t cur = word.load(std::memory_order_acquire);
      if (cur == 0u || my_flag.load(std::memory_order_acquire) == 0u) {
        break;
      }
      if (cur == expected_raw) {
        if (word.compare_exchange_strong(cur, 0ull, std::memory_order_seq_cst)) {
          rex::memory::MarkStoreCards(barrier_va, 8u);
          need_notify = true;
        }
        break;
      }
      g_xaudio_barrier_cv.wait_for(lk, std::chrono::microseconds(200), [&] {
        const uint64_t v = word.load(std::memory_order_acquire);
        return v == 0u || v == expected_raw || my_flag.load(std::memory_order_acquire) == 0u;
      });
    }
  }
  if (need_notify) {
    g_xaudio_barrier_cv.notify_all();
  }
  g_xaudio_barrier_waiters.fetch_sub(1, std::memory_order_relaxed);
  return true;
}

}  // namespace juiced2

REX_HOOK_RAW(sub_823A5FB0) {
  if (juiced2::XAudioBarrierOverride(ctx, base)) [[likely]] return;
  __imp__sub_823A5FB0(ctx, base);
}

// juiced2-nx: Fix intermittent 3D geometry explosion caused by Juiced 2's async DXT5 livery
// compression job (sub_822BB790 -> sub_822BB618 -> sub_822CE698 -> sub_822CEA10 -> sub_822BB508).
//
// sub_822BB790 locks both the 1024x1024 ARGB source and all mip levels of the 512x512 DXT5
// destination via D3D_LockSurface (incrementing D3DResource::Common bits 8..11) and hands their
// raw physical addresses to worker thread sub_82335FA8, without pinning their movable physical
// heap blocks (0x82557B80[i].byte[7]). On Xbox 360 DVD streaming took ~15 s so all livery jobs
// finished before HeapCompact (sub_8233EA08) ran. On PC SSD and Switch SD card, track .bdl loads
// trigger HeapCompact while sub_822BB618 is still queued/running, moving the unpinned texture
// blocks out from under the worker thread; newly loaded track/car D3DIndexBuffers reuse those
// freed physical pages, and sub_822CEA10 then overwrites the live index buffers with DXT5 blocks.
//
// sub_8233E188 is called exclusively from sub_8233EA08 on the Render Thread while the heap
// critical section (*(0x825B81E8)) is already held. Taking one extra recursive lock on that CS
// keeps it continuously held past sub_8233EA08's own LeaveCriticalSection until our sub_8233EA08
// wrapper unpins every temporarily pinned block and releases the extra lock.
namespace {
thread_local std::vector<uint32_t> g_compact_temp_pinned;
thread_local bool g_compact_extra_cs = false;

constexpr uint32_t kMovableResourceListHeadVa = 0x82577EF0u;
constexpr uint32_t kHeapLockEnabledVa = 0x82577E9Cu;
constexpr uint32_t kHeapCsPtrVa = 0x825B81E8u;
constexpr uint32_t kMovableAllocObjVa = 0x824CB834u;
constexpr uint32_t kHeapBlockTableBaseVa = 0x82557B80u;
constexpr uint32_t kHeapBlockTableEndVa = 0x82577B80u;  // 8192 * 16 bytes
}  // namespace

REX_HOOK_RAW(sub_8233E188) {
  if (REXCVAR_GET(juiced2_compact_pin_locked)) {
    if (!g_compact_extra_cs && LoadBe32(base, kHeapLockEnabledVa) != 0u) {
      const uint32_t cs_va = LoadBe32(base, kHeapCsPtrVa);
      if (cs_va) {
        const auto saved_r3 = ctx.r3;
        ctx.r3.u64 = cs_va;
        __imp__RtlEnterCriticalSection(ctx, base);
        ctx.r3 = saved_r3;
        g_compact_extra_cs = true;
      }
    }
    uint32_t node = LoadBe32(base, kMovableResourceListHeadVa);
    uint32_t guard = 0u;
    uint32_t pinned_count = 0u;
    uint32_t pinned_bytes = 0u;
    while (node && guard++ < 65536u) {
      const uint32_t res_va = LoadBe32(base, node);
      const uint32_t next_va = LoadBe32(base, node + 12u);
      const uint32_t blk_va = LoadBe32(base, node + 20u);
      const uint32_t alc_va = LoadBe32(base, node + 24u);
      if (res_va && alc_va == kMovableAllocObjVa &&
          blk_va >= kHeapBlockTableBaseVa && blk_va < kHeapBlockTableEndVa &&
          ((blk_va - kHeapBlockTableBaseVa) & 0xFu) == 0u) {
        const uint32_t common = LoadBe32(base, res_va);
        if ((common & 0xF00u) != 0u) {
          uint8_t& pin = base[blk_va + 7u];
          if (pin < 255u) {
            ++pin;
            g_compact_temp_pinned.push_back(blk_va);
            ++pinned_count;
            pinned_bytes += LoadBe32(base, blk_va);
          }
        }
      }
      node = next_va;
    }
    if (pinned_count > 0u) {
      REXLOG_INFO("[juiced2] HeapCompact: pinned {} CPU-locked D3D resource(s) ({} KB) during compaction",
                  pinned_count, (pinned_bytes + 1023u) / 1024u);
    }
  }
  __imp__sub_8233E188(ctx, base);
}

namespace {
void RunHeapCompact(PPCContext& ctx, uint8_t* base) {
  __imp__sub_8233EA08(ctx, base);
  if (!g_compact_temp_pinned.empty()) {
    for (const uint32_t blk_va : g_compact_temp_pinned) {
      uint8_t& pin = base[blk_va + 7u];
      if (pin > 0u) --pin;
    }
    g_compact_temp_pinned.clear();
  }
  if (g_compact_extra_cs) {
    g_compact_extra_cs = false;
    const uint32_t cs_va = LoadBe32(base, kHeapCsPtrVa);
    if (cs_va) {
      const auto saved_r3 = ctx.r3;
      ctx.r3.u64 = cs_va;
      __imp__RtlLeaveCriticalSection(ctx, base);
      ctx.r3 = saved_r3;
    }
  }
}
}  // namespace

REX_HOOK_RAW(sub_8233EA08) {
  RunHeapCompact(ctx, base);
}
