// juiced2-nx: Handwritten C++/NEON native replacements for hot guest functions on
// Render Thread (Core 0, limiting thread) and Main Thread (Core 2).
//
// Targets (Switch 0.6.0 gameplay profile):
//   Render Thread (Core 0, 20.0% gameplay / 22.7% with HUD/menus):
//     - sub_822431B0 (7.6% RT): Skinned mesh bone matrix palette (NEON) + submesh draw loop
//     - sub_822D6DC0 (5.8% RT): Shader technique index selector (pure leaf)
//     - sub_8231A170 (3.6% RT): Mesh::DrawSubmesh (IB/VB/decl/passes/DrawIndexedVertices)
//     - sub_8223E448 (1.8% RT): 68-byte-stride vertex pos+normal copier
//     - sub_822DADC0 (1.2% RT): Material constant parameter table lookup + memcpy
//     - sub_822D6178 (RT):      Material pass apply (inlines sub_822D5C28/822D91F0/822D8A20)
//     - sub_822C8828 (2.7% UI): UTF-16BE string width measure with inline RB-tree lookup
//   Main Thread (Core 2, 28.9% gameplay) + shared math leaves:
//     - sub_822441C0 (28.9% MT): Skeletal animation evaluator (inlines 82244F70/82244D70/8230A6A8/82243E60)
//     - sub_82083728 (shared):   NEON 3x4 affine matrix multiply
//     - sub_82239B08 (shared):   3x4 affine matrix inverse

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>
#include <rex/ppc/diet_ops.h>
#include <rex/ppc/func.h>
#include <rex/system/xmemory.h>
#include <rex/types.h>

#include "renut_engine/gpu/d3d/juiced2_direct_d3d.h"

// Juiced 2 XEX image/code layout (matches app/generated/renut_pch.h).
static constexpr uint64_t kJ2ImageBase = 0x82000000ull;
static constexpr uint64_t kJ2ImageSize = 0x610000ull;
static constexpr uint64_t kJ2CodeBase = 0x82070000ull;
static constexpr uint64_t kJ2CodeSize = 0x42751Cull;
static constexpr uint64_t kJ2ThunkReserveSize = 0x10000ull;

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

REXCVAR_DEFINE_BOOL(juiced2_natives, true, "Juiced2/CPU",
                    "Enable handwritten C++/NEON native functions for hot Render Thread, Main Thread, and Audio routines")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(juiced2_compare_constants, true, "Juiced2/CPU",
                    "Compare-on-set for Juiced 2's VS/PS float constant uploads (sub_822D75F8 / sub_822D77F8): "
                    "skip writing and dirtying 64-byte constant groups whose bytes already match device->m_Constants")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(juiced2_natives_verify, false, "Juiced2/Diag",
                    "PC diagnostic: compare handwritten native outputs against recompiled originals")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_DOUBLE(juiced2_car_near_cm, 1600.0, "Juiced2/GPU",
                      "High-detail near-shader distance threshold in cm for car meshes (Xbox 360 default 1600.0)")
    .range(0.0, 10000.0);

REXCVAR_DEFINE_DOUBLE(juiced2_car_far_cm, 1600.0, "Juiced2/GPU",
                      "Distance in cm beyond which distant car micro-detail culling and tighter directional vis apply")
    .range(0.0, 10000.0);

REXCVAR_DEFINE_INT32(juiced2_car_far_min_indices, 0, "Juiced2/GPU",
                     "Skip tiny car submeshes with fewer than this many indices beyond juiced2_car_far_cm (0 = off)")
    .range(0, 4096);

REXCVAR_DEFINE_DOUBLE(juiced2_car_far_ratio_mul, 1.0, "Juiced2/GPU",
                      "Multiplier on directional/size submesh visibility threshold for distant car meshes (1.0 = off)")
    .range(1.0, 8.0);

REXCVAR_DECLARE(int32_t, juiced2_shadow_min_indices);

// Direct guest callees (REX_EXTERN routes through RexGuestCall on Switch with RENUT_FIXED_CTX).
REX_EXTERN(sub_82081670);
REX_EXTERN(sub_820B7EC8);
REX_EXTERN(sub_82129310);
REX_EXTERN(sub_82187570);
REX_EXTERN(sub_8224B5B8);
REX_EXTERN(sub_822AD128);
REX_EXTERN(sub_822AD248);
REX_EXTERN(sub_822AD288);
REX_EXTERN(sub_822BE1F8);
REX_EXTERN(sub_822BE2E8);
REX_EXTERN(sub_822BFBB0);
REX_EXTERN(sub_822C2C40);
REX_EXTERN(sub_822D67B0);
REX_EXTERN(sub_822D6870);
REX_EXTERN(sub_822D68C0);
REX_EXTERN(sub_82304830);
REX_EXTERN(sub_82310798);
REX_EXTERN(sub_82327DC0);
REX_EXTERN(sub_8233A180);
REX_EXTERN(sub_8233A2E0);
REX_EXTERN(sub_82385880);
REX_EXTERN(sub_823888A8);
REX_EXTERN(sub_823889C0);
REX_EXTERN(sub_8238B6B8);
REX_EXTERN(sub_82392238);
REX_EXTERN(sub_82392658);
REX_EXTERN(sub_823A2920);
REX_EXTERN(sub_823C7EB0);
REX_EXTERN(sub_823E0410);

// Originals for REX_HOOK_RAW fallbacks & PC verification.
REX_EXTERN(__imp__KeRaiseIrqlToDpcLevel);
REX_EXTERN(__imp__KeAcquireSpinLockAtRaisedIrql);
REX_EXTERN(__imp__KeReleaseSpinLockFromRaisedIrql);
REX_EXTERN(__imp__KfLowerIrql);
REX_EXTERN(__imp__sub_820916A8);
REX_EXTERN(__imp__sub_820F0C50);
REX_EXTERN(__imp__sub_8223E448);
REX_EXTERN(__imp__sub_822431B0);
REX_EXTERN(__imp__sub_822441C0);
REX_EXTERN(__imp__sub_822448F0);
REX_EXTERN(__imp__sub_82244F70);
REX_EXTERN(__imp__sub_8224B438);
REX_EXTERN(__imp__sub_8224D618);
REX_EXTERN(__imp__sub_82251548);
REX_EXTERN(__imp__sub_822516A8);
REX_EXTERN(__imp__sub_822540E8);
REX_EXTERN(__imp__sub_822708F8);
REX_EXTERN(__imp__sub_822949B8);
REX_EXTERN(__imp__sub_822AAB90);
REX_EXTERN(__imp__sub_822AB2C0);
REX_EXTERN(__imp__sub_822BC718);
REX_EXTERN(__imp__sub_822BCD98);
REX_EXTERN(__imp__sub_822BD0B0);
REX_EXTERN(__imp__sub_822BDB70);
REX_EXTERN(__imp__sub_822C0390);
REX_EXTERN(__imp__sub_822C24D8);
REX_EXTERN(__imp__sub_822C8828);
REX_EXTERN(__imp__sub_822CFC40);
REX_EXTERN(__imp__sub_822CFD48);
REX_EXTERN(__imp__sub_822CFF68);
REX_EXTERN(__imp__sub_822D0068);
REX_EXTERN(__imp__sub_822D1700);
REX_EXTERN(__imp__sub_822D5718);
REX_EXTERN(__imp__sub_822D6178);
REX_EXTERN(__imp__sub_822D6228);
REX_EXTERN(__imp__sub_822D6918);
REX_EXTERN(__imp__sub_822D75F8);
REX_EXTERN(__imp__sub_822D77F8);
REX_EXTERN(__imp__sub_822D79F8);
REX_EXTERN(__imp__sub_822D8120);
REX_EXTERN(__imp__sub_822D8DF8);
REX_EXTERN(__imp__sub_822D8ED0);
REX_EXTERN(__imp__sub_822D8F80);
REX_EXTERN(__imp__sub_822D90F8);
REX_EXTERN(__imp__sub_822DABD8);
REX_EXTERN(__imp__sub_822DADC0);
REX_EXTERN(__imp__sub_822DAEF8);
REX_EXTERN(__imp__sub_822DAF90);
REX_EXTERN(__imp__sub_822DB438);
REX_EXTERN(__imp__sub_822DB580);
REX_EXTERN(__imp__sub_822DBC98);
REX_EXTERN(__imp__sub_822DC268);
REX_EXTERN(__imp__sub_822DC3B0);
REX_EXTERN(__imp__sub_822EC780);
REX_EXTERN(__imp__sub_822EC838);
REX_EXTERN(__imp__sub_822EC968);
REX_EXTERN(__imp__sub_822F05B8);
REX_EXTERN(__imp__sub_822F0B88);
REX_EXTERN(__imp__sub_822F32B8);
REX_EXTERN(__imp__sub_822FCB08);
REX_EXTERN(__imp__sub_82313DF8);
REX_EXTERN(__imp__sub_82313ED8);
REX_EXTERN(__imp__sub_8231A170);
REX_EXTERN(__imp__sub_82333518);
REX_EXTERN(__imp__sub_8233A250);
REX_EXTERN(__imp__sub_82394A10);
REX_EXTERN(__imp__sub_823A37B0);
REX_EXTERN(__imp__sub_823A3980);
REX_EXTERN(__imp__sub_823A3D58);
REX_EXTERN(__imp__sub_823ACC58);
REX_EXTERN(__imp__sub_823B81B8);
REX_EXTERN(__imp__sub_823C1400);
REX_EXTERN(__imp__sub_823C4390);
REX_EXTERN(__imp__sub_823C85A8);
REX_EXTERN(__imp__sub_823D08A0);
REX_EXTERN(__imp__sub_823D0978);
REX_EXTERN(__imp__sub_823DA900);
REX_EXTERN(__imp__sub_82435930);

namespace {

// Direct plain read of the cvar storage (avoids thread-safe function-local static ldar barrier on every call).
[[gnu::always_inline]] inline bool NativesEnabled() noexcept {
  return REXCVAR_GET(juiced2_natives);
}

[[gnu::always_inline]] inline bool CompareConstantsOn() noexcept {
  return REXCVAR_GET(juiced2_compare_constants);
}

#if REX_PLATFORM_WIN32 || (REX_PLATFORM_MAC && REX_ARCH_ARM64)
constexpr bool kJ2PhysOffset = true;
#else
constexpr bool kJ2PhysOffset = false;
#endif

[[gnu::always_inline]] inline uint8_t* GuestHostPtr(uint8_t* base, uint32_t va) noexcept {
  return base + va + ((kJ2PhysOffset && va >= 0xE0000000u) ? 0x1000u : 0u);
}

[[gnu::always_inline]] inline const uint8_t* GuestHostPtr(const uint8_t* base, uint32_t va) noexcept {
  return base + va + ((kJ2PhysOffset && va >= 0xE0000000u) ? 0x1000u : 0u);
}

[[gnu::always_inline]] inline bool RangeOk(uint32_t addr, uint64_t len) noexcept {
  const uint64_t end = uint64_t(addr) + len;
  if (end > 0x100000000ull) return false;
  if (kJ2PhysOffset && addr < 0xE0000000u && end > 0xE0000000u) return false;
  return true;
}

[[gnu::always_inline]] inline int16_t LoadBeS16Ptr(const uint8_t* p) noexcept {
  uint16_t raw;
  std::memcpy(&raw, p, 2);
  return static_cast<int16_t>(__builtin_bswap16(raw));
}

[[gnu::always_inline]] inline uint32_t LoadBe32Ptr(const uint8_t* p) noexcept {
  uint32_t raw;
  std::memcpy(&raw, p, 4);
  return __builtin_bswap32(raw);
}

[[gnu::always_inline]] inline void StoreBe32Ptr(uint8_t* p, uint32_t val) noexcept {
  const uint32_t be = __builtin_bswap32(val);
  std::memcpy(p, &be, 4);
}

[[gnu::always_inline]] inline double LoadBeF64(const uint8_t* base, uint32_t va) noexcept {
  uint64_t raw;
  std::memcpy(&raw, base + va, 8);
  return std::bit_cast<double>(__builtin_bswap64(raw));
}

#if !REX_PLATFORM_SWITCH
inline bool NativesVerifyOn() noexcept {
  static const bool on = REXCVAR_GET(juiced2_natives_verify);
  return on;
}

std::atomic<uint64_t> g_verify_checked{0};
std::atomic<uint64_t> g_verify_diffs{0};

void NoteVerify(const char* name, bool ok, uint32_t a = 0, uint32_t b = 0) {
  const uint64_t n = g_verify_checked.fetch_add(1, std::memory_order_relaxed) + 1;
  if (!ok) {
    const uint64_t d = g_verify_diffs.fetch_add(1, std::memory_order_relaxed) + 1;
    if (d <= 32) {
      REXLOG_ERROR("[j2nat] DIFF #{} in {}: got={:08X} ref={:08X}", d, name, a, b);
    }
  }
  if ((n & 0x3FFFFull) == 0ull) {
    REXLOG_INFO("[j2nat] verify progress: {} checks, {} diffs", n,
                g_verify_diffs.load(std::memory_order_relaxed));
  }
}
#endif

inline bool IsValidGuestPtr(uint32_t va) noexcept {
  return va >= 0x40000000u && va < 0xB0000000u;
}

inline uint16_t LoadBe16(const uint8_t* base, uint32_t va) noexcept {
  uint16_t raw;
  std::memcpy(&raw, base + va, 2);
  return __builtin_bswap16(raw);
}

inline uint32_t LoadBe32(const uint8_t* base, uint32_t va) noexcept {
  uint32_t raw;
  std::memcpy(&raw, base + va, 4);
  return __builtin_bswap32(raw);
}

[[gnu::always_inline]] inline uint32_t ActiveDeviceVa(const uint8_t* base) noexcept {
  const uint32_t holder = LoadBe32(base, 0x825A85B4u);
  return holder ? LoadBe32(base, holder + 2020u) : 0u;
}

inline uint64_t LoadBe64(const uint8_t* base, uint32_t va) noexcept {
  uint64_t raw;
  std::memcpy(&raw, base + va, 8);
  return __builtin_bswap64(raw);
}

inline float LoadBeF32(const uint8_t* base, uint32_t va) noexcept {
  return std::bit_cast<float>(LoadBe32(base, va));
}

inline float LoadBeF32Ptr(const uint8_t* p) noexcept {
  uint32_t raw;
  std::memcpy(&raw, p, 4);
  return std::bit_cast<float>(__builtin_bswap32(raw));
}

inline void StoreBe32(uint8_t* base, uint32_t va, uint32_t val) noexcept {
  const uint32_t be = __builtin_bswap32(val);
  std::memcpy(base + va, &be, 4);
}

inline void StoreBe64(uint8_t* base, uint32_t va, uint64_t val) noexcept {
  const uint64_t be = __builtin_bswap64(val);
  std::memcpy(base + va, &be, 8);
}

inline void StoreBeF32(uint8_t* base, uint32_t va, float val) noexcept {
  StoreBe32(base, va, std::bit_cast<uint32_t>(val));
}

inline void StoreBeF32Ptr(uint8_t* p, float val) noexcept {
  const uint32_t be = __builtin_bswap32(std::bit_cast<uint32_t>(val));
  std::memcpy(p, &be, 4);
}

inline uint32_t AtomicAddBe32(uint8_t* base, uint32_t va, int32_t delta) noexcept {
  auto* p = reinterpret_cast<uint32_t*>(base + va);
  std::atomic_ref<uint32_t> word(*p);
  uint32_t raw = word.load(std::memory_order_relaxed);
  for (;;) {
    const uint32_t next = static_cast<uint32_t>(static_cast<int32_t>(__builtin_bswap32(raw)) + delta);
    if (word.compare_exchange_weak(raw, __builtin_bswap32(next), std::memory_order_acq_rel)) {
      return next;
    }
  }
}

inline void CallGuestIndirect(PPCContext& ctx, uint8_t* base, uint32_t target) {
  if (uint32_t(target - kJ2CodeBase) < uint32_t(kJ2CodeSize + kJ2ThunkReserveSize)) [[likely]] {
    PPCFunc* fn = *reinterpret_cast<PPCFunc**>(
        base + kJ2ImageBase + kJ2ImageSize + uint64_t(target - kJ2CodeBase) * 2ull);
    if (fn) [[likely]] {
      rex::ppc::CallGuest(fn, ctx, base);
      return;
    }
  }
  PPCFunc* fn = rex::runtime::ResolveIndirectFunction(target);
  if (fn) {
    rex::ppc::CallGuest(fn, ctx, base);
  }
}

struct GuestStackFrameGuard {
  PPCContext& ctx;
  uint64_t saved_r1;
  GuestStackFrameGuard(PPCContext& c, uint32_t size) noexcept : ctx(c), saved_r1(c.r1.u64) {
    ctx.r1.u64 = static_cast<uint64_t>(static_cast<uint32_t>(saved_r1) - size);
  }
  ~GuestStackFrameGuard() noexcept { ctx.r1.u64 = saved_r1; }
  uint32_t sp() const noexcept { return ctx.r1.u32; }
};

inline uint32_t RefRelease(PPCContext& ctx, uint8_t* base, uint32_t obj_va) {
  const uint32_t val = AtomicAddBe32(base, obj_va + 4u, -1);
  rex::memory::MarkStoreCards(obj_va + 4u, 4u);
  const uint32_t rc = val & 0x3FFFu;
  if (rc == 0u) [[unlikely]] {
    GuestStackFrameGuard fg(ctx, 112u);
    if ((val & 0x7FFC000u) > 16384u) {
      const uint32_t vt = LoadBe32(base, obj_va);
      const uint32_t fn = LoadBe32(base, vt + 12u);
      ctx.r3.u64 = obj_va;
      CallGuestIndirect(ctx, base, fn);
    }
    ctx.r3.u64 = obj_va;
    sub_8233A2E0(ctx, base);
  }
  return rc;
}

// ============================================================================
// 1. 3x4 Affine Matrix Multiply (sub_82083728) — ARM64 NEON + portable C++
//    Exact semantics of sub_82083728: 3x4 row-major, implicit 4th row (0,0,0,1).
//    Safe even if dst aliases a or b (loads all inputs before writing dst).
// ============================================================================

#if defined(__aarch64__)
[[gnu::always_inline]] inline float32x4_t LoadBeVec4(const uint8_t* p) noexcept {
  return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p)));
}

[[gnu::always_inline]] inline void StoreBeVec4(uint8_t* p, float32x4_t v) noexcept {
  vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v)));
}

[[gnu::always_inline]] inline void Mat3x4MulBe(uint8_t* dst, const uint8_t* a, const uint8_t* b) noexcept {
  const float32x4_t a0 = LoadBeVec4(a + 0);
  const float32x4_t a1 = LoadBeVec4(a + 16);
  const float32x4_t a2 = LoadBeVec4(a + 32);
  const float32x4_t b0 = LoadBeVec4(b + 0);
  const float32x4_t b1 = LoadBeVec4(b + 16);
  const float32x4_t b2 = LoadBeVec4(b + 32);
  alignas(16) static constexpr float kRow3[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  const float32x4_t b3 = vld1q_f32(kRow3);

  float32x4_t o0 = vmulq_laneq_f32(b0, a0, 0);
  float32x4_t o1 = vmulq_laneq_f32(b0, a1, 0);
  float32x4_t o2 = vmulq_laneq_f32(b0, a2, 0);

  o0 = vfmaq_laneq_f32(o0, b1, a0, 1);
  o1 = vfmaq_laneq_f32(o1, b1, a1, 1);
  o2 = vfmaq_laneq_f32(o2, b1, a2, 1);

  o0 = vfmaq_laneq_f32(o0, b2, a0, 2);
  o1 = vfmaq_laneq_f32(o1, b2, a1, 2);
  o2 = vfmaq_laneq_f32(o2, b2, a2, 2);

  o0 = vfmaq_laneq_f32(o0, b3, a0, 3);
  o1 = vfmaq_laneq_f32(o1, b3, a1, 3);
  o2 = vfmaq_laneq_f32(o2, b3, a2, 3);

  StoreBeVec4(dst + 0, o0);
  StoreBeVec4(dst + 16, o1);
  StoreBeVec4(dst + 32, o2);
}

[[gnu::always_inline]] inline void Mat3x4MulHost(float out[12], const float a[12], const float b[12]) noexcept {
  const float32x4_t a0 = vld1q_f32(a + 0);
  const float32x4_t a1 = vld1q_f32(a + 4);
  const float32x4_t a2 = vld1q_f32(a + 8);
  const float32x4_t b0 = vld1q_f32(b + 0);
  const float32x4_t b1 = vld1q_f32(b + 4);
  const float32x4_t b2 = vld1q_f32(b + 8);
  alignas(16) static constexpr float kRow3[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  const float32x4_t b3 = vld1q_f32(kRow3);

  float32x4_t o0 = vmulq_laneq_f32(b0, a0, 0);
  float32x4_t o1 = vmulq_laneq_f32(b0, a1, 0);
  float32x4_t o2 = vmulq_laneq_f32(b0, a2, 0);

  o0 = vfmaq_laneq_f32(o0, b1, a0, 1);
  o1 = vfmaq_laneq_f32(o1, b1, a1, 1);
  o2 = vfmaq_laneq_f32(o2, b1, a2, 1);

  o0 = vfmaq_laneq_f32(o0, b2, a0, 2);
  o1 = vfmaq_laneq_f32(o1, b2, a1, 2);
  o2 = vfmaq_laneq_f32(o2, b2, a2, 2);

  o0 = vfmaq_laneq_f32(o0, b3, a0, 3);
  o1 = vfmaq_laneq_f32(o1, b3, a1, 3);
  o2 = vfmaq_laneq_f32(o2, b3, a2, 3);

  vst1q_f32(out + 0, o0);
  vst1q_f32(out + 4, o1);
  vst1q_f32(out + 8, o2);
}

[[gnu::always_inline]] inline void LoadMat3x4Host(float out[12], const uint8_t* src) noexcept {
  vst1q_f32(out + 0, LoadBeVec4(src + 0));
  vst1q_f32(out + 4, LoadBeVec4(src + 16));
  vst1q_f32(out + 8, LoadBeVec4(src + 32));
}

[[gnu::always_inline]] inline void StoreMat3x4Host(uint8_t* dst, const float m[12]) noexcept {
  StoreBeVec4(dst + 0, vld1q_f32(m + 0));
  StoreBeVec4(dst + 16, vld1q_f32(m + 4));
  StoreBeVec4(dst + 32, vld1q_f32(m + 8));
}
#else
inline void LoadMat3x4Host(float out[12], const uint8_t* src) noexcept {
  for (int i = 0; i < 12; ++i) out[i] = LoadBeF32Ptr(src + i * 4);
}

inline void StoreMat3x4Host(uint8_t* dst, const float m[12]) noexcept {
  for (int i = 0; i < 12; ++i) StoreBeF32Ptr(dst + i * 4, m[i]);
}

inline void Mat3x4MulHost(float out[12], const float a[12], const float b[12]) noexcept {
  float r[12];
  for (int row = 0; row < 3; ++row) {
    const float ax = a[row * 4 + 0];
    const float ay = a[row * 4 + 1];
    const float az = a[row * 4 + 2];
    const float aw = a[row * 4 + 3];
    for (int col = 0; col < 4; ++col) {
      float acc = ax * b[0 * 4 + col];
      acc = std::fmaf(ay, b[1 * 4 + col], acc);
      acc = std::fmaf(az, b[2 * 4 + col], acc);
      if (col == 3) acc = std::fmaf(aw, 1.0f, acc);
      r[row * 4 + col] = acc;
    }
  }
  std::memcpy(out, r, sizeof(r));
}

inline void Mat3x4MulBe(uint8_t* dst, const uint8_t* a, const uint8_t* b) noexcept {
  float fa[12], fb[12], fo[12];
  LoadMat3x4Host(fa, a);
  LoadMat3x4Host(fb, b);
  Mat3x4MulHost(fo, fa, fb);
  StoreMat3x4Host(dst, fo);
}
#endif

// ============================================================================
// 2. 3x4 Affine Matrix Inverse (sub_82239B08)
//    Exact cofactor + FMA order from renut_recomp.59.cpp:16510-16670.
// ============================================================================

inline void Mat3x4InvHost(float out[12], const float m[12]) noexcept {
  const float m00 = m[0], m01 = m[1], m02 = m[2], m03 = m[3];
  const float m10 = m[4], m11 = m[5], m12 = m[6], m13 = m[7];
  const float m20 = m[8], m21 = m[9], m22 = m[10], m23 = m[11];

  const float c4 = std::fmaf(m01, m22, -(m02 * m21));
  const float c3 = std::fmaf(m01, m12, -(m02 * m11));
  const float c1 = std::fmaf(m00, m21, -(m20 * m01));
  const float c2 = std::fmaf(m10, m22, -(m20 * m12));
  const float c9 = std::fmaf(m10, m21, -(m20 * m11));
  const float c5 = std::fmaf(m11, m22, -(m12 * m21));
  const float c8 = std::fmaf(m00, m12, -(m10 * m02));
  const float c6 = std::fmaf(m00, m22, -(m20 * m02));
  const float c31 = std::fmaf(m00, m11, -(m10 * m01));

  const float det = std::fmaf(m20, c3, std::fmaf(m00, c5, -(m10 * c4)));
  const float invDet = 1.0f / det;

  const float r00 = invDet * c5;
  const float r01 = -(invDet * c4);
  const float r02 = invDet * c3;
  const float r10 = -(c2 * invDet);
  const float r11 = c6 * invDet;
  const float r12 = -(c8 * invDet);
  const float r20 = c9 * invDet;
  const float r21 = -(c1 * invDet);
  const float r22 = c31 * invDet;

  const float t0 = -std::fmaf(m03, r00, std::fmaf(m23, r02, m13 * r01));
  const float t1 = -std::fmaf(m03, r10, std::fmaf(m23, r12, m13 * r11));
  const float t2 = -std::fmaf(m03, r20, std::fmaf(m23, r22, m13 * r21));

  out[0] = r00; out[1] = r01; out[2] = r02; out[3] = t0;
  out[4] = r10; out[5] = r11; out[6] = r12; out[7] = t1;
  out[8] = r20; out[9] = r21; out[10] = r22; out[11] = t2;
}

// ============================================================================
// 3. Technique Index Selector (sub_822D6DC0 — 5.8% of Render Thread)
//    Exact logic from renut_recomp.67.cpp:22289-22455.
// ============================================================================

inline uint32_t SelectTechniqueRaw(const uint8_t* base, uint32_t mat_desc_va) noexcept {
  const uint32_t mgr = LoadBe32(base, 0x825A6090u);
  const uint32_t mode = LoadBe32(base, mgr + 68u);
  const uint32_t orig = LoadBe32(base, mat_desc_va + ((mode + 19u) << 2));
  uint32_t res = orig;

  if (base[0x82577D55u] != 0u) [[unlikely]] {
    const uint32_t v104 = LoadBe32(base, mat_desc_va + 104u);
    if (v104 != 0xFFFFFFFFu) res = v104;
    const uint32_t v108 = LoadBe32(base, mat_desc_va + 108u);
    if (v108 != 0xFFFFFFFFu) res = v108;
    return res;
  }

  bool took128 = false;
  const uint32_t v128 = LoadBe32(base, mat_desc_va + 128u);
  if (v128 != 0xFFFFFFFFu && LoadBe32(base, 0x82577D68u) != 0u) {
    res = v128;
    took128 = true;
  }
  const uint32_t v124 = LoadBe32(base, mat_desc_va + 124u);
  if (v124 != 0xFFFFFFFFu && !took128 && LoadBe32(base, 0x82577D64u) != 0u) {
    res = v124;
  }
  if (res != orig) return res;
  if (LoadBe32(base, 0x82577D58u) == 0u) return res;

  const uint32_t v112 = LoadBe32(base, mat_desc_va + 112u);
  if (v112 != 0xFFFFFFFFu && LoadBe32(base, 0x82577D5Cu) != 0u) res = v112;
  const uint32_t v116 = LoadBe32(base, mat_desc_va + 116u);
  if (v116 != 0xFFFFFFFFu && LoadBe32(base, 0x82577D60u) != 0u) res = v116;
  const uint32_t v120 = LoadBe32(base, mat_desc_va + 120u);
  if (v120 != 0xFFFFFFFFu) res = v120;
  return res;
}

inline uint32_t GetMaterialPassCount(const uint8_t* base, uint32_t mat_va) noexcept {
  const uint32_t m16 = LoadBe32(base, mat_va + 16u);
  if (!m16) return 0u;
  const uint32_t m28 = LoadBe32(base, m16 + 28u);
  const uint32_t desc = m28 + 8u;
  const uint32_t tech_idx = SelectTechniqueRaw(base, desc);
  const uint32_t tech_arr = LoadBe32(base, desc + 44u);
  return LoadBe32(base, tech_arr + tech_idx * 44u + 28u);
}

// Inline fixed-size vector copy helpers (avoid PLT memmove calls on ARM64 Switch).
[[gnu::always_inline]] inline void CopyFixed4(uint8_t* dst, const uint8_t* src) noexcept {
  uint32_t v;
  std::memcpy(&v, src, 4u);
  std::memcpy(dst, &v, 4u);
}

[[gnu::always_inline]] inline void CopyFixed16(uint8_t* dst, const uint8_t* src) noexcept {
#if defined(__aarch64__)
  vst1q_u8(dst, vld1q_u8(src));
#else
  std::memcpy(dst, src, 16u);
#endif
}

[[gnu::always_inline]] inline void CopyFixed32(uint8_t* dst, const uint8_t* src) noexcept {
#if defined(__aarch64__)
  const uint8x16_t v0 = vld1q_u8(src + 0);
  const uint8x16_t v1 = vld1q_u8(src + 16);
  vst1q_u8(dst + 0, v0);
  vst1q_u8(dst + 16, v1);
#else
  std::memcpy(dst, src, 32u);
#endif
}

[[gnu::always_inline]] inline void CopyFixed48(uint8_t* dst, const uint8_t* src) noexcept {
#if defined(__aarch64__)
  const uint8x16_t v0 = vld1q_u8(src + 0);
  const uint8x16_t v1 = vld1q_u8(src + 16);
  const uint8x16_t v2 = vld1q_u8(src + 32);
  vst1q_u8(dst + 0, v0);
  vst1q_u8(dst + 16, v1);
  vst1q_u8(dst + 32, v2);
#else
  std::memcpy(dst, src, 48u);
#endif
}

[[gnu::always_inline]] inline void CopyFixed64(uint8_t* dst, const uint8_t* src) noexcept {
#if defined(__aarch64__)
  const uint8x16_t v0 = vld1q_u8(src + 0);
  const uint8x16_t v1 = vld1q_u8(src + 16);
  const uint8x16_t v2 = vld1q_u8(src + 32);
  const uint8x16_t v3 = vld1q_u8(src + 48);
  vst1q_u8(dst + 0, v0);
  vst1q_u8(dst + 16, v1);
  vst1q_u8(dst + 32, v2);
  vst1q_u8(dst + 48, v3);
#else
  std::memcpy(dst, src, 64u);
#endif
}

[[gnu::always_inline]] inline void CopyFixed176(uint8_t* dst, const uint8_t* src) noexcept {
#if defined(__aarch64__)
  CopyFixed64(dst + 0, src + 0);
  CopyFixed64(dst + 64, src + 64);
  CopyFixed48(dst + 128, src + 128);
#else
  std::memcpy(dst, src, 176u);
#endif
}

[[gnu::always_inline]] inline void CopyBytesFast(uint8_t* dst, const uint8_t* src, uint32_t sz) noexcept {
  if (sz == 16u) {
    CopyFixed16(dst, src);
  } else if (sz == 48u) {
    CopyFixed48(dst, src);
  } else if (sz == 64u) {
    CopyFixed64(dst, src);
  } else if (sz == 4u) {
    CopyFixed4(dst, src);
  } else if (sz == 12u) {
    uint64_t a;
    uint32_t b;
    std::memcpy(&a, src, 8u);
    std::memcpy(&b, src + 8, 4u);
    std::memcpy(dst, &a, 8u);
    std::memcpy(dst + 8, &b, 4u);
  } else if (sz != 0u) {
    std::memcpy(dst, src, sz);
  }
}

// ============================================================================
// 4. Material Param Copy (sub_822DADC0 — 1.2% of Render Thread)
// ============================================================================

inline uint32_t MaterialParamCopyRaw(uint8_t* base, uint32_t self_va, uint32_t dst_va, uint32_t mat_data_va) noexcept {
  uint32_t offset = LoadBe32(base, self_va + 12u);
  const uint32_t data_base = LoadBe32(base, mat_data_va + 12u);
  uint32_t p;
  if (offset == 0xFFFFFFFFu) [[unlikely]] {
    uint32_t idx = LoadBe32(base, self_va + 8u);
    p = data_base;
    while (idx != 0u) {
      const uint32_t extra = (LoadBe32(base, p + 32u) & 1u) ? LoadBe32(base, p + 36u) : 0u;
      const uint32_t n8 = LoadBe32(base, p + 40u) << 3;
      p = p + n8 + extra + 52u;
      --idx;
    }
    offset = p - data_base;
    const uint32_t sz = LoadBe32(base, p + 36u);
    StoreBe32(base, self_va + 12u, offset);
    StoreBe32(base, self_va + 16u, sz);
    rex::memory::MarkStoreCards(self_va + 12u, 8u);
  } else {
    p = data_base + offset;
  }

  const uint32_t sz = LoadBe32(base, self_va + 16u);
  if (sz != 0u) {
    CopyBytesFast(base + dst_va, base + p + 52u, sz);
    rex::memory::MarkStoreCards(dst_va, sz);
  }
  return sz >> 2;
}

// ============================================================================
// 5. Material Pass Apply (sub_822D6178 + sub_822D5C28 + sub_822D91F0 + sub_822D8A20)
// ============================================================================

inline void CopyParamDirtyRangeRaw(uint8_t* base, uint32_t param_va, uint32_t src_va) noexcept {
  if (param_va == 0xBAADF00Du || !IsValidGuestPtr(param_va) || !IsValidGuestPtr(src_va)) return;
  const uint32_t flags = LoadBe32(base, param_va + 32u);
  const uint32_t sz = LoadBe32(base, param_va + 36u);
  const uint8_t* const src = base + src_va;
  if ((flags & 1u) != 0u && sz != 0u) {
    CopyBytesFast(base + param_va + 52u, src, sz);
    rex::memory::MarkStoreCards(param_va + 52u, sz);
  }
  const uint32_t list_va = param_va + 52u + ((flags & 1u) ? sz : 0u);
  const uint32_t count = LoadBe32(base, param_va + 40u);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t node = LoadBe32(base, list_va + i * 8u);
    const uint32_t off = LoadBe32(base, list_va + i * 8u + 4u);
    if (sz != 0u) {
      CopyBytesFast(base + node + off + 32u, src, sz);
      rex::memory::MarkStoreCards(node + off + 32u, sz);
    }
    const uint32_t cur_lo = LoadBe32(base, node + 4u);
    const uint32_t cur_hi = LoadBe32(base, node + 8u);
    const uint32_t end_off = off + sz;
    bool hdr_dirty = false;
    if (off < cur_lo) {
      StoreBe32(base, node + 4u, off);
      hdr_dirty = true;
    }
    if (end_off > cur_hi) {
      StoreBe32(base, node + 8u, end_off);
      hdr_dirty = true;
    }
    if (hdr_dirty) rex::memory::MarkStoreCards(node + 4u, 8u);
  }
}

inline void CopyParamNoSelfRaw(uint8_t* base, uint32_t param_va, uint32_t src_va) noexcept {
  const uint32_t flags = LoadBe32(base, param_va + 32u);
  const uint32_t sz = LoadBe32(base, param_va + 36u);
  const uint32_t list_va = param_va + 52u + ((flags & 1u) ? sz : 0u);
  const uint32_t count = LoadBe32(base, param_va + 40u);
  const uint8_t* const src = base + src_va;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t node = LoadBe32(base, list_va + i * 8u);
    const uint32_t off = LoadBe32(base, list_va + i * 8u + 4u);
    if (sz != 0u) {
      CopyBytesFast(base + node + off + 32u, src, sz);
      rex::memory::MarkStoreCards(node + off + 32u, sz);
    }
    const uint32_t cur_lo = LoadBe32(base, node + 4u);
    const uint32_t cur_hi = LoadBe32(base, node + 8u);
    const uint32_t end_off = off + sz;
    bool hdr_dirty = false;
    if (off < cur_lo) {
      StoreBe32(base, node + 4u, off);
      hdr_dirty = true;
    }
    if (end_off > cur_hi) {
      StoreBe32(base, node + 8u, end_off);
      hdr_dirty = true;
    }
    if (hdr_dirty) rex::memory::MarkStoreCards(node + 4u, 8u);
  }
}

template <uint32_t kFixedBytes>
inline void CopyParamFixedRaw(uint8_t* base, uint32_t param_va, uint32_t src_va) noexcept {
  const uint32_t flags = LoadBe32(base, param_va + 32u);
  const uint32_t list_va = param_va + 52u + ((flags & 1u) ? LoadBe32(base, param_va + 36u) : 0u);
  const uint32_t count = LoadBe32(base, param_va + 40u);
  const uint8_t* const src = base + src_va;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t node = LoadBe32(base, list_va + i * 8u);
    const uint32_t off = LoadBe32(base, list_va + i * 8u + 4u);
    uint8_t* const dst = base + node + off + 32u;
    if constexpr (kFixedBytes == 64u) {
      CopyFixed64(dst, src);
    } else if constexpr (kFixedBytes == 16u) {
      CopyFixed16(dst, src);
    } else {
      std::memcpy(dst, src, kFixedBytes);
    }
    rex::memory::MarkStoreCards(node + off + 32u, kFixedBytes);
    const uint32_t cur_lo = LoadBe32(base, node + 4u);
    const uint32_t cur_hi = LoadBe32(base, node + 8u);
    const uint32_t end_off = off + kFixedBytes;
    bool hdr_dirty = false;
    if (off < cur_lo) {
      StoreBe32(base, node + 4u, off);
      hdr_dirty = true;
    }
    if (end_off > cur_hi) {
      StoreBe32(base, node + 8u, end_off);
      hdr_dirty = true;
    }
    if (hdr_dirty) rex::memory::MarkStoreCards(node + 4u, 8u);
  }
}

inline void CopyParamDirtyRange4ValRaw(uint8_t* base, uint32_t param_va, uint32_t val) noexcept {
  if (param_va == 0xBAADF00Du || !IsValidGuestPtr(param_va)) return;
  const uint32_t flags = LoadBe32(base, param_va + 32u);
  const uint32_t sz = LoadBe32(base, param_va + 36u);
  if (sz != 4u) return;
  if ((flags & 1u) != 0u) {
    StoreBe32(base, param_va + 52u, val);
    rex::memory::MarkStoreCards(param_va + 52u, 4u);
  }
  const uint32_t list_va = param_va + 52u + ((flags & 1u) ? 4u : 0u);
  const uint32_t count = LoadBe32(base, param_va + 40u);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t node = LoadBe32(base, list_va + i * 8u);
    const uint32_t off = LoadBe32(base, list_va + i * 8u + 4u);
    StoreBe32(base, node + off + 32u, val);
    rex::memory::MarkStoreCards(node + off + 32u, 4u);
    const uint32_t cur_lo = LoadBe32(base, node + 4u);
    const uint32_t cur_hi = LoadBe32(base, node + 8u);
    const uint32_t end_off = off + 4u;
    bool hdr_dirty = false;
    if (off < cur_lo) {
      StoreBe32(base, node + 4u, off);
      hdr_dirty = true;
    }
    if (end_off > cur_hi) {
      StoreBe32(base, node + 8u, end_off);
      hdr_dirty = true;
    }
    if (hdr_dirty) rex::memory::MarkStoreCards(node + 4u, 8u);
  }
}

inline void SetTransformPackRaw(uint8_t* base, uint32_t mat_pack_va) noexcept {
  const uint32_t g = LoadBe32(base, 0x825A85B8u);
  if (const uint32_t p = LoadBe32(base, g + 100u); p != 0u)
    CopyParamNoSelfRaw(base, p, mat_pack_va + 0u);
  if (const uint32_t p = LoadBe32(base, g + 108u); p != 0u)
    CopyParamNoSelfRaw(base, p, mat_pack_va + 48u);
  if (const uint32_t p = LoadBe32(base, g + 124u); p != 0u)
    CopyParamFixedRaw<64u>(base, p, mat_pack_va + 96u);
  if (const uint32_t p = LoadBe32(base, g + 104u); p != 0u)
    CopyParamFixedRaw<16u>(base, p, mat_pack_va + 160u);
  if (const uint32_t p = LoadBe32(base, g + 228u); p != 0u) {
    const uint32_t v = static_cast<uint32_t>(rex::ppc::fctidz(static_cast<double>(LoadBeF32(base, mat_pack_va + 172u))));
    CopyParamDirtyRange4ValRaw(base, p, v);
  }
}

inline void SetTexParamRaw(PPCContext& ctx, uint8_t* base, uint32_t param_va, uint32_t src_va) {
  const uint32_t flags = LoadBe32(base, param_va + 32u);
  if ((flags & 4u) != 0u) {
    const uint32_t want = LoadBe32(base, src_va);
    if (LoadBe32(base, param_va + 52u) != want) {
      GuestStackFrameGuard fg(ctx, 112u);
      ctx.r3.u64 = param_va + 52u;
      ctx.r4.u64 = src_va;
      sub_82081670(ctx, base);
    }
  } else {
    const uint32_t val = LoadBe32(base, src_va);
    if (LoadBe32(base, param_va + 52u) != val) {
      StoreBe32(base, param_va + 52u, val);
      rex::memory::MarkStoreCards(param_va + 52u, 4u);
    }
  }
  const uint32_t flags2 = LoadBe32(base, param_va + 32u);
  const uint32_t list_va = param_va + 52u + ((flags2 & 1u) ? LoadBe32(base, param_va + 36u) : 0u);
  const uint32_t count = LoadBe32(base, param_va + 40u);
  const uint32_t val = LoadBe32(base, src_va);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t node = LoadBe32(base, list_va + i * 8u);
    const uint32_t off = LoadBe32(base, list_va + i * 8u + 4u);
    if (LoadBe32(base, node + off + 32u) != val) {
      StoreBe32(base, node + off + 32u, val);
      rex::memory::MarkStoreCards(node + off + 32u, 4u);
    }
    const uint32_t cur_lo = LoadBe32(base, node + 4u);
    const uint32_t cur_hi = LoadBe32(base, node + 8u);
    const uint32_t end_off = off + 4u;
    if (off < cur_lo) {
      StoreBe32(base, node + 4u, off);
      rex::memory::MarkStoreCards(node + 4u, 4u);
    }
    if (end_off > cur_hi) {
      StoreBe32(base, node + 8u, end_off);
      rex::memory::MarkStoreCards(node + 8u, 4u);
    }
  }
}

inline void SetMatTexParamDirtyRaw(PPCContext& ctx, uint8_t* base, uint32_t mat_va, uint32_t param_va,
                                   uint32_t src_va) {
  const uint32_t m16 = LoadBe32(base, mat_va + 16u);
  const uint32_t m28 = LoadBe32(base, m16 + 28u);
  if (param_va != 0u) {
    SetTexParamRaw(ctx, base, param_va, src_va);
  }
  StoreBe32(base, m28 + 64u, 1u);
  rex::memory::MarkStoreCards(m28 + 64u, 4u);
}

inline void SetMatParamRaw(uint8_t* base, uint32_t mat_obj, uint32_t param_va, uint32_t src_va) noexcept {
  const uint32_t m16 = LoadBe32(base, mat_obj + 16u);
  const uint32_t m28 = LoadBe32(base, m16 + 28u);
  if (param_va != 0u) {
    CopyParamDirtyRangeRaw(base, param_va, src_va);
  }
  StoreBe32(base, m28 + 64u, 1u);
  rex::memory::MarkStoreCards(m28 + 64u, 4u);
}

inline bool UploadShaderConstantsRangeRaw(uint8_t* base, uint32_t obj_va, uint32_t is_pixel,
                                          uint32_t start_b, uint32_t end_b) noexcept {
  if (!juiced2::d3d::Active() || !IsValidGuestPtr(obj_va)) return false;
  const uint32_t dev = ActiveDeviceVa(base);
  const uint32_t base_reg = LoadBe32(base, obj_va + 12u);
  const uint32_t buf = LoadBe32(base, obj_va + 8u);
  if (!dev || !IsValidGuestPtr(buf)) return false;
  const uint32_t start_vec = (start_b >> 4) & 0xFFFFFFFCu;
  const uint32_t end_vec = (((end_b + 15u) >> 4) + 3u) & 0xFFFFFFFCu;
  const uint32_t vec_count = end_vec - start_vec;
  const uint32_t start_reg = base_reg + start_vec;
  if (vec_count == 0u || (vec_count & 3u) != 0u || start_reg >= 256u || start_reg + vec_count > 256u) return false;
  const uint32_t src_va = (buf + ((start_vec + 2u) << 4)) & ~0xFu;
  if (!IsValidGuestPtr(src_va)) return false;
  return juiced2::d3d::UploadShaderConstants(dev, is_pixel, start_reg, vec_count, base + src_va, CompareConstantsOn());
}

inline bool UploadShaderConstantsRaw(uint8_t* base, uint32_t obj_va, uint32_t is_pixel) noexcept {
  if (!IsValidGuestPtr(obj_va)) return false;
  const uint32_t buf = LoadBe32(base, obj_va + 8u);
  if (!IsValidGuestPtr(buf)) return false;
  return UploadShaderConstantsRangeRaw(base, obj_va, is_pixel, LoadBe32(base, buf + 4u), LoadBe32(base, buf + 8u));
}

// Forward declarations for recursive material expression evaluator
// (sub_822DABD8 / 822DADC0 / 822DAEF8 / 822DAF90 / 822DB438 / 822DB580 / 822DBC98 / 822DC268 / 822DC3B0).
inline uint32_t GlobalMatParamCopyRaw(uint8_t* base, uint32_t self_va, uint32_t dst_va) noexcept {
  uint32_t g = LoadBe32(base, 0x825A85B8u);
  if (g != 0u) {
    AtomicAddBe32(base, g + 4u, 1);
    if (LoadBe32(base, g + 4u) == 0xFFFFFFFFu) [[unlikely]] {
      AtomicAddBe32(base, g + 4u, -1);
      g = 0u;
    }
  }
  uint32_t p = LoadBe32(base, g + 32u);
  uint32_t idx = LoadBe32(base, self_va + 8u);
  while (idx != 0u) {
    const uint32_t extra = (LoadBe32(base, p + 32u) & 1u) ? LoadBe32(base, p + 36u) : 0u;
    const uint32_t n8 = LoadBe32(base, p + 40u) << 3;
    p = p + n8 + extra + 52u;
    --idx;
  }
  if (LoadBe32(base, self_va + 12u) != p) [[unlikely]] {
    StoreBe32(base, self_va + 12u, p);
    rex::memory::MarkStoreCards(self_va + 12u, 4u);
  }
  if (g != 0u) AtomicAddBe32(base, g + 4u, -1);
  const uint32_t sz = LoadBe32(base, p + 36u);
  if (sz != 0u) {
    CopyBytesFast(base + dst_va, base + p + 52u, sz);
    rex::memory::MarkStoreCards(dst_va, sz);
  }
  return sz >> 2;
}

static bool EvalMatExprToHost(PPCContext& ctx, uint8_t* base, uint32_t expr_va, uint32_t out[16],
                              uint32_t mat_desc_va, uint32_t& out_words);

static uint32_t EvalMatExprToGuest(PPCContext& ctx, uint8_t* base, uint32_t expr_va, uint32_t dst_va,
                                   uint32_t mat_desc_va) {
  const uint32_t fn = LoadBe32(base, LoadBe32(base, expr_va) + 4u);
  if (fn == 0x822DADC0u) {
    return MaterialParamCopyRaw(base, expr_va, dst_va, mat_desc_va) << 2;
  }
  if (fn == 0x822DAF90u) {
    StoreBe32(base, dst_va, LoadBe32(base, expr_va + 8u));
    rex::memory::MarkStoreCards(dst_va, 4u);
    return 4u;
  }
  if (fn == 0x822DABD8u) {
    return GlobalMatParamCopyRaw(base, expr_va, dst_va) << 2;
  }
  if (fn == 0x822DAEF8u) {
    uint32_t cond_buf[16];
    uint32_t cond_words = 0u;
    uint32_t cond_val = 0u;
    const uint32_t cond_obj = LoadBe32(base, expr_va + 8u);
    if (EvalMatExprToHost(ctx, base, cond_obj, cond_buf, mat_desc_va, cond_words) && cond_words >= 1u) {
      cond_val = cond_buf[0];
    } else {
      GuestStackFrameGuard fg(ctx, 128u);
      const uint32_t tmp_va = fg.sp() + 80u;
      ctx.r3.u64 = cond_obj;
      ctx.r4.u64 = tmp_va;
      ctx.r5.u64 = mat_desc_va;
      CallGuestIndirect(ctx, base, LoadBe32(base, LoadBe32(base, cond_obj) + 4u));
      cond_val = LoadBe32(base, tmp_va);
    }
    const uint32_t branch = LoadBe32(base, expr_va + (cond_val ? 12u : 16u));
    return EvalMatExprToGuest(ctx, base, branch, dst_va, mat_desc_va);
  }
  uint32_t a[16], b[16];
  uint32_t na = 0u, nb = 0u;
  if (fn == 0x822DB438u) {
    if (EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) &&
        EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) &&
        na <= 4u && na <= nb) {
      uint32_t res = 1u;
      for (uint32_t k = 0; k < na; ++k) {
        if (!(std::bit_cast<float>(a[k]) > std::bit_cast<float>(b[k]))) {
          res = 0u;
          break;
        }
      }
      StoreBe32(base, dst_va, res);
      rex::memory::MarkStoreCards(dst_va, 4u);
      return 4u;
    }
    ctx.r3.u64 = expr_va;
    ctx.r4.u64 = dst_va;
    ctx.r5.u64 = mat_desc_va;
    __imp__sub_822DB438(ctx, base);
    return 4u;
  }
  if (fn == 0x822DC268u) {
    if (EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) &&
        EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) &&
        na <= 4u && na <= nb) {
      uint32_t res = 1u;
      for (uint32_t k = 0; k < na; ++k) {
        if (!(std::bit_cast<float>(a[k]) == std::bit_cast<float>(b[k]))) {
          res = 0u;
          break;
        }
      }
      StoreBe32(base, dst_va, res);
      rex::memory::MarkStoreCards(dst_va, 4u);
      return 4u;
    }
    ctx.r3.u64 = expr_va;
    ctx.r4.u64 = dst_va;
    ctx.r5.u64 = mat_desc_va;
    __imp__sub_822DC268(ctx, base);
    return 4u;
  }
  if (fn == 0x822DC3B0u) {
    if (EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) &&
        EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) &&
        na <= 4u && na <= nb) {
      uint32_t res = 1u;
      for (uint32_t k = 0; k < na; ++k) {
        if (std::bit_cast<float>(a[k]) == std::bit_cast<float>(b[k])) {
          res = 0u;
          break;
        }
      }
      StoreBe32(base, dst_va, res);
      rex::memory::MarkStoreCards(dst_va, 4u);
      return 4u;
    }
    ctx.r3.u64 = expr_va;
    ctx.r4.u64 = dst_va;
    ctx.r5.u64 = mat_desc_va;
    __imp__sub_822DC3B0(ctx, base);
    return 4u;
  }
  if (fn == 0x822DB580u) {
    if (EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) &&
        EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) &&
        na >= 1u && nb >= 1u) {
      const uint32_t res = (a[0] != 0u || b[0] != 0u) ? 1u : 0u;
      StoreBe32(base, dst_va, res);
      rex::memory::MarkStoreCards(dst_va, 4u);
      return 4u;
    }
    ctx.r3.u64 = expr_va;
    ctx.r4.u64 = dst_va;
    ctx.r5.u64 = mat_desc_va;
    __imp__sub_822DB580(ctx, base);
    return 4u;
  }
  if (fn == 0x822DBC98u) {
    if (EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) &&
        EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) &&
        na <= 16u && nb <= 4u) {
      uint32_t n_out = 0u;
      if (na == nb) {
        n_out = na;
        for (uint32_t k = 0; k < n_out; ++k)
          StoreBeF32(base, dst_va + k * 4u, std::bit_cast<float>(a[k]) * std::bit_cast<float>(b[k]));
      } else if (na == 1u) {
        n_out = nb;
        const float sa = std::bit_cast<float>(a[0]);
        for (uint32_t k = 0; k < n_out; ++k) StoreBeF32(base, dst_va + k * 4u, std::bit_cast<float>(b[k]) * sa);
      } else if (nb == 1u) {
        n_out = na;
        const float sb = std::bit_cast<float>(b[0]);
        for (uint32_t k = 0; k < n_out; ++k) StoreBeF32(base, dst_va + k * 4u, std::bit_cast<float>(a[k]) * sb);
      }
      if (n_out != 0u) rex::memory::MarkStoreCards(dst_va, n_out * 4u);
      return n_out * 4u;
    }
    ctx.r3.u64 = expr_va;
    ctx.r4.u64 = dst_va;
    ctx.r5.u64 = mat_desc_va;
    __imp__sub_822DBC98(ctx, base);
    return ctx.r3.u32 * 4u;
  }
  ctx.r3.u64 = expr_va;
  ctx.r4.u64 = dst_va;
  ctx.r5.u64 = mat_desc_va;
  CallGuestIndirect(ctx, base, fn);
  return 0xFFFFFFFFu;
}

static bool EvalMatExprToHost(PPCContext& ctx, uint8_t* base, uint32_t expr_va, uint32_t out[16],
                              uint32_t mat_desc_va, uint32_t& out_words) {
  const uint32_t fn = LoadBe32(base, LoadBe32(base, expr_va) + 4u);
  if (fn == 0x822DAF90u) {
    out[0] = LoadBe32(base, expr_va + 8u);
    out_words = 1u;
    return true;
  }
  if (fn == 0x822DADC0u) {
    uint32_t offset = LoadBe32(base, expr_va + 12u);
    const uint32_t data_base = LoadBe32(base, mat_desc_va + 12u);
    uint32_t p;
    if (offset == 0xFFFFFFFFu) [[unlikely]] {
      uint32_t idx = LoadBe32(base, expr_va + 8u);
      p = data_base;
      while (idx != 0u) {
        const uint32_t extra = (LoadBe32(base, p + 32u) & 1u) ? LoadBe32(base, p + 36u) : 0u;
        const uint32_t n8 = LoadBe32(base, p + 40u) << 3;
        p = p + n8 + extra + 52u;
        --idx;
      }
      offset = p - data_base;
      const uint32_t sz = LoadBe32(base, p + 36u);
      StoreBe32(base, expr_va + 12u, offset);
      StoreBe32(base, expr_va + 16u, sz);
      rex::memory::MarkStoreCards(expr_va + 12u, 8u);
    } else {
      p = data_base + offset;
    }
    const uint32_t sz = LoadBe32(base, expr_va + 16u);
    if (sz > 64u) return false;
    out_words = sz >> 2;
    for (uint32_t k = 0; k < out_words; ++k) out[k] = LoadBe32(base, p + 52u + k * 4u);
    return true;
  }
  if (fn == 0x822DABD8u) {
    uint32_t g = LoadBe32(base, 0x825A85B8u);
    if (g != 0u) {
      AtomicAddBe32(base, g + 4u, 1);
      if (LoadBe32(base, g + 4u) == 0xFFFFFFFFu) [[unlikely]] {
        AtomicAddBe32(base, g + 4u, -1);
        g = 0u;
      }
    }
    uint32_t p = LoadBe32(base, g + 32u);
    uint32_t idx = LoadBe32(base, expr_va + 8u);
    while (idx != 0u) {
      const uint32_t extra = (LoadBe32(base, p + 32u) & 1u) ? LoadBe32(base, p + 36u) : 0u;
      const uint32_t n8 = LoadBe32(base, p + 40u) << 3;
      p = p + n8 + extra + 52u;
      --idx;
    }
    if (LoadBe32(base, expr_va + 12u) != p) [[unlikely]] {
      StoreBe32(base, expr_va + 12u, p);
      rex::memory::MarkStoreCards(expr_va + 12u, 4u);
    }
    if (g != 0u) AtomicAddBe32(base, g + 4u, -1);
    const uint32_t sz = LoadBe32(base, p + 36u);
    if (sz > 64u) return false;
    out_words = sz >> 2;
    for (uint32_t k = 0; k < out_words; ++k) out[k] = LoadBe32(base, p + 52u + k * 4u);
    return true;
  }
  uint32_t a[16], b[16];
  uint32_t na = 0u, nb = 0u;
  if (fn == 0x822DB438u) {
    if (!EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) ||
        !EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) ||
        na > 4u || na > nb) {
      return false;
    }
    uint32_t res = 1u;
    for (uint32_t k = 0; k < na; ++k) {
      if (!(std::bit_cast<float>(a[k]) > std::bit_cast<float>(b[k]))) {
        res = 0u;
        break;
      }
    }
    out[0] = res;
    out_words = 1u;
    return true;
  }
  if (fn == 0x822DC268u) {
    if (!EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) ||
        !EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) ||
        na > 4u || na > nb) {
      return false;
    }
    uint32_t res = 1u;
    for (uint32_t k = 0; k < na; ++k) {
      if (!(std::bit_cast<float>(a[k]) == std::bit_cast<float>(b[k]))) {
        res = 0u;
        break;
      }
    }
    out[0] = res;
    out_words = 1u;
    return true;
  }
  if (fn == 0x822DC3B0u) {
    if (!EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) ||
        !EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) ||
        na > 4u || na > nb) {
      return false;
    }
    uint32_t res = 1u;
    for (uint32_t k = 0; k < na; ++k) {
      if (std::bit_cast<float>(a[k]) == std::bit_cast<float>(b[k])) {
        res = 0u;
        break;
      }
    }
    out[0] = res;
    out_words = 1u;
    return true;
  }
  if (fn == 0x822DB580u) {
    if (!EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) ||
        !EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) ||
        na < 1u || nb < 1u) {
      return false;
    }
    out[0] = (a[0] != 0u || b[0] != 0u) ? 1u : 0u;
    out_words = 1u;
    return true;
  }
  if (fn == 0x822DBC98u) {
    if (!EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), a, mat_desc_va, na) ||
        !EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 12u), b, mat_desc_va, nb) ||
        na > 16u || nb > 4u) {
      return false;
    }
    if (na == nb) {
      out_words = na;
      for (uint32_t k = 0; k < na; ++k)
        out[k] = std::bit_cast<uint32_t>(std::bit_cast<float>(a[k]) * std::bit_cast<float>(b[k]));
    } else if (na == 1u) {
      out_words = nb;
      const float sa = std::bit_cast<float>(a[0]);
      for (uint32_t k = 0; k < nb; ++k) out[k] = std::bit_cast<uint32_t>(std::bit_cast<float>(b[k]) * sa);
    } else if (nb == 1u) {
      out_words = na;
      const float sb = std::bit_cast<float>(b[0]);
      for (uint32_t k = 0; k < na; ++k) out[k] = std::bit_cast<uint32_t>(std::bit_cast<float>(a[k]) * sb);
    } else {
      out_words = 0u;
    }
    return true;
  }
  if (fn == 0x822DAEF8u) {
    uint32_t cond_buf[16];
    uint32_t cond_words = 0u;
    if (!EvalMatExprToHost(ctx, base, LoadBe32(base, expr_va + 8u), cond_buf, mat_desc_va, cond_words) ||
        cond_words < 1u) {
      return false;
    }
    const uint32_t branch = LoadBe32(base, expr_va + (cond_buf[0] ? 12u : 16u));
    return EvalMatExprToHost(ctx, base, branch, out, mat_desc_va, out_words);
  }
  GuestStackFrameGuard fg(ctx, 144u);
  const uint32_t tmp_va = fg.sp() + 64u;
  ctx.r3.u64 = expr_va;
  ctx.r4.u64 = tmp_va;
  ctx.r5.u64 = mat_desc_va;
  CallGuestIndirect(ctx, base, fn);
  const uint32_t w = ctx.r3.u32;
  if (w > 16u) return false;
  out_words = w;
  for (uint32_t k = 0; k < w; ++k) out[k] = LoadBe32(base, tmp_va + k * 4u);
  return true;
}

inline void ApplyRenderStatesRaw(PPCContext& ctx, uint8_t* base, uint32_t obj_va) {
  const uint32_t buf = LoadBe32(base, obj_va + 8u);
  const uint32_t start_idx = LoadBe32(base, buf + 4u) >> 3;
  const uint32_t end_idx = (LoadBe32(base, buf + 8u) + 7u) >> 3;
  if (start_idx >= end_idx) return;
  uint32_t p = buf + ((start_idx + 4u) << 3);
  uint32_t glob = LoadBe32(base, 0x825A85B4u);
  const bool direct = juiced2::d3d::Active();
  for (uint32_t i = start_idx; i < end_idx; ++i, p += 8u) {
    const uint32_t r10 = LoadBe32(base, p);
    const uint32_t val = LoadBe32(base, p + 4u);
    const uint32_t cache_va = glob + ((r10 + 99u) << 2);
    if (LoadBe32(base, cache_va) == val) continue;
    StoreBe32(base, cache_va, val);
    rex::memory::MarkStoreCards(cache_va, 4u);
    const uint32_t dev = LoadBe32(base, glob + 2020u);
    if (direct && (r10 & 3u) == 0u && (r10 >> 2) < 101u) [[likely]] {
      juiced2::d3d::SetRenderState(dev, r10 >> 2, val);
    } else {
      const uint32_t fn = LoadBe32(base, dev + r10 + 64u);
      ctx.r3.u64 = dev;
      ctx.r4.u64 = val;
      CallGuestIndirect(ctx, base, fn);
      glob = LoadBe32(base, 0x825A85B4u);
    }
  }
}

inline void ApplyShaderRaw(PPCContext& ctx, uint8_t* base, uint32_t obj_va) {
  const uint32_t param = LoadBe32(base, obj_va + 8u);
  const uint32_t mgr = LoadBe32(base, 0x825A85B8u);
  const uint32_t is_ps = LoadBe32(base, obj_va + 12u);
  const uint32_t idx = LoadBe32(base, param + 32u);
  if (is_ps == 0u) {
    if (LoadBe32(base, 0x824AE760u) == idx) return;
    StoreBe32(base, 0x824AE760u, idx);
    const uint32_t tbl = LoadBe32(base, LoadBe32(base, mgr + 8u) + 0u);
    const uint32_t shader = LoadBe32(base, tbl + (idx << 2));
    const uint32_t dev = ActiveDeviceVa(base);
    if (juiced2::d3d::Active()) [[likely]] {
      juiced2::d3d::SetVertexShader(dev, shader);
    } else {
      ctx.r3.u64 = dev;
      ctx.r4.u64 = shader;
      sub_82392658(ctx, base);
    }
  } else {
    if (LoadBe32(base, 0x824AE764u) == idx) return;
    StoreBe32(base, 0x824AE764u, idx);
    uint32_t shader = 0u;
    if (idx != 0xFFFFFFFFu) {
      const uint32_t tbl = LoadBe32(base, LoadBe32(base, mgr + 8u) + 12u);
      shader = LoadBe32(base, tbl + (idx << 2));
    }
    const uint32_t dev = ActiveDeviceVa(base);
    if (juiced2::d3d::Active()) [[likely]] {
      juiced2::d3d::SetPixelShader(dev, shader);
    } else {
      ctx.r3.u64 = dev;
      ctx.r4.u64 = shader;
      sub_82392238(ctx, base);
    }
  }
}

inline void ApplyTexSingleRaw(PPCContext& ctx, uint8_t* base, uint32_t obj_va) {
  const uint32_t param = LoadBe32(base, obj_va + 8u);
  const uint32_t tex = param ? LoadBe32(base, param + 32u) : 0u;
  const uint32_t sampler = LoadBe32(base, obj_va + 12u);
  if (tex != 0u) {
    juiced2::BindTextureObjDirect(ctx, base, tex, sampler);
  } else if (const uint32_t dev = ActiveDeviceVa(base)) {
    if (sampler < 16u && LoadBe32(base, dev + 0x30F8u + (sampler << 2)) == 0u &&
        LoadBe32(base, 0x82577C70u + (sampler << 2)) == 0u) [[likely]] {
      return;
    }
    juiced2::d3d::SetTextureNull(dev, sampler);
  }
}

inline void ApplyTexBatchRaw(PPCContext& ctx, uint8_t* base, uint32_t obj_va) {
  const uint32_t vec = LoadBe32(base, obj_va + 8u);
  if (!vec) return;
  const uint32_t start_idx = LoadBe32(base, vec + 4u) >> 3;
  const uint32_t end_idx = (LoadBe32(base, vec + 8u) + 7u) >> 3;
  uint32_t dev = 0u;
  for (uint32_t i = start_idx; i < end_idx; ++i) {
    const uint32_t entry = vec + ((i + 4u) << 3);
    const uint32_t sampler = LoadBe32(base, entry);
    const uint32_t tex = LoadBe32(base, entry + 4u);
    if (tex != 0u) {
      juiced2::BindTextureObjDirect(ctx, base, tex, sampler);
    } else {
      if (!dev) dev = ActiveDeviceVa(base);
      if (dev) {
        if (sampler < 16u && LoadBe32(base, dev + 0x30F8u + (sampler << 2)) == 0u &&
            LoadBe32(base, 0x82577C70u + (sampler << 2)) == 0u) [[likely]] {
          continue;
        }
        juiced2::d3d::SetTextureNull(dev, sampler);
      }
    }
  }
}

inline void ApplyStateBlockRaw(PPCContext& ctx, uint8_t* base, uint32_t blk_va, uint32_t mat_desc_va) {
  const uint32_t slot = LoadBe32(base, blk_va + 16u);
  const uint32_t slot_addr = 0x82577DD4u + (slot << 2);
  bool force = false;
  if (LoadBe32(base, slot_addr) != blk_va) {
    StoreBe32(base, slot_addr, blk_va);
    force = true;
  }

  int32_t rem = static_cast<int32_t>(LoadBe32(base, blk_va + 12u)) - 1;
  uint32_t node = LoadBe32(base, blk_va + 4u);
  for (; rem >= 0; --rem) {
    const uint32_t next_node = node + LoadBe32(base, node + 12u);
    bool widen_all = force;
    uint32_t min_off = force ? 0u : LoadBe32(base, node + 4u);
    uint32_t max_off = force ? LoadBe32(base, node + 0u) : LoadBe32(base, node + 8u);

    uint32_t n_params = LoadBe32(base, node + 20u);
    if (n_params != 0u) {
      // Inline sub_822D8A20 with exact per-param byte span tracking (avoids scanning unchanged constant groups).
      const uint32_t p_arr = node + LoadBe32(base, node + 0u) + 40u;
      for (uint32_t j = 0; j < n_params; ++j) {
        const uint32_t off = LoadBe32(base, p_arr + j * 8u);
        const uint32_t param_obj = LoadBe32(base, p_arr + j * 8u + 4u);
        const uint32_t dst_va = node + off + 32u;
        const uint32_t written = EvalMatExprToGuest(ctx, base, param_obj, dst_va, mat_desc_va);
        if (written == 0xFFFFFFFFu) {
          widen_all = true;
        } else if (written != 0u && !widen_all) {
          if (off < min_off) min_off = off;
          if (off + written > max_off) max_off = off + written;
        }
        n_params = LoadBe32(base, node + 20u);
      }
    }

    if (widen_all) {
      min_off = 0u;
      max_off = LoadBe32(base, node + 0u);
    }

    if (min_off < max_off) {
      const uint32_t target_obj = LoadBe32(base, node + 16u);
      const uint32_t fn = LoadBe32(base, LoadBe32(base, target_obj) + 20u);
      if (fn == 0x822D75F8u || fn == 0x822D77F8u) {
        const uint32_t is_ps = (fn == 0x822D77F8u) ? 1u : 0u;
        const bool same_buf = (LoadBe32(base, target_obj + 8u) == node);
        if (!same_buf) {
          StoreBe32(base, node + 4u, min_off);
          StoreBe32(base, node + 8u, max_off);
          rex::memory::MarkStoreCards(node + 4u, 8u);
        }
        const bool ok = same_buf ? UploadShaderConstantsRangeRaw(base, target_obj, is_ps, min_off, max_off)
                                 : UploadShaderConstantsRaw(base, target_obj, is_ps);
        if (!ok) {
          if (same_buf) {
            StoreBe32(base, node + 4u, min_off);
            StoreBe32(base, node + 8u, max_off);
            rex::memory::MarkStoreCards(node + 4u, 8u);
          }
          ctx.r3.u64 = target_obj;
          if (is_ps) __imp__sub_822D77F8(ctx, base);
          else __imp__sub_822D75F8(ctx, base);
        }
      } else {
        StoreBe32(base, node + 4u, min_off);
        StoreBe32(base, node + 8u, max_off);
        rex::memory::MarkStoreCards(node + 4u, 8u);
        if (fn == 0x822D79F8u) {
          ApplyRenderStatesRaw(ctx, base, target_obj);
        } else if (fn == 0x822D8120u) {
          ApplyShaderRaw(ctx, base, target_obj);
        } else if (fn == 0x822D7C50u && juiced2::d3d::Active()) {
          ApplyTexBatchRaw(ctx, base, target_obj);
        } else if (fn == 0x822D7EF8u && juiced2::d3d::Active()) {
          ApplyTexSingleRaw(ctx, base, target_obj);
        } else {
          ctx.r3.u64 = target_obj;
          CallGuestIndirect(ctx, base, fn);
        }
      }
      StoreBe32(base, node + 8u, 0u);
      StoreBe32(base, node + 4u, 0xFFFFFFFFu);
      rex::memory::MarkStoreCards(node + 4u, 8u);
    }
    node = next_node;
  }
}

inline void ApplyMaterialPassRaw(PPCContext& ctx, uint8_t* base, uint32_t mat_va, uint32_t pass) {
  const uint32_t m16 = LoadBe32(base, mat_va + 16u);
  if (!m16) return;
  if (pass != 0u) {
    if (LoadBe32(base, 0x825541B4u) != pass) {
      StoreBe32(base, 0x825541B4u, pass);
      const uint32_t m28 = LoadBe32(base, LoadBe32(base, mat_va + 16u) + 28u);
      StoreBe32(base, m28 + 148u, pass);
      rex::memory::MarkStoreCards(m28 + 148u, 4u);
    }
  } else {
    if (LoadBe32(base, 0x82577DC8u) != m16 || LoadBe32(base, 0x825541B4u) != 0u) {
      const uint32_t cur16 = LoadBe32(base, mat_va + 16u);
      StoreBe32(base, 0x825541B4u, 0u);
      const uint32_t m28 = LoadBe32(base, cur16 + 28u);
      StoreBe32(base, m28 + 148u, 0u);
      StoreBe32(base, 0x82577DC8u, cur16);
      rex::memory::MarkStoreCards(m28 + 148u, 4u);
    }
  }

  // Inline sub_822D5C28
  const uint32_t cur16 = LoadBe32(base, mat_va + 16u);
  const uint32_t m28 = LoadBe32(base, cur16 + 28u);
  const uint32_t desc = m28 + 8u;
  const uint32_t tech_idx = SelectTechniqueRaw(base, desc);
  const uint32_t tech_entry = LoadBe32(base, desc + 44u) + tech_idx * 44u;
  const uint32_t pass_idx = LoadBe32(base, m28 + 148u);
  const uint32_t pass_entry = LoadBe32(base, tech_entry + 24u) + pass_idx * 28u;

  ApplyStateBlockRaw(ctx, base, tech_entry + 4u, desc);
  ApplyStateBlockRaw(ctx, base, LoadBe32(base, desc + 4u) + 20u, desc);
  ApplyStateBlockRaw(ctx, base, LoadBe32(base, 0x825A85B8u) + 44u, desc);
  ApplyStateBlockRaw(ctx, base, pass_entry + 8u, desc);
  ApplyStateBlockRaw(ctx, base, desc + 24u, desc);

  StoreBe32(base, 0x82577DC0u, mat_va);
}

inline void BindVertexBufferRaw(PPCContext& ctx, uint8_t* base, uint32_t vb_obj) {
  const uint32_t vb_sub = vb_obj + 8u;
  const uint32_t d3d_vb = vb_sub ? (vb_sub + 28u) : 0u;
  const uint32_t dev = ActiveDeviceVa(base);
  const uint32_t stride = LoadBe32(base, vb_obj + 76u);
  if (juiced2::d3d::Active()) [[likely]] {
    juiced2::d3d::SetStreamSource0(dev, d3d_vb, stride);
  } else {
    ctx.r3.u64 = dev;
    ctx.r4.u64 = 0u;
    ctx.r5.u64 = d3d_vb;
    ctx.r6.u64 = 0u;
    ctx.r7.u64 = stride;
    ctx.r8.u64 = 1u;
    sub_823888A8(ctx, base);
  }
  StoreBe32(base, 0x824D2D78u, vb_obj);
}

inline void BindVertexDeclIfChanged(uint8_t* base, uint32_t decl_obj) noexcept {
  const uint32_t d3d_decl = LoadBe32(base, LoadBe32(base, decl_obj + 12u) + 4u);
  if (LoadBe32(base, 0x82577DB4u) != d3d_decl) {
    const uint32_t dev = ActiveDeviceVa(base);
    if (juiced2::d3d::Active()) [[likely]] {
      juiced2::d3d::SetVertexDeclaration(dev, d3d_decl);
    } else {
      StoreBe32(base, dev + 11812u, d3d_decl);
      const uint64_t pend = LoadBe64(base, dev + 16u) | 0x80000ull;
      StoreBe64(base, dev + 16u, pend);
      rex::memory::MarkStoreCards(dev + 16u, 8u);
      rex::memory::MarkStoreCards(dev + 11812u, 4u);
    }
    StoreBe32(base, 0x82577DB4u, d3d_decl);
  }
}

// ============================================================================
// 6. Skeletal Keyframe Decode + Blend (sub_82244D70 + sub_8230A6A8 + sub_82243E60 + sub_82244F70)
//    Operates entirely in host little-endian floats!
// ============================================================================

inline void QuatToMat3x4Host(float out[12], float q0, float q1, float q2, float q3,
                             float tx, float ty, float tz) noexcept {
  const float q3_sq = q3 * q3;
  const float q2_sq = q2 * q2;
  out[0] = -std::fmaf(std::fmaf(q2, q2, q3_sq), 2.0f, -1.0f);
  out[1] = std::fmaf(q1, q2, -(q0 * q3)) * 2.0f;
  out[2] = std::fmaf(q1, q3, q0 * q2) * 2.0f;
  out[3] = tx;

  out[4] = std::fmaf(q1, q2, q0 * q3) * 2.0f;
  out[5] = -std::fmaf(std::fmaf(q1, q1, q3_sq), 2.0f, -1.0f);
  out[6] = std::fmaf(q3, q2, -(q1 * q0)) * 2.0f;
  out[7] = ty;

  out[8] = std::fmaf(q1, q3, -(q0 * q2)) * 2.0f;
  out[9] = std::fmaf(q1, q0, q3 * q2) * 2.0f;
  out[10] = -std::fmaf(std::fmaf(q1, q1, q2_sq), 2.0f, -1.0f);
  out[11] = tz;
}

inline void DecodeKeyframeHost(float out[12], const uint8_t* base, uint32_t track_va, uint32_t key_idx) noexcept {
  const uint32_t limit = LoadBe32(base, track_va + 16u);
  if (key_idx >= limit) key_idx = limit - 1u;
  const uint32_t start = LoadBe32(base, track_va + 12u);
  const uint32_t rel = (key_idx > start) ? (key_idx - start) : 0u;
  const uint32_t stride = LoadBe32(base, track_va + 20u);
  const uint32_t data_base = LoadBe32(base, track_va + 28u);
  const uint32_t flags = LoadBe32(base, track_va + 24u);

  uint32_t p = data_base + rel * stride;
  if (flags & 1u) p += 4u;

  float tx, ty, tz;
  if (flags & 2u) {
    tx = LoadBeF32(base, p + 0u);
    ty = LoadBeF32(base, p + 4u);
    tz = LoadBeF32(base, p + 8u);
    p += 12u;
  } else if (flags & 8u) {
    const float sc = LoadBeF32(base, 0x824C3188u);
    tx = sc * static_cast<float>(static_cast<int16_t>(LoadBe16(base, p + 0u)));
    ty = sc * static_cast<float>(static_cast<int16_t>(LoadBe16(base, p + 2u)));
    tz = sc * static_cast<float>(static_cast<int16_t>(LoadBe16(base, p + 4u)));
    p += 6u;
  } else {
    tx = LoadBeF32(base, track_va + 32u);
    ty = LoadBeF32(base, track_va + 36u);
    tz = LoadBeF32(base, track_va + 40u);
  }

  float q0, q1, q2, q3;
  if (flags & 4u) {
    q0 = LoadBeF32(base, p + 0u);
    q1 = LoadBeF32(base, p + 4u);
    q2 = LoadBeF32(base, p + 8u);
    q3 = LoadBeF32(base, p + 12u);
  } else if (flags & 16u) {
    const float s0 = static_cast<float>(static_cast<int16_t>(LoadBe16(base, p + 0u)));
    const float s1 = static_cast<float>(static_cast<int16_t>(LoadBe16(base, p + 2u)));
    const float s2 = static_cast<float>(static_cast<int16_t>(LoadBe16(base, p + 4u)));
    const float s3 = static_cast<float>(static_cast<int16_t>(LoadBe16(base, p + 6u)));
    const float eps = std::bit_cast<float>(0x34000000u);
    float len2 = s2 * s2;
    len2 = std::fmaf(s3, s3, len2);
    len2 = std::fmaf(s1, s1, len2);
    len2 = std::fmaf(s0, s0, len2);
    const float inv = 1.0f / (std::sqrt(len2) + eps);
    q0 = inv * s0;
    q1 = s1 * inv;
    q2 = s2 * inv;
    q3 = s3 * inv;
  } else {
    q0 = LoadBeF32(base, track_va + 44u);
    q1 = LoadBeF32(base, track_va + 48u);
    q2 = LoadBeF32(base, track_va + 52u);
    q3 = LoadBeF32(base, track_va + 56u);
  }

  QuatToMat3x4Host(out, q0, q1, q2, q3, tx, ty, tz);
}

inline void BlendMat3x4Host(float out[12], const float a[12], const float b[12], float t) noexcept {
  const float om = 1.0f - t;
  const float eps = std::bit_cast<float>(0x34000000u);

  const float r0x = b[0] * t + a[0] * om;
  const float r0y = b[1] * t + a[1] * om;
  const float r0z = b[2] * t + a[2] * om;
  const float inv0 = 1.0f / (std::sqrt(std::fmaf(r0z, r0z, std::fmaf(r0x, r0x, r0y * r0y))) + eps);
  const float n0x = r0x * inv0;
  const float n0y = r0y * inv0;
  const float n0z = r0z * inv0;

  const float r1x = b[4] * t + a[4] * om;
  const float r1y = b[5] * t + a[5] * om;
  const float r1z = b[6] * t + a[6] * om;
  const float inv1 = 1.0f / (std::sqrt(std::fmaf(r1z, r1z, std::fmaf(r1x, r1x, r1y * r1y))) + eps);
  const float n1x = inv1 * r1x;
  const float n1y = r1y * inv1;
  const float n1z = r1z * inv1;

  // Row 2 = Row 1 x Row 0 (exact sign convention of sub_82243E60)
  const float n2x = std::fmaf(n1z, n0y, -(n1y * n0z));
  const float n2y = std::fmaf(n1x, n0z, -(n1z * n0x));
  const float n2z = std::fmaf(n1y, n0x, -(n1x * n0y));

  out[0] = n0x; out[1] = n0y; out[2] = n0z; out[3] = b[3] * t + om * a[3];
  out[4] = n1x; out[5] = n1y; out[6] = n1z; out[7] = b[7] * t + om * a[7];
  out[8] = n2x; out[9] = n2y; out[10] = n2z; out[11] = b[11] * t + om * a[11];
}

inline bool EvalTrackHost(float out[12], const uint8_t* base, uint32_t track_va, float t) noexcept {
  const uint32_t nkeys = LoadBe32(base, track_va + 4u);
  if (nkeys <= 1u) return false;
  const uint32_t flags = LoadBe32(base, track_va + 24u);
  if ((flags & 30u) == 0u) {
    // Constant bone track (neither position nor quaternion is keyframed): skip 2nd decode & blend.
    DecodeKeyframeHost(out, base, track_va, 0u);
    return true;
  }
  const uint32_t mod = nkeys - 1u;
  const float frame_f = static_cast<float>(static_cast<double>(nkeys - 2u)) * t;
  const float fl = std::floor(frame_f);
  const uint32_t k_raw = static_cast<uint32_t>(rex::ppc::fctidz(static_cast<double>(fl)));
  const uint32_t k0 = k_raw % mod;
  const uint32_t k1 = (k_raw + 1u) % mod;
  const float alpha = frame_f - static_cast<float>(static_cast<double>(k_raw));

  const uint32_t limit = LoadBe32(base, track_va + 16u);
  const uint32_t start = LoadBe32(base, track_va + 12u);
  const uint32_t ck0 = (k0 >= limit) ? (limit - 1u) : k0;
  const uint32_t ck1 = (k1 >= limit) ? (limit - 1u) : k1;
  const uint32_t rel0 = (ck0 > start) ? (ck0 - start) : 0u;
  const uint32_t rel1 = (ck1 > start) ? (ck1 - start) : 0u;
  if (rel0 == rel1 || alpha == 0.0f) {
    DecodeKeyframeHost(out, base, track_va, ck0);
    return true;
  }

  float m0[12], m1[12];
  DecodeKeyframeHost(m0, base, track_va, ck0);
  DecodeKeyframeHost(m1, base, track_va, ck1);
  BlendMat3x4Host(out, m0, m1, alpha);
  return true;
}

}  // namespace

namespace juiced2 {

// ----------------------------------------------------------------------------
// sub_8223E448: 68-byte-stride vertex pos+normal stream copy (1.8% of Render Thread)
// ----------------------------------------------------------------------------
[[gnu::hot]] bool CopyPosNormStreamOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t obj_va = ctx.r3.u32;
  const uint32_t dst_vb = ctx.r4.u32;
  if (!IsValidGuestPtr(obj_va) || !IsValidGuestPtr(dst_vb)) return false;

  const uint32_t r8 = LoadBe32(base, obj_va + 36u);
  const uint32_t r11 = LoadBe32(base, obj_va + 40u);
  const uint32_t r10 = LoadBe32(base, obj_va + 32u);
  if (!IsValidGuestPtr(r8) || !IsValidGuestPtr(r11) || !IsValidGuestPtr(r10)) return false;

  const int32_t count = static_cast<int32_t>(LoadBe32(base, r8 + 8u));
  if (count > 0) {
    if (count > 500000) return false;
    const uint32_t pos_arr = LoadBe32(base, r8 + 0u);
    const uint32_t nrm_arr = LoadBe32(base, r8 + 4u);
    if (!IsValidGuestPtr(pos_arr) || !IsValidGuestPtr(nrm_arr)) return false;
    const uint32_t dst_bytes = static_cast<uint32_t>(count) * 68u;
    if (dst_vb < r8 + 12u && dst_vb + dst_bytes > r8) return false;

    uint8_t* dst = base + dst_vb;
    const uint8_t* pos = base + pos_arr;
    const uint8_t* nrm = base + nrm_arr;
    for (int32_t i = 0; i < count; ++i) {
      std::memcpy(dst + 0, pos, 12u);
      std::memcpy(dst + 32, nrm, 12u);
      dst += 68u;
      pos += 12u;
      nrm += 12u;
    }
    rex::memory::MarkStoreCards(dst_vb, dst_bytes);
  }

  AtomicAddBe32(base, r11 + 4u, 1);
  rex::memory::MarkStoreCards(r11 + 4u, 4u);
  const uint32_t r9 = LoadBe32(base, r10 + 24u);
  StoreBe32(base, r10 + 0u, 0u);
  StoreBe32(base, r11 + 16u, r9);
  rex::memory::MarkStoreCards(r10, 4u);
  rex::memory::MarkStoreCards(r11 + 16u, 4u);

  const uint32_t rc = RefRelease(ctx, base, r11);
  ctx.r3.u64 = rc;
  return true;
}

// ----------------------------------------------------------------------------
// sub_822DADC0: Material constant param table lookup + memcpy (1.2% of Render Thread)
// ----------------------------------------------------------------------------
[[gnu::hot]] bool MaterialParamCopyOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t self_va = ctx.r3.u32;
  const uint32_t dst_va = ctx.r4.u32;
  const uint32_t mat_data_va = ctx.r5.u32;
  if (!IsValidGuestPtr(self_va) || !IsValidGuestPtr(dst_va) || !IsValidGuestPtr(mat_data_va)) return false;

#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn() && LoadBe32(base, self_va + 12u) != 0xFFFFFFFFu) {
    const uint32_t sz = LoadBe32(base, self_va + 16u);
    if (sz <= 256u) {
      uint8_t saved[256];
      std::memcpy(saved, base + dst_va, sz);
      const uint32_t nat_ret = MaterialParamCopyRaw(base, self_va, dst_va, mat_data_va);
      uint8_t nat_out[256];
      std::memcpy(nat_out, base + dst_va, sz);
      std::memcpy(base + dst_va, saved, sz);
      __imp__sub_822DADC0(ctx, base);
      const bool ok = (nat_ret == ctx.r3.u32) && (std::memcmp(nat_out, base + dst_va, sz) == 0);
      NoteVerify("sub_822DADC0", ok, nat_ret, ctx.r3.u32);
      return true;
    }
  }
#endif

  ctx.r3.u64 = MaterialParamCopyRaw(base, self_va, dst_va, mat_data_va);
  return true;
}

// ----------------------------------------------------------------------------
// sub_822D6178: Apply material pass (Render Thread hot helper)
// ----------------------------------------------------------------------------
[[gnu::hot]] bool ApplyMaterialPassOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t mat_va = ctx.r3.u32;
  const uint32_t pass = ctx.r4.u32;
  if (!IsValidGuestPtr(mat_va)) return false;
  ApplyMaterialPassRaw(ctx, base, mat_va, pass);
  return true;
}

// ----------------------------------------------------------------------------
// sub_8231A170: Mesh::DrawSubmesh (3.6% of Render Thread)
// ----------------------------------------------------------------------------
[[gnu::hot]] bool DrawSubmeshOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t mesh_va = ctx.r3.u32;
  const uint32_t submesh_idx = ctx.r8.u32;
  if (!IsValidGuestPtr(mesh_va)) return false;

  const uint32_t submeshes = LoadBe32(base, mesh_va + 96u);
  if (!IsValidGuestPtr(submeshes)) return false;
  const uint32_t submesh = submeshes + submesh_idx * 92u;

  const uint32_t v644 = LoadBe32(base, 0x82578038u);
  if (v644 != 0u) {
    const uint32_t light_idx = LoadBe32(base, submesh + 72u);
    if (LoadBe32(base, 0x8257803Cu) != v644 || LoadBe32(base, 0x824A96F0u) != light_idx) [[unlikely]] {
      ctx.r3.u64 = v644;
      ctx.r4.u64 = light_idx;
      __imp__sub_823D08A0(ctx, base);
    }
  } else {
    if (LoadBe32(base, 0x8257803Cu) != 0u || LoadBe32(base, 0x824A96F0u) != 0xFFFFFFFFu) [[unlikely]] {
      ctx.r3.u64 = 0u;
      __imp__sub_823D0978(ctx, base);
    }
  }

  const uint32_t ib_obj = LoadBe32(base, mesh_va + 92u);
  const uint32_t ib_raw = LoadBe32(base, ib_obj + 8u);
  const uint32_t d3d_ib = ib_raw ? (ib_raw + 28u) : 0u;
  const uint32_t glob = LoadBe32(base, 0x825A85B4u);
  const uint32_t dev = LoadBe32(base, glob + 2020u);
  const bool direct_d3d = juiced2::d3d::Active();
  if (direct_d3d) [[likely]] {
    juiced2::d3d::SetIndices(dev, d3d_ib);
  } else {
    ctx.r3.u64 = dev;
    ctx.r4.u64 = d3d_ib;
    sub_823889C0(ctx, base);
  }

  uint32_t mat = LoadBe32(base, submesh + 0u);
  StoreBe32(base, 0x82577DB0u, ib_obj);
  const uint32_t override_mat = LoadBe32(base, glob + 232u);
  if (override_mat != 0u) [[unlikely]] {
    const uint32_t filter_mat = LoadBe32(base, glob + 236u);
    if (filter_mat != 0u && filter_mat != mat) return true;
    mat = override_mat;
  }

  BindVertexBufferRaw(ctx, base, LoadBe32(base, submesh + 84u));
  BindVertexDeclIfChanged(base, LoadBe32(base, submesh + 88u));

  const uint32_t prim_mode = LoadBe32(base, submesh + 12u);
  const uint32_t start_idx = LoadBe32(base, submesh + 4u);
  const uint32_t idx_count = LoadBe32(base, submesh + 8u);

  const uint32_t pass_count = GetMaterialPassCount(base, mat);
  for (uint32_t pass = 0u; pass < pass_count; ++pass) {
    ApplyMaterialPassRaw(ctx, base, mat, pass);
    if (prim_mode == 0u) {
      if (direct_d3d) [[likely]] {
        juiced2::d3d::DrawIndexed(dev, 6u, start_idx, idx_count);
      } else {
        ctx.r3.u64 = dev;
        ctx.r4.u64 = 6u;
        ctx.r5.u64 = 0u;
        ctx.r6.u64 = start_idx;
        ctx.r7.u64 = idx_count;
        sub_82385880(ctx, base);
      }
    } else if (prim_mode == 1u) {
      const uint32_t ic = (idx_count / 3u) * 3u;
      if (direct_d3d) [[likely]] {
        juiced2::d3d::DrawIndexed(dev, 4u, start_idx, ic);
      } else {
        ctx.r3.u64 = dev;
        ctx.r4.u64 = 4u;
        ctx.r5.u64 = 0u;
        ctx.r6.u64 = start_idx;
        ctx.r7.u64 = ic;
        sub_82385880(ctx, base);
      }
    }
    StoreBe32(base, 0x82577CFCu, LoadBe32(base, 0x82577CFCu) + 1u);
  }
  return true;
}

// ----------------------------------------------------------------------------
// sub_822431B0: Skinned character/crowd draw (7.6% of Render Thread — #1 hot guest fn!)
// ----------------------------------------------------------------------------
[[gnu::hot]] bool DrawSkinnedMeshOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t skel_va = ctx.r3.u32;
  const uint32_t anim_va = ctx.r5.u32;
  const uint32_t mat_arr_va = ctx.r6.u32;
  if (!IsValidGuestPtr(skel_va) || !IsValidGuestPtr(anim_va)) return false;

  const int32_t bone_count = static_cast<int32_t>(LoadBe32(base, skel_va + 28u));
  if (bone_count > 64) return false;  // Safety: guest stack frame holds 3056 bytes (~63 bones)

  GuestStackFrameGuard frame(ctx, 3232u);
  const uint32_t palette_va = frame.sp() + 176u;

  // 1. Build entire bone matrix palette directly in guest stack with NEON Mat3x4MulBe
  if (bone_count > 0) {
    const uint32_t r31 = anim_va + 1412u;
    const uint32_t cur_frame = LoadBe32(base, 0x824AE7D0u);
    const uint32_t t0 = LoadBe32(base, r31 + 80u);
    const uint32_t t1 = LoadBe32(base, r31 + 84u);
    const uint32_t slot = (t0 >= cur_frame) ? 1u : ((t1 >= cur_frame) ? 0u : ((t0 < t1) ? 1u : 0u));
    const uint32_t pose_base = LoadBe32(base, r31 + slot * 40u);
    const uint32_t bones_base = LoadBe32(base, skel_va + 36u);

    uint8_t* dst_pal = base + palette_va;
    for (int32_t i = 0; i < bone_count; ++i) {
      const uint32_t inv_bind_va = bones_base + static_cast<uint32_t>(i) * 80u;
      const uint32_t bone_node = LoadBe32(base, inv_bind_va + 52u);
      const uint32_t bone_idx = LoadBe32(base, bone_node + 124u);
      const uint32_t world_va = pose_base + bone_idx * 48u;
      Mat3x4MulBe(dst_pal + static_cast<uint32_t>(i) * 48u, base + (world_va & ~0xFu), base + (inv_bind_va & ~0xFu));
    }
    rex::memory::MarkStoreCards(palette_va, static_cast<uint32_t>(bone_count) * 48u);
  }

  // 2. Bind morph VB if present for this skel_va, else default VB at *(skel_va + 0)
  const uint32_t morph_holder = LoadBe32(base, anim_va + 1396u);
  const uint32_t morph_obj = morph_holder ? LoadBe32(base, morph_holder + 24u) : 0u;
  if (morph_obj != 0u && LoadBe32(base, morph_obj + 8u) == skel_va) {
    const uint32_t idx = LoadBe32(base, morph_obj + 16u);
    const uint32_t slot0 = morph_obj + idx * 28u;
    uint32_t chosen = slot0;
    if (LoadBe32(base, slot0 + 24u) != 0u) {
      const uint32_t alt = morph_obj + ((idx - 1u) & 1u) * 28u;
      if (LoadBe32(base, alt + 24u) == 0u) chosen = alt;
    }
    BindVertexBufferRaw(ctx, base, LoadBe32(base, chosen + 44u));
  } else {
    BindVertexBufferRaw(ctx, base, LoadBe32(base, skel_va + 0u));
  }

  // 3. Bind skinned vertex declaration if changed
  BindVertexDeclIfChanged(base, LoadBe32(base, 0x82583D38u));

  // 4. Loop over submeshes
  const uint32_t submesh_count = LoadBe32(base, skel_va + 24u);
  if (submesh_count == 0u) return true;

  constexpr uint32_t kSkinR19 = 0x82583D44u;
  constexpr uint32_t kSkinR20 = 0x82583CC4u;
  constexpr uint32_t kSkinR21 = 0x825833E4u;
  constexpr uint32_t kSkinR23 = 0x82583C60u;
  constexpr uint32_t kSkinR25 = 0x82583C24u;
  const float kScale03 = std::bit_cast<float>(0x3E99999Au);  // 0.3f

  for (uint32_t sm_i = 0u; sm_i < submesh_count; ++sm_i) {
    const uint32_t sm_va = LoadBe32(base, skel_va + 44u) + sm_i * 20u;
    const uint32_t mat_idx = LoadBe32(base, sm_va + 12u);
    const uint32_t mat_entry = mat_arr_va + mat_idx * 304u;
    const uint32_t kind = LoadBe32(base, mat_entry + 0u) - 1u;

    uint32_t r29;
    switch (kind) {
      case 0u: {
        r29 = kSkinR23;
        const uint32_t p20 = LoadBe32(base, kSkinR23 + 20u);
        if (p20 != 0u) {
          const uint32_t p112 = frame.sp() + 112u;
          StoreBeF32(base, p112 + 0u, LoadBeF32(base, anim_va + 816u) * kScale03);
          StoreBeF32(base, p112 + 4u, LoadBeF32(base, anim_va + 812u) * kScale03);
          StoreBe32(base, p112 + 8u, LoadBe32(base, anim_va + 1556u));
          StoreBe32(base, p112 + 12u, 0u);
          const uint32_t obj = LoadBe32(base, kSkinR23);
          const uint32_t fn = LoadBe32(base, LoadBe32(base, obj) + 32u);
          if (fn == 0x822D6918u) {
            SetMatTexParamDirtyRaw(ctx, base, obj, p20, p112);
          } else {
            ctx.r3.u64 = obj;
            ctx.r4.u64 = p20;
            ctx.r5.u64 = p112;
            if (fn == 0x822D6870u) sub_822D6870(ctx, base);
            else CallGuestIndirect(ctx, base, fn);
          }
        }
        break;
      }
      case 1u:
        r29 = kSkinR21;
        break;
      case 2u:
      case 4u:
        r29 = kSkinR19;
        break;
      case 3u:
        r29 = kSkinR20;
        break;
      default: {
        r29 = kSkinR25;
        const uint32_t p24 = LoadBe32(base, kSkinR25 + 24u);
        if (p24 != 0u) {
          const uint32_t obj = LoadBe32(base, kSkinR25);
          const uint32_t fn = LoadBe32(base, LoadBe32(base, obj) + 32u);
          ctx.r3.u64 = obj;
          ctx.r4.u64 = p24;
          ctx.r5.u64 = anim_va + 1540u;
          CallGuestIndirect(ctx, base, fn);
        }
        {
          const uint32_t obj = LoadBe32(base, kSkinR25);
          const uint32_t fn = LoadBe32(base, LoadBe32(base, obj) + 48u);
          const uint32_t param = LoadBe32(base, kSkinR25 + 32u);
          if (fn == 0x822D68C0u) {
            SetMatParamRaw(base, obj, param, anim_va + 828u);
          } else {
            ctx.r3.u64 = obj;
            ctx.r4.u64 = param;
            ctx.r5.u64 = anim_va + 828u;
            ctx.r6.u64 = 16u;
            CallGuestIndirect(ctx, base, fn);
          }
        }
        if (LoadBe32(base, mat_entry + 300u) != 0u) {
          const uint32_t obj = LoadBe32(base, kSkinR25);
          const uint32_t fn = LoadBe32(base, LoadBe32(base, obj) + 36u);
          const uint32_t p28 = LoadBe32(base, kSkinR25 + 28u);
          if (fn == 0x822D6918u) {
            SetMatTexParamDirtyRaw(ctx, base, obj, p28, mat_entry + 300u);
          } else {
            ctx.r3.u64 = obj;
            ctx.r4.u64 = p28;
            ctx.r5.u64 = mat_entry + 300u;
            if (fn == 0x822D6870u) sub_822D6870(ctx, base);
            else CallGuestIndirect(ctx, base, fn);
          }
        }
        break;
      }
    }

    // Upload bone matrix palette to shader constant slot
    {
      const uint32_t obj = LoadBe32(base, r29);
      const uint32_t fn = LoadBe32(base, LoadBe32(base, obj) + 48u);
      const uint32_t param = LoadBe32(base, r29 + 16u);
      if (fn == 0x822D68C0u) {
        SetMatParamRaw(base, obj, param, palette_va);
      } else {
        const uint32_t bc = LoadBe32(base, skel_va + 28u);
        ctx.r3.u64 = obj;
        ctx.r4.u64 = param;
        ctx.r5.u64 = palette_va;
        ctx.r6.u64 = (bc * 3u) & 0xFFFFFFFu;
        CallGuestIndirect(ctx, base, fn);
      }
    }

    if (LoadBe32(base, mat_entry + 292u) != 0u) {
      const uint32_t p4 = LoadBe32(base, r29 + 4u);
      if (p4 != 0u) {
        const uint32_t obj = LoadBe32(base, r29);
        const uint32_t fn = LoadBe32(base, LoadBe32(base, obj) + 36u);
        if (fn == 0x822D6918u) {
          SetMatTexParamDirtyRaw(ctx, base, obj, p4, mat_entry + 292u);
        } else {
          ctx.r3.u64 = obj;
          ctx.r4.u64 = p4;
          ctx.r5.u64 = mat_entry + 292u;
          CallGuestIndirect(ctx, base, fn);
        }
      }
    }

    if (const uint32_t p8 = LoadBe32(base, r29 + 8u); p8 != 0u) {
      const uint32_t obj = LoadBe32(base, r29);
      const uint32_t fn = LoadBe32(base, LoadBe32(base, obj) + 36u);
      if (fn == 0x822D6918u) {
        SetMatTexParamDirtyRaw(ctx, base, obj, p8, mat_entry + 296u);
      } else {
        ctx.r3.u64 = obj;
        ctx.r4.u64 = p8;
        ctx.r5.u64 = mat_entry + 296u;
        CallGuestIndirect(ctx, base, fn);
      }
    }

    if (const uint32_t p40 = LoadBe32(base, r29 + 40u); p40 != 0u) {
      const uint32_t obj = LoadBe32(base, r29);
      const uint32_t fn = LoadBe32(base, LoadBe32(base, obj) + 20u);
      ctx.r3.u64 = obj;
      ctx.r4.u64 = p40;
      ctx.f1.f64 = static_cast<double>(LoadBeF32(base, skel_va + 32u));
      if (fn == 0x822D67B0u) sub_822D67B0(ctx, base);
      else CallGuestIndirect(ctx, base, fn);
    }

    // Bind index buffer
    const uint32_t ib_obj = LoadBe32(base, sm_va + 0u);
    const uint32_t ib_raw = LoadBe32(base, ib_obj + 8u);
    const uint32_t d3d_ib = ib_raw ? (ib_raw + 28u) : 0u;
    const uint32_t dev_ib = ActiveDeviceVa(base);
    const bool direct_d3d = juiced2::d3d::Active();
    if (direct_d3d) [[likely]] {
      juiced2::d3d::SetIndices(dev_ib, d3d_ib);
    } else {
      ctx.r3.u64 = dev_ib;
      ctx.r4.u64 = d3d_ib;
      sub_823889C0(ctx, base);
    }
    StoreBe32(base, 0x82577DB0u, ib_obj);

    // Loop shader passes and submit draws
    for (int32_t pass = 0;; ++pass) {
      const uint32_t mat_obj = LoadBe32(base, r29);
      const int32_t pass_count = static_cast<int32_t>(GetMaterialPassCount(base, mat_obj));
      if (pass >= pass_count) break;
      ApplyMaterialPassRaw(ctx, base, mat_obj, static_cast<uint32_t>(pass));

      const uint32_t prim_type = (LoadBe32(base, sm_va + 16u) == 1u) ? 6u : 4u;
      const uint32_t prim_count = LoadBe32(base, sm_va + 8u);
      const uint32_t tbl_off = prim_type << 3;
      const uint32_t mul = LoadBe32(base, 0x82033800u + tbl_off);
      const uint32_t add = LoadBe32(base, 0x82033804u + tbl_off);
      const uint32_t vert_count = static_cast<uint32_t>(static_cast<int32_t>(mul) * static_cast<int32_t>(prim_count)) + add;

      const uint32_t dev_dr = ActiveDeviceVa(base);
      if (direct_d3d) [[likely]] {
        juiced2::d3d::DrawIndexed(dev_dr, prim_type, 0u, vert_count);
      } else {
        ctx.r3.u64 = dev_dr;
        ctx.r4.u64 = prim_type;
        ctx.r5.u64 = 0u;
        ctx.r6.u64 = 0u;
        ctx.r7.u64 = vert_count;
        sub_82385880(ctx, base);
      }

      StoreBe32(base, 0x82577CFCu, LoadBe32(base, 0x82577CFCu) + 1u);
    }
  }
  return true;
}

inline bool EvalAnimTimeFast(const uint8_t* base, uint32_t ctrl_va, double& out_time) noexcept {
  if (LoadBe32(base, ctrl_va + 16u) != 0u) {
    out_time = static_cast<double>(LoadBeF32(base, ctrl_va + 20u));
    return true;
  }
  const uint32_t clip_va = LoadBe32(base, ctrl_va + 32u);
  if (!IsValidGuestPtr(clip_va)) return false;
  const uint32_t dur = LoadBe32(base, clip_va + 20u);
  if (dur == 0u) return false;

  const double now_d = LoadBeF64(base, 0x82577B40u);
  const double start_d = LoadBeF64(base, ctrl_va + 0u);
  const double speed_d = static_cast<double>(LoadBeF32(base, ctrl_va + 8u));
  const float elapsed_f = static_cast<float>((now_d - start_d) * speed_d);
  const float ms_f = elapsed_f * 1000.0f;
  const uint32_t ms = static_cast<uint32_t>(rex::ppc::fctidz(static_cast<double>(ms_f)));

  uint32_t t_ms;
  if (LoadBe32(base, ctrl_va + 24u) != 0u) {
    t_ms = ms % dur;
  } else {
    if (ms >= dur - 1u) return false;  // Let original mark finished and clear clip smart pointer
    t_ms = ms;
  }
  const float num_f = static_cast<float>(static_cast<double>(t_ms));
  const float den_f = static_cast<float>(static_cast<double>(dur));
  out_time = static_cast<double>(num_f / den_f);
  return true;
}

// ----------------------------------------------------------------------------
// sub_822441C0: Skeletal animation bone evaluator (28.9% of Main Thread!)
// ----------------------------------------------------------------------------
[[gnu::hot]] bool EvalBoneAnimsOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t ctrl_va = ctx.r3.u32;
  const uint32_t out_mats_va = ctx.r4.u32;
  if (!IsValidGuestPtr(ctrl_va) || !IsValidGuestPtr(out_mats_va)) return false;

  // Compute current normalized time inline (avoids unlocalized sub_822448F0 + redundant AddRef/Release)
  double time_d = 0.0;
  if (!EvalAnimTimeFast(base, ctrl_va, time_d)) {
    ctx.r3.u64 = ctrl_va;
    __imp__sub_822448F0(ctx, base);
    time_d = ctx.f1.f64;
  }
  const float time_f = static_cast<float>(time_d);

  const uint32_t clip_va = LoadBe32(base, ctrl_va + 32u);
  if (!clip_va) return true;

  // Hold one reference over the call instead of 4 + N_bones atomic AddRef/Release pairs
  AtomicAddBe32(base, clip_va + 4u, 1);
  rex::memory::MarkStoreCards(clip_va + 4u, 4u);

  const uint32_t flag60 = LoadBe32(base, clip_va + 60u);
  uint32_t min_dst = 0xFFFFFFFFu, max_dst = 0u;
  if (flag60 != 0u) {
    // Delta / additive animation path
    if (LoadBe32(base, 0x82577B3Cu) == 0u) {
      const float ref_t = LoadBeF32(base, clip_va + 64u);
      if (static_cast<double>(ref_t) != time_d) {
        const uint32_t arr_begin = LoadBe32(base, ctrl_va + 40u);
        const uint32_t arr_end = LoadBe32(base, ctrl_va + 44u);
        const int32_t count = static_cast<int32_t>(arr_end - arr_begin) >> 3;
        for (int32_t i = 0; i < count; ++i) {
          const uint32_t entry_va = arr_begin + static_cast<uint32_t>(i) * 8u;
          const uint32_t bone_idx = LoadBe32(base, entry_va + 0u);
          const uint32_t track_va = LoadBe32(base, entry_va + 4u);
          const uint32_t cur_clip = LoadBe32(base, ctrl_va + 32u);
          const float cur_ref_t = LoadBeF32(base, cur_clip + 64u);

          float m_ref[12], m_cur[12], inv_ref[12], delta[12], existing[12], result[12];
          if (!EvalTrackHost(m_ref, base, track_va, cur_ref_t) ||
              !EvalTrackHost(m_cur, base, track_va, time_f)) {
            if (max_dst > min_dst) rex::memory::MarkStoreCards(min_dst, max_dst - min_dst);
            RefRelease(ctx, base, clip_va);
            return false;
          }

#if !REX_PLATFORM_SWITCH
          if (NativesVerifyOn()) {
            GuestStackFrameGuard fg(ctx, 128u);
            const uint32_t tmp_va = fg.sp() + 64u;
            ctx.r3.u64 = track_va;
            ctx.f1.f64 = time_d;
            ctx.r5.u64 = tmp_va;
            __imp__sub_82244F70(ctx, base);
            bool ok = true;
            for (int k = 0; k < 12; ++k) {
              const float fr = LoadBeF32(base, tmp_va + k * 4u);
              if (std::fabs(m_cur[k] - fr) > 1e-4f && !(std::isnan(m_cur[k]) && std::isnan(fr))) {
                NoteVerify("sub_82244F70(delta)", false, std::bit_cast<uint32_t>(m_cur[k]), std::bit_cast<uint32_t>(fr));
                ok = false;
                break;
              }
            }
            if (ok) NoteVerify("sub_82244F70(delta)", true);
          }
#endif

          const uint32_t dst_va = out_mats_va + bone_idx * 48u;
          LoadMat3x4Host(existing, base + dst_va);
          Mat3x4InvHost(inv_ref, m_ref);
          Mat3x4MulHost(delta, inv_ref, m_cur);
          Mat3x4MulHost(result, existing, delta);
          StoreMat3x4Host(base + dst_va, result);
          if (dst_va < min_dst) min_dst = dst_va;
          if (dst_va + 48u > max_dst) max_dst = dst_va + 48u;
        }
      }
    }
  } else {
    // Direct animation evaluation path
    const uint32_t arr_begin = LoadBe32(base, ctrl_va + 40u);
    const uint32_t arr_end = LoadBe32(base, ctrl_va + 44u);
    const int32_t count = static_cast<int32_t>(arr_end - arr_begin) >> 3;
    const uint32_t mask = LoadBe32(base, 0x82577B38u);
    for (int32_t i = 0; i < count; ++i) {
      const uint32_t entry_va = arr_begin + static_cast<uint32_t>(i) * 8u;
      const uint32_t track_va = LoadBe32(base, entry_va + 4u);
      if ((LoadBe32(base, track_va + 24u) & mask) != 0u) continue;
      const uint32_t bone_idx = LoadBe32(base, entry_va + 0u);
      const uint32_t dst_va = out_mats_va + bone_idx * 48u;

      float m_cur[12];
      if (!EvalTrackHost(m_cur, base, track_va, time_f)) {
        if (max_dst > min_dst) rex::memory::MarkStoreCards(min_dst, max_dst - min_dst);
        RefRelease(ctx, base, clip_va);
        return false;
      }

#if !REX_PLATFORM_SWITCH
      if (NativesVerifyOn()) {
        GuestStackFrameGuard fg(ctx, 128u);
        const uint32_t tmp_va = fg.sp() + 64u;
        ctx.r3.u64 = track_va;
        ctx.f1.f64 = time_d;
        ctx.r5.u64 = tmp_va;
        __imp__sub_82244F70(ctx, base);
        bool ok = true;
        for (int k = 0; k < 12; ++k) {
          const float fr = LoadBeF32(base, tmp_va + k * 4u);
          if (std::fabs(m_cur[k] - fr) > 1e-4f && !(std::isnan(m_cur[k]) && std::isnan(fr))) {
            NoteVerify("sub_82244F70(direct)", false, std::bit_cast<uint32_t>(m_cur[k]), std::bit_cast<uint32_t>(fr));
            ok = false;
            break;
          }
        }
        if (ok) NoteVerify("sub_82244F70(direct)", true);
      }
#endif

      StoreMat3x4Host(base + dst_va, m_cur);
      if (dst_va < min_dst) min_dst = dst_va;
      if (dst_va + 48u > max_dst) max_dst = dst_va + 48u;
    }
  }
  if (max_dst > min_dst) {
    rex::memory::MarkStoreCards(min_dst, max_dst - min_dst);
  }

  RefRelease(ctx, base, clip_va);
  return true;
}

// ----------------------------------------------------------------------------
// sub_82244F70: Standalone bone keyframe track evaluator (called outside sub_822441C0 too)
// ----------------------------------------------------------------------------
[[gnu::hot]] bool EvalTrackOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t track_va = ctx.r3.u32;
  const uint32_t dst_va = ctx.r5.u32;
  if (!IsValidGuestPtr(track_va) || !IsValidGuestPtr(dst_va)) return false;

  float m[12];
  if (!EvalTrackHost(m, base, track_va, static_cast<float>(ctx.f1.f64))) return false;

#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    __imp__sub_82244F70(ctx, base);
    bool ok = true;
    for (int k = 0; k < 12; ++k) {
      const float fr = LoadBeF32(base, dst_va + k * 4u);
      if (std::fabs(m[k] - fr) > 1e-4f && !(std::isnan(m[k]) && std::isnan(fr))) {
        NoteVerify("sub_82244F70", false, std::bit_cast<uint32_t>(m[k]), std::bit_cast<uint32_t>(fr));
        ok = false;
        break;
      }
    }
    if (ok) NoteVerify("sub_82244F70", true);
    return true;
  }
#endif

  StoreMat3x4Host(base + dst_va, m);
  rex::memory::MarkStoreCards(dst_va, 48u);
  return true;
}

// ----------------------------------------------------------------------------
// sub_822C8828: Wide-string width measure with inline RB-tree lookup (2.7% UI RT)
// ----------------------------------------------------------------------------
[[gnu::hot]] bool MeasureStringWidthOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t font_va = ctx.r3.u32;
  const uint32_t str_va = ctx.r4.u32;
  if (str_va == 0u) {
    ctx.r3.u64 = 0u;
    return true;
  }
  if (!IsValidGuestPtr(font_va) || !IsValidGuestPtr(str_va)) return false;

  const uint32_t tree_hdr = LoadBe32(base, font_va + 60u);
  const uint32_t tree_root = LoadBe32(base, tree_hdr + 4u);
  const uint32_t default_glyph = LoadBe32(base, font_va + 72u);
  const uint32_t fixed_mode = LoadBe32(base, font_va + 36u);
  const uint32_t fixed_digits = LoadBe32(base, font_va + 44u);
  const float fixed_w = static_cast<float>(static_cast<int32_t>(LoadBe32(base, font_va + 40u)));
  const float space_w = static_cast<float>(static_cast<double>(LoadBe32(base, font_va + 76u)));
  const float scale = LoadBeF32(base, font_va + 48u);

  float acc = 0.0f;
  for (uint32_t p = str_va;; p += 2u) {
    const uint16_t ch = LoadBe16(base, p);
    if (ch == 0u) break;
    if (ch == 95u) continue;  // '_'
    float adv;
    if (ch == 32u) {  // ' '
      adv = space_w;
    } else {
      uint32_t best = tree_hdr;
      uint32_t node = tree_root;
      while (node != 0u) {
        const uint16_t k = LoadBe16(base, node + 16u);
        if (k < ch) {
          node = LoadBe32(base, node + 12u);
        } else {
          best = node;
          node = LoadBe32(base, node + 8u);
        }
      }
      if (best != tree_hdr && ch < LoadBe16(base, best + 16u)) {
        best = tree_hdr;
      }
      const uint32_t glyph = (best != tree_hdr) ? LoadBe32(base, best + 20u) : default_glyph;
      if (fixed_mode != 0u || (fixed_digits != 0u && ch >= 48u && ch <= 57u)) {
        adv = fixed_w;
      } else {
        adv = static_cast<float>(static_cast<int32_t>(LoadBe32(base, glyph + 20u)));
      }
    }
    acc = std::fmaf(adv, scale, acc);
  }

  if (LoadBe32(base, 0x82577CF0u) != 0u) {
    acc *= std::bit_cast<float>(0x3F99999Au);  // 1.2f
  }
  const uint32_t res = static_cast<uint32_t>(rex::ppc::fctidz(static_cast<double>(acc)));

#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_822C8828(ref_ctx, base);
    NoteVerify("sub_822C8828", res == ref_ctx.r3.u32, res, ref_ctx.r3.u32);
  }
#endif

  ctx.r3.u64 = res;
  return true;
}

// ----------------------------------------------------------------------------
// sub_82251548: Recursive skeleton hierarchy world-matrix tree walk (15.3% MT)
//   r3 = parent_world_mat VA (3x4 BE), r4 = bone_node VA (may be 0),
//   r5 = world_mats_out base VA, r6 = local_mats_in base VA, r7 = scales base VA.
//   Exact match to renut_recomp.22.cpp:17580-17760 (including (r7 + idx*12) & ~15).
// ----------------------------------------------------------------------------
namespace {
#if defined(__aarch64__)
[[gnu::hot]] static void UpdateBoneWorldRec(uint8_t* base, float32x4_t p0, float32x4_t p1, float32x4_t p2,
                                                      uint32_t node, uint32_t world_base, uint32_t local_base,
                                                      uint32_t scale_base, float32x4_t v_mul, float32x4_t v_add,
                                                      uint32_t& min_out, uint32_t& max_out) noexcept {
  alignas(16) static constexpr float kRow3[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  const float32x4_t b3 = vld1q_f32(kRow3);
  while (node != 0u) {
    const uint32_t next_sibling = LoadBe32(base, node + 56u);
    if (next_sibling) __builtin_prefetch(base + next_sibling, 0, 1);
    const uint32_t idx = LoadBe32(base, node + 124u);
    const uint32_t mat_off = idx * 48u;
    const uint8_t* loc_p = base + local_base + mat_off;
    float32x4_t b0 = LoadBeVec4(loc_p + 0);
    float32x4_t b1 = LoadBeVec4(loc_p + 16);
    float32x4_t b2 = LoadBeVec4(loc_p + 32);

    const uint32_t sc_ea = (scale_base + idx * 12u) & ~15u;
    const float32x4_t sc_raw = LoadBeVec4(base + sc_ea);
    const float32x4_t sc = vfmaq_f32(v_add, sc_raw, v_mul);
    b0 = vmulq_f32(b0, sc);
    b1 = vmulq_f32(b1, sc);
    b2 = vmulq_f32(b2, sc);

    float32x4_t w0 = vmulq_laneq_f32(b0, p0, 0);
    float32x4_t w1 = vmulq_laneq_f32(b0, p1, 0);
    float32x4_t w2 = vmulq_laneq_f32(b0, p2, 0);
    w0 = vfmaq_laneq_f32(w0, b1, p0, 1);
    w1 = vfmaq_laneq_f32(w1, b1, p1, 1);
    w2 = vfmaq_laneq_f32(w2, b1, p2, 1);
    w0 = vfmaq_laneq_f32(w0, b2, p0, 2);
    w1 = vfmaq_laneq_f32(w1, b2, p1, 2);
    w2 = vfmaq_laneq_f32(w2, b2, p2, 2);
    w0 = vfmaq_laneq_f32(w0, b3, p0, 3);
    w1 = vfmaq_laneq_f32(w1, b3, p1, 3);
    w2 = vfmaq_laneq_f32(w2, b3, p2, 3);

    const uint32_t out_va = world_base + mat_off;
    uint8_t* out_p = base + out_va;
    StoreBeVec4(out_p + 0, w0);
    StoreBeVec4(out_p + 16, w1);
    StoreBeVec4(out_p + 32, w2);
    if (out_va < min_out) min_out = out_va;
    if (out_va + 48u > max_out) max_out = out_va + 48u;

    const uint32_t child = LoadBe32(base, node + 52u);
    if (child != 0u) {
      UpdateBoneWorldRec(base, w0, w1, w2, child, world_base, local_base, scale_base, v_mul, v_add, min_out, max_out);
    }
    node = next_sibling;
  }
}
#else
inline void UpdateBoneWorldRec(uint8_t* base, const float parent[12], uint32_t node, uint32_t world_base,
                               uint32_t local_base, uint32_t scale_base, const float v_mul[4], const float v_add[4],
                               uint32_t& min_out, uint32_t& max_out) noexcept {
  while (node != 0u) {
    const uint32_t idx = LoadBe32(base, node + 124u);
    const uint32_t mat_off = idx * 48u;
    float loc[12];
    LoadMat3x4Host(loc, base + local_base + mat_off);
    const uint32_t sc_ea = (scale_base + idx * 12u) & ~15u;
    float sc[4];
    for (int k = 0; k < 4; ++k) {
      sc[k] = LoadBeF32(base, sc_ea + k * 4u) * v_mul[k] + v_add[k];
    }
    for (int r = 0; r < 3; ++r) {
      for (int c = 0; c < 4; ++c) loc[r * 4 + c] *= sc[c];
    }
    float world[12];
    for (int r = 0; r < 3; ++r) {
      const float ax = parent[r * 4 + 0], ay = parent[r * 4 + 1], az = parent[r * 4 + 2], aw = parent[r * 4 + 3];
      for (int c = 0; c < 4; ++c) {
        float acc = ax * loc[0 + c];
        acc = (ay * loc[4 + c]) + acc;
        acc = (az * loc[8 + c]) + acc;
        acc = (aw * (c == 3 ? 1.0f : 0.0f)) + acc;
        world[r * 4 + c] = acc;
      }
    }
    const uint32_t out_va = world_base + mat_off;
    StoreMat3x4Host(base + out_va, world);
    if (out_va < min_out) min_out = out_va;
    if (out_va + 48u > max_out) max_out = out_va + 48u;

    const uint32_t child = LoadBe32(base, node + 52u);
    if (child != 0u) {
      UpdateBoneWorldRec(base, world, child, world_base, local_base, scale_base, v_mul, v_add, min_out, max_out);
    }
    node = LoadBe32(base, node + 56u);
  }
}
#endif
}  // namespace

[[gnu::hot]] bool UpdateBoneWorldMatricesOverride(PPCContext& ctx, uint8_t* base) {
  if (!NativesEnabled()) [[unlikely]] return false;
  const uint32_t parent_va = ctx.r3.u32;
  const uint32_t node_va = ctx.r4.u32;
  const uint32_t world_base = ctx.r5.u32;
  const uint32_t local_base = ctx.r6.u32;
  const uint32_t scale_base = ctx.r7.u32;
  if (node_va == 0u) return true;
  if (!IsValidGuestPtr(parent_va) || !IsValidGuestPtr(node_va) || !IsValidGuestPtr(world_base) ||
      !IsValidGuestPtr(local_base) || !IsValidGuestPtr(scale_base)) {
    return false;
  }
  if ((parent_va & 15u) != 0u) return false;
  ctx.fpscr.enableFlushMode();

  uint32_t min_out = 0xFFFFFFFFu;
  uint32_t max_out = 0u;
#if defined(__aarch64__)
  const float32x4_t v_mul = LoadBeVec4(base + 0x820457B0u);
  const float32x4_t v_add = LoadBeVec4(base + 0x820457A0u);
  const float32x4_t p0 = LoadBeVec4(base + parent_va + 0);
  const float32x4_t p1 = LoadBeVec4(base + parent_va + 16);
  const float32x4_t p2 = LoadBeVec4(base + parent_va + 32);
  UpdateBoneWorldRec(base, p0, p1, p2, node_va, world_base, local_base, scale_base, v_mul, v_add, min_out, max_out);
#else
  float v_mul[4], v_add[4], parent[12];
  for (int k = 0; k < 4; ++k) {
    v_mul[k] = LoadBeF32(base, 0x820457B0u + k * 4u);
    v_add[k] = LoadBeF32(base, 0x820457A0u + k * 4u);
  }
  LoadMat3x4Host(parent, base + parent_va);
  UpdateBoneWorldRec(base, parent, node_va, world_base, local_base, scale_base, v_mul, v_add, min_out, max_out);
#endif
  if (max_out > min_out) {
    rex::memory::MarkStoreCards(min_out, max_out - min_out);
  }

#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn() && max_out > min_out && (max_out - min_out) <= 16384u) {
    const uint32_t len = max_out - min_out;
    uint8_t got[16384];
    std::memcpy(got, base + min_out, len);
    PPCContext ref_ctx = ctx;
    __imp__sub_82251548(ref_ctx, base);
    bool ok = true;
    uint32_t bad_a = 0, bad_b = 0;
    for (uint32_t off = 0; off < len; off += 4u) {
      const uint32_t ga = LoadBe32(got, off);
      const uint32_t rb = LoadBe32(base + min_out, off);
      if (ga != rb) {
        const float gf = std::bit_cast<float>(ga);
        const float rf = std::bit_cast<float>(rb);
        if (!(std::fabs(gf - rf) <= 1e-4f)) {
          ok = false;
          bad_a = ga;
          bad_b = rb;
          break;
        }
      }
    }
    NoteVerify("sub_82251548", ok, bad_a, bad_b);
    std::memcpy(base + min_out, got, len);
  }
#endif
  return true;
}

// ----------------------------------------------------------------------------
// Direct C++ texture object bind helper (sub_822AAB90), shared with state.cpp
// ----------------------------------------------------------------------------
[[gnu::hot]] void BindTextureObjDirect(PPCContext& ctx, uint8_t* base, uint32_t tex_obj, uint32_t sampler) {
  if (sampler < 16u && LoadBe32(base, 0x82577C70u + (sampler << 2)) == tex_obj) [[likely]] {
#if !REX_PLATFORM_SWITCH
    if (NativesVerifyOn()) {
      const uint32_t dev = ActiveDeviceVa(base);
      const uint32_t samp_cfg = LoadBe32(base, tex_obj + 28u);
      const uint32_t d3d_tex = LoadBe32(base, tex_obj + 32u);
      const bool ok = (LoadBe32(base, 0x82577CB0u + (sampler << 2)) == samp_cfg) &&
                      (!juiced2::d3d::Active() || juiced2::d3d::VerifyTextureCacheHit(dev, sampler, d3d_tex));
      NoteVerify("TexCacheHit", ok, sampler, d3d_tex);
    }
#endif
    return;
  }
  const uint32_t dev = ActiveDeviceVa(base);
  const bool direct = juiced2::d3d::Active();
  const uint32_t samp_cfg = LoadBe32(base, tex_obj + 28u);
  const uint32_t samp_cache_va = 0x82577CB0u + (sampler << 2);
  if (LoadBe32(base, samp_cache_va) != samp_cfg) {
    StoreBe32(base, samp_cache_va, samp_cfg);
    if (direct && dev) [[likely]] {
      juiced2::d3d::ApplySamplerCfg(dev, sampler, base + samp_cfg + 8u);
    } else {
      ctx.r3.u64 = samp_cfg + 8u;
      ctx.r4.u64 = sampler;
      __imp__sub_822AB2C0(ctx, base);
    }
  }
  const uint32_t d3d_tex = LoadBe32(base, tex_obj + 32u);
  if (direct) [[likely]] {
    juiced2::d3d::SetTexture(dev, sampler, d3d_tex);
  } else {
    ctx.r3.u64 = dev;
    ctx.r4.u64 = sampler;
    ctx.r5.u64 = d3d_tex;
    ctx.r6.u64 = 1ull << (31u - (sampler & 31u));
    sub_8238B6B8(ctx, base);
  }
  if (sampler < 16u) {
    StoreBe32(base, 0x82577C70u + (sampler << 2), tex_obj);
  }
}

}  // namespace juiced2

// ============================================================================
// 0.8.0 Direct REX_HOOK_RAW Natives (Core 0, Core 2, Core 3 XAudio NEON)
// ============================================================================

namespace {

// ----------------------------------------------------------------------------
// Core 2 Math: 4x4 * 3x4 affine matrix multiply (sub_822949B8)
// ----------------------------------------------------------------------------
#if defined(__aarch64__)
[[gnu::always_inline]] inline void Mat4x4Mul3x4Be(uint8_t* dst, const uint8_t* a, const uint8_t* b) noexcept {
  const float32x4_t a0 = LoadBeVec4(a + 0);
  const float32x4_t a1 = LoadBeVec4(a + 16);
  const float32x4_t a2 = LoadBeVec4(a + 32);
  const float32x4_t a3 = LoadBeVec4(a + 48);
  const float32x4_t b0 = LoadBeVec4(b + 0);
  const float32x4_t b1 = LoadBeVec4(b + 16);
  const float32x4_t b2 = LoadBeVec4(b + 32);
  alignas(16) static constexpr float kRow3[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  const float32x4_t b3 = vld1q_f32(kRow3);

  float32x4_t o0 = vmulq_laneq_f32(b0, a0, 0);
  float32x4_t o1 = vmulq_laneq_f32(b0, a1, 0);
  float32x4_t o2 = vmulq_laneq_f32(b0, a2, 0);
  float32x4_t o3 = vmulq_laneq_f32(b0, a3, 0);

  o0 = vfmaq_laneq_f32(o0, b1, a0, 1);
  o1 = vfmaq_laneq_f32(o1, b1, a1, 1);
  o2 = vfmaq_laneq_f32(o2, b1, a2, 1);
  o3 = vfmaq_laneq_f32(o3, b1, a3, 1);

  o0 = vfmaq_laneq_f32(o0, b2, a0, 2);
  o1 = vfmaq_laneq_f32(o1, b2, a1, 2);
  o2 = vfmaq_laneq_f32(o2, b2, a2, 2);
  o3 = vfmaq_laneq_f32(o3, b2, a3, 2);

  o0 = vfmaq_laneq_f32(o0, b3, a0, 3);
  o1 = vfmaq_laneq_f32(o1, b3, a1, 3);
  o2 = vfmaq_laneq_f32(o2, b3, a2, 3);
  o3 = vfmaq_laneq_f32(o3, b3, a3, 3);

  StoreBeVec4(dst + 0, o0);
  StoreBeVec4(dst + 16, o1);
  StoreBeVec4(dst + 32, o2);
  StoreBeVec4(dst + 48, o3);
}
#else
inline void Mat4x4Mul3x4Be(uint8_t* dst, const uint8_t* a, const uint8_t* b) noexcept {
  float fa[16], fb[12], fo[16];
  for (int i = 0; i < 16; ++i) fa[i] = LoadBeF32Ptr(a + i * 4);
  for (int i = 0; i < 12; ++i) fb[i] = LoadBeF32Ptr(b + i * 4);
  for (int r = 0; r < 4; ++r) {
    const float ax = fa[r * 4 + 0], ay = fa[r * 4 + 1], az = fa[r * 4 + 2], aw = fa[r * 4 + 3];
    for (int c = 0; c < 4; ++c) {
      float acc = ax * fb[0 + c];
      acc = (ay * fb[4 + c]) + acc;
      acc = (az * fb[8 + c]) + acc;
      if (c == 3) acc = (aw * 1.0f) + acc;
      fo[r * 4 + c] = acc;
    }
  }
  for (int i = 0; i < 16; ++i) StoreBeF32Ptr(dst + i * 4, fo[i]);
}
#endif

// ----------------------------------------------------------------------------
// Core 2 Math: Normalize 3 columns of 3x4 matrix + output column lengths (sub_820916A8)
// ----------------------------------------------------------------------------
inline void NormalizeMat3x4Cols(uint8_t* mat_p, uint8_t* scales_p) noexcept {
  float m[12];
  LoadMat3x4Host(m, mat_p);
  for (int col = 0; col < 3; ++col) {
    const float x = m[0 + col], y = m[4 + col], z = m[8 + col];
    const float len = std::sqrt(std::fmaf(z, z, std::fmaf(x, x, y * y)));
    const float inv = 1.0f / len;
    StoreBeF32Ptr(scales_p + col * 4, len);
    m[0 + col] = x * inv;
    m[4 + col] = y * inv;
    m[8 + col] = z * inv;
  }
  StoreMat3x4Host(mat_p, m);
}

// ----------------------------------------------------------------------------
// Core 2 Math: Double-buffered frame matrix reader (sub_820B7EC8)
// ----------------------------------------------------------------------------
[[gnu::always_inline]] inline uint32_t SelectPrevFrameMat(const uint8_t* base, uint32_t buf_va) noexcept {
  const uint32_t t0 = LoadBe32(base, buf_va + 96u);
  const uint32_t t1 = LoadBe32(base, buf_va + 100u);
  const uint32_t cur = LoadBe32(base, 0x824AE7D0u);
  if (t0 >= cur) return buf_va + 48u;
  if (t1 >= cur) return buf_va;
  return buf_va + ((t0 < t1) ? 48u : 0u);
}

// ----------------------------------------------------------------------------
// Core 2 Math: Frustum sphere cull (sub_822EC838)
// ----------------------------------------------------------------------------
[[gnu::always_inline]] inline uint32_t FrustumCullSphereRaw(const uint8_t* base, uint32_t frustum_va,
                                                            float sx, float sy, float sz, float sr) noexcept {
  if (sr == 0.0f) return 0u;
  const uint8_t* const f = base + frustum_va;
  const float p0x = LoadBeF32Ptr(f + 204), p0y = LoadBeF32Ptr(f + 208), p0z = LoadBeF32Ptr(f + 212);
  if (std::fmaf(p0x, sx, std::fmaf(p0y, sy, p0z * sz)) > LoadBeF32Ptr(f + 256) + sr) return 0u;

  const float p1x = LoadBeF32Ptr(f + 188), p1y = LoadBeF32Ptr(f + 192), p1z = LoadBeF32Ptr(f + 196);
  if (std::fmaf(p1x, sx, std::fmaf(p1y, sy, p1z * sz)) > LoadBeF32Ptr(f + 252) + sr) return 0u;

  const float nzx = LoadBeF32Ptr(f + 316), nzy = LoadBeF32Ptr(f + 320), nzz = LoadBeF32Ptr(f + 324);
  const float f348 = LoadBeF32Ptr(f + 348);
  const float zdot = std::fmaf(nzx, sx, std::fmaf(nzy, sy, nzz * sz));
  if (zdot < (LoadBeF32Ptr(f + 180) + f348) - sr) return 0u;

  const float p3x = LoadBeF32Ptr(f + 220), p3y = LoadBeF32Ptr(f + 224), p3z = LoadBeF32Ptr(f + 228);
  if (std::fmaf(p3x, sx, std::fmaf(p3y, sy, p3z * sz)) > LoadBeF32Ptr(f + 260) + sr) return 0u;

  const float p4x = LoadBeF32Ptr(f + 236), p4y = LoadBeF32Ptr(f + 240), p4z = LoadBeF32Ptr(f + 244);
  if (std::fmaf(p4x, sx, std::fmaf(p4y, sy, p4z * sz)) > LoadBeF32Ptr(f + 264) + sr) return 0u;

  if (zdot > (LoadBeF32Ptr(f + 184) + f348) + sr) return 0u;
  return 1u;
}

// ----------------------------------------------------------------------------
// Core 2: Recursive scene-graph matrix updater (sub_822F0B88 + sub_82304E28)
// ----------------------------------------------------------------------------
#if defined(__aarch64__)
[[gnu::hot]] static void UpdateSceneGraphRec(PPCContext& ctx, uint8_t* base, uint32_t node_va, bool has_parent,
                                             uint32_t parent_va, float32x4_t p0, float32x4_t p1, float32x4_t p2) {
  bool child_has_parent = false;
  float32x4_t w0{}, w1{}, w2{};
  const uint32_t cb_obj = LoadBe32(base, node_va + 96u);
  if (cb_obj != 0u && LoadBe32(base, node_va + 104u) == 0u) [[unlikely]] {
    StoreBe32(base, node_va + 104u, 1u);
    rex::memory::MarkStoreCards(node_va + 104u, 4u);
    const uint32_t vfn = LoadBe32(base, LoadBe32(base, cb_obj) + 4u);
    ctx.r3.u64 = cb_obj;
    CallGuestIndirect(ctx, base, vfn);
    StoreBe32(base, node_va + 104u, 0u);
    rex::memory::MarkStoreCards(node_va + 104u, 4u);
  } else {
    const uint32_t par = LoadBe32(base, node_va + 32u);
    const uint32_t loc_va = (node_va + 48u) & ~0xFu;
    const float32x4_t b0 = LoadBeVec4(base + loc_va + 0);
    const float32x4_t b1 = LoadBeVec4(base + loc_va + 16);
    const float32x4_t b2 = LoadBeVec4(base + loc_va + 32);
    if (par != 0u) {
      float32x4_t a0, a1, a2;
      if (has_parent && par == parent_va) [[likely]] {
        a0 = p0;
        a1 = p1;
        a2 = p2;
      } else {
        const uint32_t pbuf = par + 112u;
        const uint32_t pt0 = LoadBe32(base, pbuf + 96u);
        const uint32_t pt1 = LoadBe32(base, pbuf + 100u);
        const uint32_t pslot = (pt0 < pt1) ? 1u : 0u;
        const uint32_t pmat_va = (pbuf + pslot * 48u) & ~0xFu;
        a0 = LoadBeVec4(base + pmat_va + 0);
        a1 = LoadBeVec4(base + pmat_va + 16);
        a2 = LoadBeVec4(base + pmat_va + 32);
      }
      alignas(16) static constexpr float kRow3[4] = {0.0f, 0.0f, 0.0f, 1.0f};
      const float32x4_t b3 = vld1q_f32(kRow3);
      w0 = vmulq_laneq_f32(b0, a0, 0);
      w1 = vmulq_laneq_f32(b0, a1, 0);
      w2 = vmulq_laneq_f32(b0, a2, 0);
      w0 = vfmaq_laneq_f32(w0, b1, a0, 1);
      w1 = vfmaq_laneq_f32(w1, b1, a1, 1);
      w2 = vfmaq_laneq_f32(w2, b1, a2, 1);
      w0 = vfmaq_laneq_f32(w0, b2, a0, 2);
      w1 = vfmaq_laneq_f32(w1, b2, a1, 2);
      w2 = vfmaq_laneq_f32(w2, b2, a2, 2);
      w0 = vfmaq_laneq_f32(w0, b3, a0, 3);
      w1 = vfmaq_laneq_f32(w1, b3, a1, 3);
      w2 = vfmaq_laneq_f32(w2, b3, a2, 3);
    } else {
      w0 = b0;
      w1 = b1;
      w2 = b2;
    }

    const uint32_t buf_va = node_va + 112u;
    const uint32_t t0 = LoadBe32(base, buf_va + 96u);
    const uint32_t t1 = LoadBe32(base, buf_va + 100u);
    uint32_t slot = (t0 < t1) ? 1u : 0u;
    const uint32_t cur_frame = LoadBe32(base, 0x824AE7D0u);
    if (LoadBe32(base, buf_va + 96u + slot * 4u) < cur_frame) {
      slot = 1u - slot;
      StoreBe32(base, buf_va + 96u + slot * 4u, cur_frame);
      rex::memory::MarkStoreCards(buf_va + 96u + slot * 4u, 4u);
    }
    const uint32_t dst_va = buf_va + slot * 48u;
    StoreBeVec4(base + dst_va + 0, w0);
    StoreBeVec4(base + dst_va + 16, w1);
    StoreBeVec4(base + dst_va + 32, w2);
    rex::memory::MarkStoreCards(dst_va, 48u);
    child_has_parent = ((dst_va & 0xFu) == 0u);
  }

  uint32_t it = LoadBe32(base, node_va + 276u);
  uint32_t end = LoadBe32(base, node_va + 280u);
  while (it != end) {
    const uint32_t child = LoadBe32(base, it + 4u);
    const uint32_t vfn = LoadBe32(base, LoadBe32(base, child) + 4u);
    if (vfn == 0x822F0B88u) [[likely]] {
      UpdateSceneGraphRec(ctx, base, child, child_has_parent, node_va, w0, w1, w2);
    } else {
      ctx.r3.u64 = child;
      CallGuestIndirect(ctx, base, vfn);
    }
    it += 8u;
    end = LoadBe32(base, node_va + 280u);
  }
}
#else
[[gnu::hot]] static void UpdateSceneGraphRec(PPCContext& ctx, uint8_t* base, uint32_t node_va, bool has_parent,
                                             uint32_t parent_va, const float* pmat) {
  bool child_has_parent = false;
  float world[12];
  const uint32_t cb_obj = LoadBe32(base, node_va + 96u);
  if (cb_obj != 0u && LoadBe32(base, node_va + 104u) == 0u) [[unlikely]] {
    StoreBe32(base, node_va + 104u, 1u);
    rex::memory::MarkStoreCards(node_va + 104u, 4u);
    const uint32_t vfn = LoadBe32(base, LoadBe32(base, cb_obj) + 4u);
    ctx.r3.u64 = cb_obj;
    CallGuestIndirect(ctx, base, vfn);
    StoreBe32(base, node_va + 104u, 0u);
    rex::memory::MarkStoreCards(node_va + 104u, 4u);
  } else {
    const uint32_t par = LoadBe32(base, node_va + 32u);
    float loc[12];
    LoadMat3x4Host(loc, base + ((node_va + 48u) & ~0xFu));
    if (par != 0u) {
      float pm[12];
      const float* a = pmat;
      if (!has_parent || par != parent_va) {
        const uint32_t pbuf = par + 112u;
        const uint32_t pt0 = LoadBe32(base, pbuf + 96u);
        const uint32_t pt1 = LoadBe32(base, pbuf + 100u);
        const uint32_t pslot = (pt0 < pt1) ? 1u : 0u;
        LoadMat3x4Host(pm, base + ((pbuf + pslot * 48u) & ~0xFu));
        a = pm;
      }
      Mat3x4MulHost(world, a, loc);
    } else {
      std::memcpy(world, loc, sizeof(world));
    }

    const uint32_t buf_va = node_va + 112u;
    const uint32_t t0 = LoadBe32(base, buf_va + 96u);
    const uint32_t t1 = LoadBe32(base, buf_va + 100u);
    uint32_t slot = (t0 < t1) ? 1u : 0u;
    const uint32_t cur_frame = LoadBe32(base, 0x824AE7D0u);
    if (LoadBe32(base, buf_va + 96u + slot * 4u) < cur_frame) {
      slot = 1u - slot;
      StoreBe32(base, buf_va + 96u + slot * 4u, cur_frame);
      rex::memory::MarkStoreCards(buf_va + 96u + slot * 4u, 4u);
    }
    const uint32_t dst_va = buf_va + slot * 48u;
    StoreMat3x4Host(base + dst_va, world);
    rex::memory::MarkStoreCards(dst_va, 48u);
    child_has_parent = ((dst_va & 0xFu) == 0u);
  }

  uint32_t it = LoadBe32(base, node_va + 276u);
  uint32_t end = LoadBe32(base, node_va + 280u);
  while (it != end) {
    const uint32_t child = LoadBe32(base, it + 4u);
    const uint32_t vfn = LoadBe32(base, LoadBe32(base, child) + 4u);
    if (vfn == 0x822F0B88u) [[likely]] {
      UpdateSceneGraphRec(ctx, base, child, child_has_parent, node_va, world);
    } else {
      ctx.r3.u64 = child;
      CallGuestIndirect(ctx, base, vfn);
    }
    it += 8u;
    end = LoadBe32(base, node_va + 280u);
  }
}
#endif

// ----------------------------------------------------------------------------
// Core 3 XAudio NEON: LinearVector::ProcessBlock<short,1> (sub_823C4390)
//   Exact bit-for-bit port of banjo_xaudio_native.cpp for Juiced 2's XDK.
// ----------------------------------------------------------------------------
struct XAudioSrcPlan {
  uint32_t st = 0, src = 0, dst = 0;
  int32_t count = 0;
  uint32_t groups = 0;
  int64_t step = 0, pos = 0;
};

inline bool PrepareXAudioSrc(PPCContext& ctx, uint8_t* base, XAudioSrcPlan& p) noexcept {
  p.st = ctx.r7.u32;
  p.src = ctx.r3.u32;
  p.dst = ctx.r5.u32;
  p.count = ctx.r6.s32;
  if (p.count <= 0 || (p.dst & 15u) || (p.src & 1u) || !RangeOk(p.st, 52u)) return false;
  const uint8_t* const s = GuestHostPtr(base, p.st);
  if (s[13] == 0u) return false;
  p.groups = uint32_t(p.count + 7) / 8u;
  if (!RangeOk(p.dst, uint64_t(p.groups) * 32ull)) return false;
  const double f9 = double(LoadBeF32Ptr(s + 44)) * 4294967296.0;
  const double f8 = double(LoadBeF32Ptr(s + 48)) * 4294967296.0;
  p.step = rex::ppc::fctidz(f9);
  p.pos = rex::ppc::fctidz(f8);
  const uint64_t n = uint64_t(p.groups) * 8ull;
  if (p.step < 0 || p.pos < 0 || p.step > (int64_t(1) << 40) || p.pos > (int64_t(1) << 40)) return false;
  const uint64_t last = (uint64_t(p.pos) + (n - 1ull) * uint64_t(p.step)) >> 32;
  if (last > 0x3FFFFFFFull) return false;
  if (!RangeOk(p.src, 2ull * last + 4ull)) return false;
  const uint64_t out_end = uint64_t(p.dst) + n * 4ull;
  if (uint64_t(p.src) < out_end && uint64_t(p.dst) < uint64_t(p.src) + 2ull * last + 4ull) return false;
  if (uint64_t(p.st) < out_end && uint64_t(p.dst) < uint64_t(p.st) + 52ull) return false;
  return true;
}

[[gnu::hot]] void ExecuteXAudioSrc(PPCContext& ctx, uint8_t* base, const XAudioSrcPlan& p) noexcept {
  uint8_t* const s = GuestHostPtr(base, p.st);
  const uint8_t* const src = GuestHostPtr(base, p.src);
  uint8_t* const out = GuestHostPtr(base, p.dst);

  const float v0f = LoadBeF32Ptr(s + 36);
  const float v1f = LoadBeF32Ptr(s + 40);
  ctx.fpscr.disableFlushMode();
  const double f12 = double(float(double(v1f) - double(v0f)));
  const double f3 = double(float(double(int64_t(p.count))));
  const float delta = float(f12 / f3);
  StoreBe32Ptr(s + 36, std::bit_cast<uint32_t>(v1f));

  ctx.fpscr.enableFlushModeUnconditional();
  const float d8 = rex::ppc::DoubleToSingleAnyMode(rex::ppc::MulSingleAnyMode(double(delta), 8.0));
  const uint32_t step_lo = uint32_t(p.step);
  const uint32_t pos_lo = uint32_t(p.pos);
  uint64_t r11 = uint64_t(p.pos);
  uint32_t r3 = p.src;

#if defined(__aarch64__)
  const float32x4_t vdelta = vdupq_n_f32(delta);
  const float32x4_t vstart = vdupq_n_f32(v0f);
  const float32x4_t vd8 = vdupq_n_f32(d8);
  const float32x4_t k0 = {0.0f, 1.0f, 2.0f, 3.0f};
  const float32x4_t k4 = {4.0f, 5.0f, 6.0f, 7.0f};
  float32x4_t volA = vaddq_f32(vmulq_f32(vdelta, k0), vstart);
  float32x4_t volB = vaddq_f32(vmulq_f32(vdelta, k4), vstart);
  const uint32x4_t lane0 = {0u, 1u, 2u, 3u};
  uint32x4_t fracA = vaddq_u32(vmulq_n_u32(lane0, step_lo), vdupq_n_u32(pos_lo));
  uint32x4_t fracB = vaddq_u32(vmulq_n_u32(vaddq_u32(lane0, vdupq_n_u32(4u)), step_lo), vdupq_n_u32(pos_lo));
  const uint32x4_t inc = vdupq_n_u32(step_lo * 8u);
  const float32x4_t k15 = vdupq_n_f32(std::bit_cast<float>(0x38000000u));
  const float32x4_t k31 = vdupq_n_f32(std::bit_cast<float>(0x30000000u));
  uint8_t* o = out;
  for (uint32_t g = 0; g < p.groups; ++g) {
    int16_t a[8], b[8];
    for (int k = 0; k < 8; ++k) {
      const uint32_t at = (uint32_t(r11 >> 32) << 1) + (r3 - p.src);
      r11 += uint64_t(p.step);
      a[k] = LoadBeS16Ptr(src + at);
      b[k] = LoadBeS16Ptr(src + at + 2);
    }
    const int16x8_t sa = vld1q_s16(a), sb = vld1q_s16(b);
    const float32x4_t x0A = vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(sa))), k15);
    const float32x4_t x0B = vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(sa))), k15);
    const float32x4_t x1A = vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(sb))), k15);
    const float32x4_t x1B = vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(sb))), k15);
    const float32x4_t fA = vmulq_f32(vcvtq_f32_u32(vshrq_n_u32(fracA, 1)), k31);
    const float32x4_t fB = vmulq_f32(vcvtq_f32_u32(vshrq_n_u32(fracB, 1)), k31);
    r3 += uint32_t(r11 >> 32) << 1;
    r11 &= 0xFFFFFFFFull;
    const float32x4_t v24 = vmulq_f32(x0A, volA), v23 = vmulq_f32(x0B, volB);
    const float32x4_t v22 = vmulq_f32(fA, volA), v20 = vmulq_f32(fB, volB);
    const float32x4_t v21 = vsubq_f32(x1A, x0A), v19 = vsubq_f32(x1B, x0B);
    const float32x4_t outA = vaddq_f32(vmulq_f32(v21, v22), v24);
    const float32x4_t outB = vaddq_f32(vmulq_f32(v19, v20), v23);
    vst1q_u8(o, vrev32q_u8(vreinterpretq_u8_f32(outA)));
    vst1q_u8(o + 16, vrev32q_u8(vreinterpretq_u8_f32(outB)));
    o += 32;
    fracA = vaddq_u32(fracA, inc);
    fracB = vaddq_u32(fracB, inc);
    volA = vaddq_f32(volA, vd8);
    volB = vaddq_f32(volB, vd8);
  }
#else
  float vol[8];
  uint32_t frac[8];
  for (int k = 0; k < 8; ++k) {
    vol[k] = float(delta * float(k)) + v0f;
    frac[k] = pos_lo + uint32_t(k) * step_lo;
  }
  uint8_t* o = out;
  for (uint32_t g = 0; g < p.groups; ++g) {
    int16_t a[8], b[8];
    for (int k = 0; k < 8; ++k) {
      const uint32_t at = (uint32_t(r11 >> 32) << 1) + (r3 - p.src);
      r11 += uint64_t(p.step);
      a[k] = LoadBeS16Ptr(src + at);
      b[k] = LoadBeS16Ptr(src + at + 2);
    }
    r3 += uint32_t(r11 >> 32) << 1;
    r11 &= 0xFFFFFFFFull;
    for (int k = 0; k < 8; ++k) {
      const float x0 = float(a[k]) * std::bit_cast<float>(0x38000000u);
      const float x1 = float(b[k]) * std::bit_cast<float>(0x38000000u);
      const float f = float(frac[k] >> 1) * std::bit_cast<float>(0x30000000u);
      const float y = (x1 - x0) * (f * vol[k]) + x0 * vol[k];
      StoreBe32Ptr(o + 4 * k, std::bit_cast<uint32_t>(y));
      frac[k] += step_lo * 8u;
      vol[k] = vol[k] + d8;
    }
    o += 32;
  }
#endif
  rex::memory::MarkStoreCards(p.dst, p.groups * 32u);

  const uint32_t dst_end = p.dst + p.groups * 32u;
  const uint32_t frame_bytes = uint32_t(s[13]) << 1;
  uint32_t consumed = rex::ppc::divwu(r3 - LoadBe32Ptr(s + 0), frame_bytes);
  const uint32_t max_in = LoadBe32Ptr(s + 4);
  if (consumed > max_in) consumed = max_in;
  StoreBe32Ptr(s + 8, consumed);

  uint32_t written = (dst_end - LoadBe32Ptr(s + 20)) >> 2;
  const uint32_t max_out = LoadBe32Ptr(s + 24);
  if (written > max_out) written = max_out;
  StoreBe32Ptr(s + 28, written);

  ctx.f1.f64 = double(r11);
  ctx.r3.u64 = ctx.f1.u64;  // sub_8243C960 (u64tod) leaves the IEEE-754 double bit pattern in r3
  ctx.fpscr.disableFlushMode();
  const float new_pos = float(ctx.f1.f64 * std::bit_cast<double>(0x3DF0000000000000ull));
  StoreBe32Ptr(s + 48, std::bit_cast<uint32_t>(new_pos));
  rex::memory::MarkStoreCards(p.st, 52u);
}

// ----------------------------------------------------------------------------
// Core 3 XAudio NEON: 256-sample float channel mix accumulate / overwrite
//   Exact match to sub_823A3D58 (accumulate) and sub_823A3980 (CVolumeEffect::Process)
// ----------------------------------------------------------------------------
[[gnu::hot]] inline void MixChannelAccum256(uint8_t* dst, const uint8_t* src, const float v0[4],
                                            const float dv4[4]) noexcept {
#if defined(__aarch64__)
  float32x4_t v13 = vld1q_f32(v0);
  const float32x4_t step4 = vld1q_f32(dv4);
  const float32x4_t step8 = vaddq_f32(step4, step4);
  float32x4_t v12 = vaddq_f32(v13, step4);
  float32x4_t v11 = vaddq_f32(v13, step8);
  float32x4_t v10 = vaddq_f32(v13, vaddq_f32(step8, step4));
  const float32x4_t step16 = vaddq_f32(step8, step8);
  for (int i = 0; i < 16; ++i) {
    uint8_t* const dp = dst + i * 64;
    const uint8_t* const sp = src + i * 64;
    const float32x4_t s0 = LoadBeVec4(sp + 0), d0 = LoadBeVec4(dp + 0);
    const float32x4_t s1 = LoadBeVec4(sp + 16), d1 = LoadBeVec4(dp + 16);
    const float32x4_t s2 = LoadBeVec4(sp + 32), d2 = LoadBeVec4(dp + 32);
    const float32x4_t s3 = LoadBeVec4(sp + 48), d3 = LoadBeVec4(dp + 48);
    StoreBeVec4(dp + 0, vaddq_f32(vmulq_f32(s0, v13), d0));
    StoreBeVec4(dp + 16, vaddq_f32(vmulq_f32(s1, v12), d1));
    StoreBeVec4(dp + 32, vaddq_f32(vmulq_f32(s2, v11), d2));
    StoreBeVec4(dp + 48, vaddq_f32(vmulq_f32(s3, v10), d3));
    v13 = vaddq_f32(v13, step16);
    v12 = vaddq_f32(v12, step16);
    v11 = vaddq_f32(v11, step16);
    v10 = vaddq_f32(v10, step16);
  }
#else
  float v13[4], v12[4], v11[4], v10[4], step16[4];
  for (int k = 0; k < 4; ++k) {
    const float s4 = dv4[k];
    const float s8 = s4 + s4;
    v13[k] = v0[k];
    v12[k] = v13[k] + s4;
    v11[k] = v13[k] + s8;
    v10[k] = v13[k] + (s8 + s4);
    step16[k] = s8 + s8;
  }
  for (int i = 0; i < 16; ++i) {
    uint8_t* const dp = dst + i * 64;
    const uint8_t* const sp = src + i * 64;
    for (int k = 0; k < 4; ++k) {
      StoreBeF32Ptr(dp + 0 + k * 4, LoadBeF32Ptr(sp + 0 + k * 4) * v13[k] + LoadBeF32Ptr(dp + 0 + k * 4));
      StoreBeF32Ptr(dp + 16 + k * 4, LoadBeF32Ptr(sp + 16 + k * 4) * v12[k] + LoadBeF32Ptr(dp + 16 + k * 4));
      StoreBeF32Ptr(dp + 32 + k * 4, LoadBeF32Ptr(sp + 32 + k * 4) * v11[k] + LoadBeF32Ptr(dp + 32 + k * 4));
      StoreBeF32Ptr(dp + 48 + k * 4, LoadBeF32Ptr(sp + 48 + k * 4) * v10[k] + LoadBeF32Ptr(dp + 48 + k * 4));
      v13[k] += step16[k];
      v12[k] += step16[k];
      v11[k] += step16[k];
      v10[k] += step16[k];
    }
  }
#endif
}

[[gnu::hot]] inline void MixChannelOverwrite256(uint8_t* dst, const uint8_t* src, const float v0[4],
                                                const float dv4[4]) noexcept {
#if defined(__aarch64__)
  float32x4_t vol = vld1q_f32(v0);
  const float32x4_t step = vld1q_f32(dv4);
  for (int i = 0; i < 64; ++i) {
    const float32x4_t s = LoadBeVec4(src + i * 16);
    StoreBeVec4(dst + i * 16, vmulq_f32(s, vol));
    vol = vaddq_f32(vol, step);
  }
#else
  float vol[4] = {v0[0], v0[1], v0[2], v0[3]};
  for (int i = 0; i < 64; ++i) {
    for (int k = 0; k < 4; ++k) {
      StoreBeF32Ptr(dst + i * 16 + k * 4, LoadBeF32Ptr(src + i * 16 + k * 4) * vol[k]);
      vol[k] += dv4[k];
    }
  }
#endif
}

#if !REX_PLATFORM_SWITCH
std::mutex g_verify_xaudio_mu;
#endif

struct XAudioSpinlockGuard {
  PPCContext& ctx;
  uint8_t* base;
  static constexpr uint32_t kLockVa = 0x825A8550u;
  XAudioSpinlockGuard(PPCContext& c, uint8_t* b) : ctx(c), base(b) {
    __imp__KeRaiseIrqlToDpcLevel(ctx, base);
    const uint8_t old_irql = ctx.r3.u8;
    const uint32_t tid = ctx.r13.u32;
    uint32_t cnt = LoadBe32(base, kLockVa + 4u);
    if (cnt == 0u || LoadBe32(base, kLockVa + 8u) != tid) {
      ctx.r3.u64 = kLockVa;
      __imp__KeAcquireSpinLockAtRaisedIrql(ctx, base);
      StoreBe32(base, kLockVa + 8u, tid);
      base[kLockVa + 12u] = old_irql;
      rex::memory::MarkStoreCards(kLockVa + 8u, 5u);
      cnt = LoadBe32(base, kLockVa + 4u);
    }
    StoreBe32(base, kLockVa + 4u, cnt + 1u);
    rex::memory::MarkStoreCards(kLockVa + 4u, 4u);
  }
  ~XAudioSpinlockGuard() {
    const uint32_t cnt = LoadBe32(base, kLockVa + 4u);
    const uint32_t tid = ctx.r13.u32;
    if (cnt != 0u && LoadBe32(base, kLockVa + 8u) == tid) {
      const uint32_t next = cnt - 1u;
      StoreBe32(base, kLockVa + 4u, next);
      rex::memory::MarkStoreCards(kLockVa + 4u, 4u);
      if (next == 0u) {
        const uint8_t saved_irql = base[kLockVa + 12u];
        base[kLockVa + 12u] = 0u;
        StoreBe32(base, kLockVa + 8u, 0u);
        rex::memory::MarkStoreCards(kLockVa + 8u, 5u);
        ctx.r3.u64 = kLockVa;
        __imp__KeReleaseSpinLockFromRaisedIrql(ctx, base);
        ctx.r3.u64 = saved_irql;
        __imp__KfLowerIrql(ctx, base);
      }
    }
  }
};

}  // namespace

// ---- Core 0: VS & PS Float Constant Uploaders (compare-on-set) ----

REX_HOOK_RAW(sub_822D75F8) {
  if (NativesEnabled() && UploadShaderConstantsRaw(base, ctx.r3.u32, 0u)) [[likely]] {
    return;
  }
  __imp__sub_822D75F8(ctx, base);
}

REX_HOOK_RAW(sub_822D77F8) {
  if (NativesEnabled() && UploadShaderConstantsRaw(base, ctx.r3.u32, 1u)) [[likely]] {
    return;
  }
  __imp__sub_822D77F8(ctx, base);
}

// ---- Core 0: Render State Block, Shader Block, Texture Wrapper, Param Copy, Light Cache ----

REX_HOOK_RAW(sub_822D79F8) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32)) [[likely]] {
    ApplyRenderStatesRaw(ctx, base, ctx.r3.u32);
    return;
  }
  __imp__sub_822D79F8(ctx, base);
}

REX_HOOK_RAW(sub_822D8120) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32)) [[likely]] {
    ApplyShaderRaw(ctx, base, ctx.r3.u32);
    return;
  }
  __imp__sub_822D8120(ctx, base);
}

REX_HOOK_RAW(sub_822AAB90) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32)) [[likely]] {
    juiced2::BindTextureObjDirect(ctx, base, ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = 1u;
    return;
  }
  __imp__sub_822AAB90(ctx, base);
}

REX_HOOK_RAW(sub_823D08A0) {
  if (NativesEnabled() && LoadBe32(base, 0x8257803Cu) == LoadBe32(base, 0x82578038u) &&
      ctx.r4.u32 == LoadBe32(base, 0x824A96F0u)) [[likely]] {
    ctx.r3.u64 = 1u;
    return;
  }
  __imp__sub_823D08A0(ctx, base);
}

REX_HOOK_RAW(sub_823D0978) {
  if (NativesEnabled() && LoadBe32(base, 0x8257803Cu) == 0u &&
      LoadBe32(base, 0x824A96F0u) == 0xFFFFFFFFu) [[likely]] {
    return;
  }
  __imp__sub_823D0978(ctx, base);
}

REX_HOOK_RAW(sub_822D8DF8) {
  if (NativesEnabled()) [[likely]] {
    CopyParamDirtyRangeRaw(base, ctx.r3.u32, ctx.r4.u32);
    return;
  }
  __imp__sub_822D8DF8(ctx, base);
}

// ---- Core 3: XAudio NEON SRC + Channel Matrix Volume/Mix ----

REX_HOOK_RAW(sub_823C4390) {
  if (NativesEnabled()) [[likely]] {
    XAudioSrcPlan p;
    if (PrepareXAudioSrc(ctx, base, p)) [[likely]] {
#if !REX_PLATFORM_SWITCH
      if (NativesVerifyOn()) {
        const uint32_t out_len = p.groups * 32u;
        thread_local uint8_t* bufs = nullptr;
        thread_local uint32_t cap = 0;
        const uint32_t need = 2u * (out_len + 52u);
        if (cap < need) {
          delete[] bufs;
          bufs = new uint8_t[need];
          cap = need;
        }
        uint8_t* const before = bufs;
        uint8_t* const mine = bufs + out_len + 52u;
        std::memcpy(before, GuestHostPtr(base, p.dst), out_len);
        std::memcpy(before + out_len, GuestHostPtr(base, p.st), 52u);
        PPCContext nctx = ctx;
        const uint32_t saved_csr = ctx.fpscr.getcsr();
        ExecuteXAudioSrc(nctx, base, p);
        ctx.fpscr.setcsr(saved_csr);
        std::memcpy(mine, GuestHostPtr(base, p.dst), out_len);
        std::memcpy(mine + out_len, GuestHostPtr(base, p.st), 52u);
        std::memcpy(GuestHostPtr(base, p.dst), before, out_len);
        std::memcpy(GuestHostPtr(base, p.st), before + out_len, 52u);
        __imp__sub_823C4390(ctx, base);
        const bool ok = (std::memcmp(GuestHostPtr(base, p.dst), mine, out_len) == 0) &&
                        (std::memcmp(GuestHostPtr(base, p.st), mine + out_len, 52u) == 0) &&
                        (nctx.r3.u64 == ctx.r3.u64) && (nctx.f1.u64 == ctx.f1.u64);
        NoteVerify("sub_823C4390", ok, uint32_t(nctx.r3.u64), uint32_t(ctx.r3.u64));
        return;
      }
#endif
      ExecuteXAudioSrc(ctx, base, p);
      return;
    }
  }
  __imp__sub_823C4390(ctx, base);
}

REX_HOOK_RAW(sub_823A3D58) {
  if (NativesEnabled()) [[likely]] {
    const uint32_t dst_va = ctx.r3.u32 & ~0xFu;
    const uint32_t src_va = ctx.r4.u32 & ~0xFu;
    const uint32_t v0_va = ctx.r5.u32 & ~0xFu;
    const uint32_t dv4_va = ctx.r6.u32 & ~0xFu;
    if (RangeOk(dst_va, 1024u) && RangeOk(src_va, 1024u) && RangeOk(v0_va, 16u) && RangeOk(dv4_va, 16u)) {
      float v0[4], dv4[4];
      const uint8_t* const vp = GuestHostPtr(base, v0_va);
      const uint8_t* const dp = GuestHostPtr(base, dv4_va);
      for (int k = 0; k < 4; ++k) {
        v0[k] = LoadBeF32Ptr(vp + k * 4);
        dv4[k] = LoadBeF32Ptr(dp + k * 4);
      }
      ctx.fpscr.enableFlushMode();
      MixChannelAccum256(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), v0, dv4);
      rex::memory::MarkStoreCards(dst_va, 1024u);
      return;
    }
  }
  __imp__sub_823A3D58(ctx, base);
}

REX_HOOK_RAW(sub_823A3980) {
  const uint32_t eff_va = ctx.r3.u32;
  const uint32_t in_iface = ctx.r4.u32;
  const uint32_t out_iface = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(eff_va) || in_iface < 8u || out_iface < 8u) {
    __imp__sub_823A3980(ctx, base);
    return;
  }
  const uint32_t in_hdr = in_iface - 8u;
  const uint32_t out_hdr = out_iface - 8u;
  const uint32_t in_data = LoadBe32(base, in_hdr + 28u);
  const uint32_t out_data = LoadBe32(base, out_hdr + 28u);
  if ((in_data & 15u) != 0u || (out_data & 15u) != 0u || !in_data || !out_data) {
    __imp__sub_823A3980(ctx, base);
    return;
  }

  const uint8_t in_ch_count = base[in_hdr + 21u];
  const uint8_t mode = base[eff_va + 26u];
  uint8_t out_ch_count = base[out_hdr + 21u];

#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn() && mode != 1u && out_ch_count <= 8u) {
    std::lock_guard<std::mutex> vlk(g_verify_xaudio_mu);
    const uint32_t n_entries = base[eff_va + 16u];
    const uint32_t entries_va = LoadBe32(base, eff_va + 20u);
    if (n_entries <= 64u && RangeOk(out_data, uint64_t(out_ch_count) * 1024ull)) {
      uint8_t orig_out[8 * 1024], mine_out[8 * 1024];
      uint8_t orig_ent[64 * 12], mine_ent[64 * 12];
      const uint32_t out_bytes = uint32_t(out_ch_count) * 1024u;
      const uint32_t ent_bytes = n_entries * 12u;
      if (out_bytes) std::memcpy(orig_out, GuestHostPtr(base, out_data), out_bytes);
      if (ent_bytes) std::memcpy(orig_ent, GuestHostPtr(base, entries_va), ent_bytes);

      PPCContext ref_ctx = ctx;
      __imp__sub_823A3980(ref_ctx, base);
      if (out_bytes) std::memcpy(mine_out, GuestHostPtr(base, out_data), out_bytes);
      if (ent_bytes) std::memcpy(mine_ent, GuestHostPtr(base, entries_va), ent_bytes);
      if (out_bytes) std::memcpy(GuestHostPtr(base, out_data), orig_out, out_bytes);
      if (ent_bytes) std::memcpy(GuestHostPtr(base, entries_va), orig_ent, ent_bytes);

      // Run native path below, then compare against mine_out / mine_ent
      {
        XAudioSpinlockGuard lock(ctx, base);
        if (n_entries != 0u) {
          const float inv256 = LoadBeF32(base, 0x824B8B3Cu);
          for (uint32_t i = 0; i < n_entries; ++i) {
            const uint32_t e = entries_va + i * 12u;
            const uint8_t in_ch = base[e + 0u];
            const uint8_t out_ch = base[e + 1u];
            const float v1 = LoadBeF32(base, e + 8u);
            if (out_ch >= out_ch_count) continue;
            const uint32_t dst_va = out_data + (uint32_t(out_ch) << 10);
            if (in_ch >= in_ch_count) {
              if (mode != 0u) {
                std::memset(GuestHostPtr(base, dst_va), 0, 1024u);
                rex::memory::MarkStoreCards(dst_va, 1024u);
              }
              continue;
            }
            const uint32_t src_va = in_data + (uint32_t(in_ch) << 10);
            const float v0 = LoadBeF32(base, e + 4u);
            ctx.fpscr.disableFlushMode();
            const float dv = float(double(float(double(v1) - double(v0))) * double(inv256));
            const float dv4_s = float(double(dv) * 4.0);
            ctx.fpscr.enableFlushModeUnconditional();
            const float vol0[4] = {v0 + 0.0f * dv, v0 + 1.0f * dv, v0 + 2.0f * dv, v0 + 3.0f * dv};
            const float dv4[4] = {dv4_s, dv4_s, dv4_s, dv4_s};
            if (mode == 0u) {
              MixChannelAccum256(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), vol0, dv4);
            } else {
              MixChannelOverwrite256(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), vol0, dv4);
            }
            rex::memory::MarkStoreCards(dst_va, 1024u);
            StoreBeF32(base, e + 4u, v1);
            rex::memory::MarkStoreCards(e + 4u, 4u);
          }
        } else if (in_iface != out_iface && out_ch_count != 0u) {
          const float one4[4] = {1.0f, 1.0f, 1.0f, 1.0f};
          const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
          for (uint32_t ch = 0; ch < out_ch_count; ++ch) {
            const uint32_t dst_va = out_data + (ch << 10);
            const uint32_t src_va = in_data + (ch << 10);
            if (ch < in_ch_count) {
              if (mode == 0u) {
                ctx.fpscr.enableFlushMode();
                MixChannelAccum256(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), one4, zero4);
              } else {
                std::memcpy(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), 1024u);
              }
              rex::memory::MarkStoreCards(dst_va, 1024u);
            } else if (mode != 0u) {
              std::memset(GuestHostPtr(base, dst_va), 0, 1024u);
              rex::memory::MarkStoreCards(dst_va, 1024u);
            }
          }
        }
      }
      ctx.r3.u64 = 0u;
      bool ok = (ent_bytes == 0u || std::memcmp(GuestHostPtr(base, entries_va), mine_ent, ent_bytes) == 0);
      uint32_t ga = 0, rb = 0;
      if (ok && out_bytes) {
        const uint8_t* const got_p = GuestHostPtr(base, out_data);
        for (uint32_t off = 0; off < out_bytes; off += 4u) {
          const uint32_t g = LoadBe32Ptr(got_p + off);
          const uint32_t r = LoadBe32Ptr(mine_out + off);
          if (g != r) {
            const float gf = std::bit_cast<float>(g);
            const float rf = std::bit_cast<float>(r);
            if (!(std::fabs(gf - rf) <= 1e-5f)) {
              ok = false;
              ga = g;
              rb = r;
              break;
            }
          }
        }
      }
      NoteVerify("sub_823A3980", ok, ga, rb);
      return;
    }
  }
#endif

  if (mode == 1u) {
    out_ch_count = base[eff_va + 25u];
    GuestStackFrameGuard frame(ctx, 128u);
    const uint32_t tmp_va = frame.sp() + 96u;
    std::memcpy(base + tmp_va, base + out_hdr + 20u, 8u);
    StoreBe32(base, tmp_va + 8u, out_data);
    base[tmp_va + 1u] = out_ch_count;
    ctx.r3.u64 = out_hdr;
    ctx.r4.u64 = tmp_va;
    ctx.r5.u64 = 1u;
    sub_823A2920(ctx, base);
    if (ctx.r3.s32 < 0) return;
  }

  {
    XAudioSpinlockGuard lock(ctx, base);
    const uint32_t n_entries = base[eff_va + 16u];
    if (n_entries != 0u) {
      const uint32_t entries_va = LoadBe32(base, eff_va + 20u);
      const float inv256 = LoadBeF32(base, 0x824B8B3Cu);
      for (uint32_t i = 0; i < n_entries; ++i) {
        const uint32_t e = entries_va + i * 12u;
        const uint8_t in_ch = base[e + 0u];
        const uint8_t out_ch = base[e + 1u];
        const float v1 = LoadBeF32(base, e + 8u);
        if (out_ch >= out_ch_count) continue;
        const uint32_t dst_va = out_data + (uint32_t(out_ch) << 10);
        if (in_ch >= in_ch_count) {
          if (mode != 0u) {
            std::memset(GuestHostPtr(base, dst_va), 0, 1024u);
            rex::memory::MarkStoreCards(dst_va, 1024u);
          }
          continue;
        }
        const uint32_t src_va = in_data + (uint32_t(in_ch) << 10);
        const float v0 = LoadBeF32(base, e + 4u);
        ctx.fpscr.disableFlushMode();
        const float dv = float(double(float(double(v1) - double(v0))) * double(inv256));
        const float dv4_s = float(double(dv) * 4.0);
        ctx.fpscr.enableFlushModeUnconditional();
        const float vol0[4] = {v0 + 0.0f * dv, v0 + 1.0f * dv, v0 + 2.0f * dv, v0 + 3.0f * dv};
        const float dv4[4] = {dv4_s, dv4_s, dv4_s, dv4_s};
        if (mode == 0u) {
          MixChannelAccum256(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), vol0, dv4);
        } else {
          MixChannelOverwrite256(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), vol0, dv4);
        }
        rex::memory::MarkStoreCards(dst_va, 1024u);
        StoreBeF32(base, e + 4u, v1);
        rex::memory::MarkStoreCards(e + 4u, 4u);
      }
    } else if (in_iface != out_iface && out_ch_count != 0u) {
      const float one4[4] = {1.0f, 1.0f, 1.0f, 1.0f};
      const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      for (uint32_t ch = 0; ch < out_ch_count; ++ch) {
        const uint32_t dst_va = out_data + (ch << 10);
        const uint32_t src_va = in_data + (ch << 10);
        if (ch < in_ch_count) {
          if (mode == 0u) {
            ctx.fpscr.enableFlushMode();
            MixChannelAccum256(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), one4, zero4);
          } else {
            std::memcpy(GuestHostPtr(base, dst_va), GuestHostPtr(base, src_va), 1024u);
          }
          rex::memory::MarkStoreCards(dst_va, 1024u);
        } else if (mode != 0u) {
          std::memset(GuestHostPtr(base, dst_va), 0, 1024u);
          rex::memory::MarkStoreCards(dst_va, 1024u);
        }
      }
    }
  }
  ctx.r3.u64 = 0u;
}

// ---- Core 2: Scene Graph Walk, Anim Time, RenderItem Matrix/Init, Frustum Cull ----

REX_HOOK_RAW(sub_822F0B88) {
  const uint32_t node_va = ctx.r3.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(node_va)) {
    __imp__sub_822F0B88(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn() && LoadBe32(base, node_va + 96u) == 0u &&
      LoadBe32(base, node_va + 276u) == LoadBe32(base, node_va + 280u)) {
    uint8_t saved[104], got[104];
    std::memcpy(saved, base + node_va + 112u, 104u);
    UpdateSceneGraphRec(ctx, base, node_va, false, 0u, nullptr);
    std::memcpy(got, base + node_va + 112u, 104u);
    std::memcpy(base + node_va + 112u, saved, 104u);
    PPCContext ref_ctx = ctx;
    __imp__sub_822F0B88(ref_ctx, base);
    bool ok = (std::memcmp(got + 96, base + node_va + 208u, 8u) == 0);
    uint32_t ga = 0, rb = 0;
    if (ok) {
      for (uint32_t off = 0; off < 96u; off += 4u) {
        const uint32_t g = LoadBe32Ptr(got + off);
        const uint32_t r = LoadBe32(base, node_va + 112u + off);
        if (g != r) {
          const float gf = std::bit_cast<float>(g), rf = std::bit_cast<float>(r);
          if (!(std::fabs(gf - rf) <= 1e-4f * std::max(1.0f, std::fabs(rf)))) {
            ok = false;
            ga = g;
            rb = r;
            break;
          }
        }
      }
    }
    NoteVerify("sub_822F0B88", ok, ga, rb);
    return;
  }
#endif
#if defined(__aarch64__)
  const float32x4_t zero = vdupq_n_f32(0.0f);
  UpdateSceneGraphRec(ctx, base, node_va, false, 0u, zero, zero, zero);
#else
  UpdateSceneGraphRec(ctx, base, node_va, false, 0u, nullptr);
#endif
}

REX_HOOK_RAW(sub_822448F0) {
  const uint32_t ctrl_va = ctx.r3.u32;
  if (NativesEnabled() && IsValidGuestPtr(ctrl_va)) [[likely]] {
    double t = 0.0;
    if (juiced2::EvalAnimTimeFast(base, ctrl_va, t)) [[likely]] {
#if !REX_PLATFORM_SWITCH
      if (NativesVerifyOn()) {
        PPCContext ref_ctx = ctx;
        __imp__sub_822448F0(ref_ctx, base);
        const float nf = float(t), rf = float(ref_ctx.f1.f64);
        const bool ok = (std::fabs(nf - rf) <= 1e-5f);
        NoteVerify("sub_822448F0", ok, std::bit_cast<uint32_t>(nf), std::bit_cast<uint32_t>(rf));
        ctx.f1.f64 = ref_ctx.f1.f64;
        return;
      }
#endif
      ctx.f1.f64 = t;
      return;
    }
  }
  __imp__sub_822448F0(ctx, base);
}

REX_HOOK_RAW(sub_822949B8) {
  const uint32_t dst_va = ctx.r3.u32 & ~0xFu;
  const uint32_t a_va = ctx.r4.u32 & ~0xFu;
  const uint32_t b_va = ctx.r5.u32 & ~0xFu;
  if (!NativesEnabled() || !IsValidGuestPtr(dst_va) || !IsValidGuestPtr(a_va) || !IsValidGuestPtr(b_va)) {
    __imp__sub_822949B8(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    uint8_t got[64];
    Mat4x4Mul3x4Be(got, base + a_va, base + b_va);
    __imp__sub_822949B8(ctx, base);
    bool ok = true;
    uint32_t ga = 0, rb = 0;
    for (int i = 0; i < 16; ++i) {
      const float gf = LoadBeF32Ptr(got + i * 4);
      const float rf = LoadBeF32(base, dst_va + i * 4u);
      if (std::fabs(gf - rf) > 1e-4f && !(std::isnan(gf) && std::isnan(rf))) {
        ok = false;
        ga = std::bit_cast<uint32_t>(gf);
        rb = std::bit_cast<uint32_t>(rf);
        break;
      }
    }
    NoteVerify("sub_822949B8", ok, ga, rb);
    return;
  }
#endif
  Mat4x4Mul3x4Be(base + dst_va, base + a_va, base + b_va);
  rex::memory::MarkStoreCards(dst_va, 64u);
}

REX_HOOK_RAW(sub_820916A8) {
  const uint32_t mat_va = ctx.r3.u32;
  const uint32_t sc_va = ctx.r4.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(mat_va) || !IsValidGuestPtr(sc_va)) {
    __imp__sub_820916A8(ctx, base);
    return;
  }
  NormalizeMat3x4Cols(base + mat_va, base + sc_va);
  rex::memory::MarkStoreCards(mat_va, 48u);
  rex::memory::MarkStoreCards(sc_va, 12u);
}

REX_HOOK_RAW(sub_822CFF68) {
  const uint32_t out_va = ctx.r3.u32;
  const uint32_t vp_va = ctx.r4.u32;
  const uint32_t w_va = ctx.r5.u32;
  const uint32_t nrm_va = ctx.r6.u32;
  const uint32_t sc_va = ctx.r7.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(out_va) || !IsValidGuestPtr(vp_va) || !IsValidGuestPtr(w_va) ||
      ((out_va + 96u) & 0xFu) != 0u) {
    __imp__sub_822CFF68(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  uint8_t got[176];
  const bool do_verify = NativesVerifyOn();
#endif
  uint8_t* const out_p = base + out_va;
  StoreBeF32Ptr(out_p + 160, 1.0f);
  StoreBeF32Ptr(out_p + 164, 1.0f);
  StoreBeF32Ptr(out_p + 168, 1.0f);
  StoreBeF32Ptr(out_p + 172, 1.0f);
  CopyFixed48(out_p + 0, base + w_va);
  if (nrm_va != 0u) {
    CopyFixed48(out_p + 48, base + nrm_va);
    CopyFixed16(out_p + 160, base + sc_va);
  } else {
    CopyFixed48(out_p + 48, base + w_va);
    NormalizeMat3x4Cols(out_p + 48, out_p + 160);
  }
  Mat4x4Mul3x4Be(out_p + 96, base + ((vp_va + 112u) & ~0xFu), base + (w_va & ~0xFu));
  rex::memory::MarkStoreCards(out_va, 176u);

#if !REX_PLATFORM_SWITCH
  if (do_verify) {
    std::memcpy(got, out_p, 176u);
    PPCContext ref_ctx = ctx;
    __imp__sub_822CFF68(ref_ctx, base);
    bool ok = (ref_ctx.r3.u32 == out_va);
    uint32_t ga = 0, rb = 0;
    if (ok) {
      for (uint32_t off = 0; off < 176u; off += 4u) {
        const float gf = LoadBeF32Ptr(got + off);
        const float rf = LoadBeF32Ptr(out_p + off);
        if (std::fabs(gf - rf) > 1e-4f && !(std::isnan(gf) && std::isnan(rf))) {
          ok = false;
          ga = std::bit_cast<uint32_t>(gf);
          rb = std::bit_cast<uint32_t>(rf);
          break;
        }
      }
    }
    NoteVerify("sub_822CFF68", ok, ga, rb);
  }
#endif
  ctx.r3.u64 = out_va;
}

REX_HOOK_RAW(sub_822CFD48) {
  const uint32_t item_va = ctx.r3.u32;
  const uint32_t mesh_inst = ctx.r4.u32;
  const uint32_t submesh_idx = ctx.r5.u32;
  const uint32_t mat_pack = ctx.r6.u32;
  const uint32_t p7 = ctx.r7.u32;
  const uint32_t p8 = ctx.r8.u32;
  const uint32_t view_ctx = ctx.r10.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(item_va) || !IsValidGuestPtr(mesh_inst) || !IsValidGuestPtr(mat_pack) ||
      !IsValidGuestPtr(view_ctx)) {
    __imp__sub_822CFD48(ctx, base);
    return;
  }
  const uint32_t mesh = LoadBe32(base, mesh_inst + 4u);
  if (!IsValidGuestPtr(mesh)) {
    __imp__sub_822CFD48(ctx, base);
    return;
  }
  const uint32_t vt = LoadBe32(base, mesh);
  if (LoadBe32(base, vt + 28u) != 0x8231A628u || LoadBe32(base, vt + 20u) != 0x8231A560u ||
      LoadBe32(base, vt + 24u) != 0x8231A578u) [[unlikely]] {
    __imp__sub_822CFD48(ctx, base);
    return;
  }

  const uint32_t caller_sp = ctx.r1.u32;
  const uint32_t cam_ptr_va = LoadBe32(base, caller_sp + 84u);
  const uint32_t arg_208 = LoadBe32(base, caller_sp + 92u);
  const uint32_t arg_212 = LoadBe32(base, caller_sp + 100u);
  const uint32_t submeshes = LoadBe32(base, mesh + 96u);
  const uint32_t cam_holder = LoadBe32(base, cam_ptr_va);
  if (!IsValidGuestPtr(submeshes) || !IsValidGuestPtr(cam_holder)) {
    __imp__sub_822CFD48(ctx, base);
    return;
  }

#if !REX_PLATFORM_SWITCH
  uint8_t saved_before[240];
  const bool do_verify = NativesVerifyOn();
  if (do_verify) std::memcpy(saved_before, base + item_va, 240u);
#endif

  // Inline sub_822CFAE0
  StoreBe32(base, item_va + 0u, mesh_inst);
  StoreBe32(base, item_va + 4u, submesh_idx);
  CopyFixed176(base + item_va + 16u, base + mat_pack);
  StoreBe32(base, item_va + 192u, p7);
  StoreBe32(base, item_va + 196u, p8);
  const uint32_t view_m4 = LoadBe32(base, view_ctx + 4u);
  StoreBe32(base, item_va + 204u, view_m4);
  StoreBe32(base, item_va + 208u, arg_208);
  StoreBe32(base, item_va + 212u, arg_212);

  // Inline sub_8231A628, sub_820B7EC8, sub_8231A560, sub_8231A578
  const uint32_t sm_va = submeshes + submesh_idx * 92u;
  const uint32_t mat_ptr = LoadBe32(base, sm_va + 0u);
  const uint32_t cam_mat = SelectPrevFrameMat(base, cam_holder + 112u);

  const uint8_t* const mp = base + mat_pack;
  const float cx = LoadBeF32(base, sm_va + 16u);
  const float cy = LoadBeF32(base, sm_va + 20u);
  const float cz = LoadBeF32(base, sm_va + 24u);

  const float m00 = LoadBeF32Ptr(mp + 0), m01 = LoadBeF32Ptr(mp + 4), m02 = LoadBeF32Ptr(mp + 8), m03 = LoadBeF32Ptr(mp + 12);
  const float m10 = LoadBeF32Ptr(mp + 16), m11 = LoadBeF32Ptr(mp + 20), m12 = LoadBeF32Ptr(mp + 24), m13 = LoadBeF32Ptr(mp + 28);
  const float m20 = LoadBeF32Ptr(mp + 32), m21 = LoadBeF32Ptr(mp + 36), m22 = LoadBeF32Ptr(mp + 40), m23 = LoadBeF32Ptr(mp + 44);

  const float wx = std::fmaf(m00, cx, std::fmaf(m01, cy, m02 * cz)) + m03;
  const float wy = std::fmaf(m12, cz, std::fmaf(m10, cx, m11 * cy)) + m13;
  const float wz = std::fmaf(m22, cz, std::fmaf(m20, cx, m21 * cy)) + m23;

  const float cam_x = LoadBeF32(base, cam_mat + 12u);
  const float cam_y = LoadBeF32(base, cam_mat + 28u);
  const float cam_z = LoadBeF32(base, cam_mat + 44u);

  const float min_y = LoadBeF32(base, sm_va + 40u);
  const float max_y = LoadBeF32(base, sm_va + 52u);
  const float d0 = (m13 + min_y) - cam_y;
  const float d1 = (m13 + max_y) - cam_y;
  float y_dist = 0.0f;
  if (d0 * d1 > 0.0f) {
    const float ad0 = std::fabs(d0);
    const float ad1 = std::fabs(d1);
    y_dist = (ad0 < ad1) ? ad0 : ad1;
  }
  const float bias = std::min(y_dist * std::bit_cast<float>(0x3A83126Fu), std::bit_cast<float>(0x3ECCCCCDu));

  const float dx = wx - cam_x;
  const float dy = wy - cam_y;
  const float dz = wz - cam_z;
  const float dist2 = std::fmaf(dx, dx, std::fmaf(dz, dz, dy * dy));
  StoreBeF32(base, item_va + 224u, dist2);

  const float prio = view_m4 ? LoadBeF32(base, view_m4 + 380u) : LoadBeF32(base, mat_ptr + 12u);
  StoreBeF32(base, item_va + 228u, prio + bias);
  rex::memory::MarkStoreCards(item_va, 232u);

#if !REX_PLATFORM_SWITCH
  if (do_verify) {
    uint8_t got[240];
    std::memcpy(got, base + item_va, 240u);
    std::memcpy(base + item_va, saved_before, 240u);
    PPCContext ref_ctx = ctx;
    __imp__sub_822CFD48(ref_ctx, base);
    bool ok = (ref_ctx.r3.u32 == item_va) && (std::memcmp(got, base + item_va, 224u) == 0);
    uint32_t ga = 0, rb = 0;
    if (ok) {
      for (uint32_t off : {224u, 228u}) {
        const float gf = LoadBeF32Ptr(got + off);
        const float rf = LoadBeF32(base, item_va + off);
        if (std::fabs(gf - rf) > 1e-3f && !(std::isnan(gf) && std::isnan(rf))) {
          ok = false;
          ga = std::bit_cast<uint32_t>(gf);
          rb = std::bit_cast<uint32_t>(rf);
          break;
        }
      }
    }
    NoteVerify("sub_822CFD48", ok, ga, rb);
    std::memcpy(base + item_va, got, 240u);
  }
#endif
  ctx.r3.u64 = item_va;
}

REX_HOOK_RAW(sub_822EC838) {
  const uint32_t frustum_va = ctx.r3.u32;
  const uint32_t sphere_va = ctx.r4.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(frustum_va) || !IsValidGuestPtr(sphere_va)) {
    __imp__sub_822EC838(ctx, base);
    return;
  }
  const uint8_t* const s = base + sphere_va;
  const uint32_t res = FrustumCullSphereRaw(base, frustum_va, LoadBeF32Ptr(s + 0), LoadBeF32Ptr(s + 4),
                                            LoadBeF32Ptr(s + 8), LoadBeF32Ptr(s + 16));
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_822EC838(ref_ctx, base);
    NoteVerify("sub_822EC838", res == ref_ctx.r3.u32, res, ref_ctx.r3.u32);
  }
#endif
  ctx.r3.u64 = res;
}

REX_HOOK_RAW(sub_822EC780) {
  const uint32_t frustum_va = ctx.r3.u32;
  const uint32_t sphere_va = ctx.r4.u32;
  const uint32_t mat_va = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(frustum_va) || !IsValidGuestPtr(sphere_va) || !IsValidGuestPtr(mat_va)) {
    __imp__sub_822EC780(ctx, base);
    return;
  }
  const uint8_t* const s = base + sphere_va;
  const uint8_t* const m = base + mat_va;
  const float sx = LoadBeF32Ptr(s + 0), sy = LoadBeF32Ptr(s + 4), sz = LoadBeF32Ptr(s + 8), sr = LoadBeF32Ptr(s + 16);
  const float wx = std::fmaf(LoadBeF32Ptr(m + 0), sx, std::fmaf(LoadBeF32Ptr(m + 4), sy, LoadBeF32Ptr(m + 8) * sz)) + LoadBeF32Ptr(m + 12);
  const float wy = std::fmaf(LoadBeF32Ptr(m + 24), sz, std::fmaf(LoadBeF32Ptr(m + 16), sx, LoadBeF32Ptr(m + 20) * sy)) + LoadBeF32Ptr(m + 28);
  const float wz = std::fmaf(LoadBeF32Ptr(m + 40), sz, std::fmaf(LoadBeF32Ptr(m + 32), sx, LoadBeF32Ptr(m + 36) * sy)) + LoadBeF32Ptr(m + 44);
  const uint32_t res = FrustumCullSphereRaw(base, frustum_va, wx, wy, wz, sr);
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_822EC780(ref_ctx, base);
    NoteVerify("sub_822EC780", res == ref_ctx.r3.u32, res, ref_ctx.r3.u32);
  }
#endif
  ctx.r3.u64 = res;
}

// ============================================================================
// 0.10.0 Core 0 & Core 2 Handwritten Natives (Direct REX_HOOK_RAW — zero bypasses)
// ============================================================================

namespace {

[[gnu::always_inline]] inline uint32_t SelectPrevFrameU32(const uint8_t* base, uint32_t obj_va) noexcept {
  const uint32_t buf = obj_va + 8u;
  const uint32_t cur = LoadBe32(base, 0x824AE7D0u);
  const uint32_t t0 = LoadBe32(base, buf + 8u);
  const uint32_t t1 = LoadBe32(base, buf + 12u);
  if (t0 >= cur) return LoadBe32(base, buf + 4u);
  if (t1 >= cur) return LoadBe32(base, buf + 0u);
  return LoadBe32(base, buf + ((t0 < t1) ? 4u : 0u));
}

[[gnu::always_inline]] inline uint32_t FrustumCullSphereMatRaw(const uint8_t* base, uint32_t frustum_va,
                                                               uint32_t sphere_va, uint32_t mat_va) noexcept {
  const uint8_t* const s = base + sphere_va;
  const uint8_t* const m = base + mat_va;
  const float sx = LoadBeF32Ptr(s + 0), sy = LoadBeF32Ptr(s + 4), sz = LoadBeF32Ptr(s + 8), sr = LoadBeF32Ptr(s + 16);
  const float wx = std::fmaf(LoadBeF32Ptr(m + 0), sx, std::fmaf(LoadBeF32Ptr(m + 4), sy, LoadBeF32Ptr(m + 8) * sz)) + LoadBeF32Ptr(m + 12);
  const float wy = std::fmaf(LoadBeF32Ptr(m + 24), sz, std::fmaf(LoadBeF32Ptr(m + 16), sx, LoadBeF32Ptr(m + 20) * sy)) + LoadBeF32Ptr(m + 28);
  const float wz = std::fmaf(LoadBeF32Ptr(m + 40), sz, std::fmaf(LoadBeF32Ptr(m + 32), sx, LoadBeF32Ptr(m + 36) * sy)) + LoadBeF32Ptr(m + 44);
  return FrustumCullSphereRaw(base, frustum_va, wx, wy, wz, sr);
}

[[gnu::hot]] inline uint32_t FrustumCullAabbRaw(const uint8_t* base, uint32_t frustum_va,
                                                uint32_t min_va, uint32_t max_va, uint32_t mat_va) noexcept {
  const uint8_t* const mn = base + min_va;
  const uint8_t* const mx = base + max_va;
  const uint8_t* const m = base + mat_va;
  const float minx = LoadBeF32Ptr(mn + 0), miny = LoadBeF32Ptr(mn + 4), minz = LoadBeF32Ptr(mn + 8);
  const float dx = LoadBeF32Ptr(mx + 0) - minx;
  const float dy = LoadBeF32Ptr(mx + 4) - miny;
  const float dz = LoadBeF32Ptr(mx + 8) - minz;

  const float m00 = LoadBeF32Ptr(m + 0), m01 = LoadBeF32Ptr(m + 4), m02 = LoadBeF32Ptr(m + 8), m03 = LoadBeF32Ptr(m + 12);
  const float m10 = LoadBeF32Ptr(m + 16), m11 = LoadBeF32Ptr(m + 20), m12 = LoadBeF32Ptr(m + 24), m13 = LoadBeF32Ptr(m + 28);
  const float m20 = LoadBeF32Ptr(m + 32), m21 = LoadBeF32Ptr(m + 36), m22 = LoadBeF32Ptr(m + 40), m23 = LoadBeF32Ptr(m + 44);

  const float ox = std::fmaf(m02, minz, std::fmaf(m00, minx, m01 * miny)) + m03;
  const float oy = std::fmaf(m12, minz, std::fmaf(m10, minx, m11 * miny)) + m13;
  const float oz = std::fmaf(m22, minz, std::fmaf(m20, minx, m21 * miny)) + m23;

  const float ex_x = m00 * dx, ex_y = m10 * dx, ex_z = m20 * dx;
  const float ey_x = m01 * dy, ey_y = m11 * dy, ey_z = m21 * dy;
  const float ez_x = m02 * dz, ez_y = m12 * dz, ez_z = m22 * dz;

  const uint8_t* const f = base + frustum_va;
  uint32_t inside = 0u;
  for (uint32_t i = 0u; i < 4u; ++i) {
    const uint8_t* const pl = f + 188u + i * 16u;
    const float nx = LoadBeF32Ptr(pl + 0), ny = LoadBeF32Ptr(pl + 4), nz = LoadBeF32Ptr(pl + 8);
    const float d = LoadBeF32Ptr(f + 252u + i * 4u);
    float hi = std::fmaf(nx, ox, std::fmaf(nz, oz, ny * oy));
    float lo = hi;
    const float vx = std::fmaf(nx, ex_x, std::fmaf(nz, ex_z, ny * ex_y));
    if (vx > 0.0f) hi += vx; else lo += vx;
    const float vy = std::fmaf(nx, ey_x, std::fmaf(nz, ey_z, ny * ey_y));
    if (vy > 0.0f) hi += vy; else lo += vy;
    const float vz = std::fmaf(nx, ez_x, std::fmaf(nz, ez_z, ny * ez_y));
    if (vz > 0.0f) hi += vz; else lo += vz;
    if (lo > d) return 0u;
    if (hi < d) ++inside;
  }

  const float nx = LoadBeF32Ptr(f + 316u), ny = LoadBeF32Ptr(f + 320u), nz = LoadBeF32Ptr(f + 324u);
  float hi = std::fmaf(nx, ox, std::fmaf(nz, oz, ny * oy));
  float lo = hi;
  const float vx = std::fmaf(nx, ex_x, std::fmaf(nz, ex_z, ny * ex_y));
  if (vx > 0.0f) hi += vx; else lo += vx;
  const float vy = std::fmaf(nx, ey_x, std::fmaf(nz, ey_z, ny * ey_y));
  if (vy > 0.0f) hi += vy; else lo += vy;
  const float vz = std::fmaf(nx, ez_x, std::fmaf(nz, ez_z, ny * ez_y));
  if (vz > 0.0f) hi += vz; else lo += vz;

  const float z_off = LoadBeF32Ptr(f + 348u);
  const float far_d = LoadBeF32Ptr(f + 184u) + z_off;
  if (lo > far_d) return 0u;
  const float near_d = LoadBeF32Ptr(f + 180u) + z_off;
  if (hi < near_d) return 0u;
  if (hi < far_d) ++inside;
  if (lo > near_d) ++inside;
  return (inside == 6u) ? 1u : 2u;
}

inline void BuildRenderItemMatrixHost(uint8_t* dst, const uint8_t* base, uint32_t vp_va, uint32_t w_va,
                                      uint32_t nrm_va, uint32_t sc_va) noexcept {
  StoreBeF32Ptr(dst + 160, 1.0f);
  StoreBeF32Ptr(dst + 164, 1.0f);
  StoreBeF32Ptr(dst + 168, 1.0f);
  StoreBeF32Ptr(dst + 172, 1.0f);
  CopyFixed48(dst + 0, base + w_va);
  if (nrm_va != 0u) {
    CopyFixed48(dst + 48, base + nrm_va);
    CopyFixed16(dst + 160, base + sc_va);
  } else {
    CopyFixed48(dst + 48, base + w_va);
    NormalizeMat3x4Cols(dst + 48, dst + 160);
  }
  Mat4x4Mul3x4Be(dst + 96, base + ((vp_va + 112u) & ~0xFu), base + (w_va & ~0xFu));
}

inline bool InitOpaqueRenderItemDirect(uint8_t* base, uint32_t item_va, uint32_t mesh_inst, uint32_t submesh_idx,
                                       const uint8_t* mp, uint32_t p7, uint32_t p8, uint32_t view_ctx,
                                       uint32_t cam_ptr_va, uint32_t arg_208, uint32_t arg_212) noexcept {
  const uint32_t mesh = LoadBe32(base, mesh_inst + 4u);
  if (!IsValidGuestPtr(mesh)) return false;
  const uint32_t vt = LoadBe32(base, mesh);
  if (LoadBe32(base, vt + 28u) != 0x8231A628u || LoadBe32(base, vt + 20u) != 0x8231A560u ||
      LoadBe32(base, vt + 24u) != 0x8231A578u) [[unlikely]] {
    return false;
  }
  const uint32_t submeshes = LoadBe32(base, mesh + 96u);
  const uint32_t cam_holder = LoadBe32(base, cam_ptr_va);
  if (!IsValidGuestPtr(submeshes) || !IsValidGuestPtr(cam_holder)) return false;

  StoreBe32(base, item_va + 0u, mesh_inst);
  StoreBe32(base, item_va + 4u, submesh_idx);
  CopyFixed176(base + item_va + 16u, mp);
  StoreBe32(base, item_va + 192u, p7);
  StoreBe32(base, item_va + 196u, p8);
  const uint32_t view_m4 = LoadBe32(base, view_ctx + 4u);
  StoreBe32(base, item_va + 204u, view_m4);
  StoreBe32(base, item_va + 208u, arg_208);
  StoreBe32(base, item_va + 212u, arg_212);

  const uint32_t sm_va = submeshes + submesh_idx * 92u;
  const uint32_t mat_ptr = LoadBe32(base, sm_va + 0u);
  const uint32_t cam_mat = SelectPrevFrameMat(base, cam_holder + 112u);

  const float cx = LoadBeF32(base, sm_va + 16u);
  const float cy = LoadBeF32(base, sm_va + 20u);
  const float cz = LoadBeF32(base, sm_va + 24u);

  const float m00 = LoadBeF32Ptr(mp + 0), m01 = LoadBeF32Ptr(mp + 4), m02 = LoadBeF32Ptr(mp + 8), m03 = LoadBeF32Ptr(mp + 12);
  const float m10 = LoadBeF32Ptr(mp + 16), m11 = LoadBeF32Ptr(mp + 20), m12 = LoadBeF32Ptr(mp + 24), m13 = LoadBeF32Ptr(mp + 28);
  const float m20 = LoadBeF32Ptr(mp + 32), m21 = LoadBeF32Ptr(mp + 36), m22 = LoadBeF32Ptr(mp + 40), m23 = LoadBeF32Ptr(mp + 44);

  const float wx = std::fmaf(m00, cx, std::fmaf(m01, cy, m02 * cz)) + m03;
  const float wy = std::fmaf(m12, cz, std::fmaf(m10, cx, m11 * cy)) + m13;
  const float wz = std::fmaf(m22, cz, std::fmaf(m20, cx, m21 * cy)) + m23;

  const float cam_x = LoadBeF32(base, cam_mat + 12u);
  const float cam_y = LoadBeF32(base, cam_mat + 28u);
  const float cam_z = LoadBeF32(base, cam_mat + 44u);

  const float min_y = LoadBeF32(base, sm_va + 40u);
  const float max_y = LoadBeF32(base, sm_va + 52u);
  const float d0 = (m13 + min_y) - cam_y;
  const float d1 = (m13 + max_y) - cam_y;
  float y_dist = 0.0f;
  if (d0 * d1 > 0.0f) {
    const float ad0 = std::fabs(d0);
    const float ad1 = std::fabs(d1);
    y_dist = (ad0 < ad1) ? ad0 : ad1;
  }
  const float bias = std::min(y_dist * std::bit_cast<float>(0x3A83126Fu), std::bit_cast<float>(0x3ECCCCCDu));

  const float dx = wx - cam_x;
  const float dy = wy - cam_y;
  const float dz = wz - cam_z;
  const float dist2 = std::fmaf(dx, dx, std::fmaf(dz, dz, dy * dy));
  StoreBeF32(base, item_va + 224u, dist2);

  const float prio = view_m4 ? LoadBeF32(base, view_m4 + 380u) : LoadBeF32(base, mat_ptr + 12u);
  StoreBeF32(base, item_va + 228u, prio + bias);
  rex::memory::MarkStoreCards(item_va, 232u);
  return true;
}

inline bool InitTransRenderItemDirect(uint8_t* base, uint32_t item_va, uint32_t mesh_inst, uint32_t submesh_idx,
                                      const uint8_t* mp, uint32_t p7, uint32_t p8, uint32_t view_ctx,
                                      uint32_t cam_ptr_va, uint32_t arg_208, uint32_t arg_212) noexcept {
  const uint32_t mesh = LoadBe32(base, mesh_inst + 4u);
  if (!IsValidGuestPtr(mesh)) return false;
  const uint32_t vt = LoadBe32(base, mesh);
  if (LoadBe32(base, vt + 20u) != 0x8231A560u) [[unlikely]] {
    return false;
  }
  const uint32_t submeshes = LoadBe32(base, mesh + 96u);
  const uint32_t cam_holder = LoadBe32(base, cam_ptr_va);
  if (!IsValidGuestPtr(submeshes) || !IsValidGuestPtr(cam_holder)) return false;

  StoreBe32(base, item_va + 0u, mesh_inst);
  StoreBe32(base, item_va + 4u, submesh_idx);
  CopyFixed176(base + item_va + 16u, mp);
  StoreBe32(base, item_va + 192u, p7);
  StoreBe32(base, item_va + 196u, p8);
  const uint32_t view_m4 = LoadBe32(base, view_ctx + 4u);
  StoreBe32(base, item_va + 204u, view_m4);
  StoreBe32(base, item_va + 208u, arg_208);
  StoreBe32(base, item_va + 212u, arg_212);

  const uint32_t sm_va = submeshes + submesh_idx * 92u;
  const uint32_t cam_mat = SelectPrevFrameMat(base, cam_holder + 112u);

  const float cx = LoadBeF32(base, sm_va + 16u);
  const float cy = LoadBeF32(base, sm_va + 20u);
  const float cz = LoadBeF32(base, sm_va + 24u);

  const float m00 = LoadBeF32Ptr(mp + 0), m01 = LoadBeF32Ptr(mp + 4), m02 = LoadBeF32Ptr(mp + 8), m03 = LoadBeF32Ptr(mp + 12);
  const float m10 = LoadBeF32Ptr(mp + 16), m11 = LoadBeF32Ptr(mp + 20), m12 = LoadBeF32Ptr(mp + 24), m13 = LoadBeF32Ptr(mp + 28);
  const float m20 = LoadBeF32Ptr(mp + 32), m21 = LoadBeF32Ptr(mp + 36), m22 = LoadBeF32Ptr(mp + 40), m23 = LoadBeF32Ptr(mp + 44);

  const float wx = std::fmaf(m00, cx, std::fmaf(m01, cy, m02 * cz)) + m03;
  const float wy = std::fmaf(m12, cz, std::fmaf(m10, cx, m11 * cy)) + m13;
  const float wz = std::fmaf(m22, cz, std::fmaf(m20, cx, m21 * cy)) + m23;

  const float fwd_x = LoadBeF32(base, cam_mat + 8u);
  const float fwd_y = LoadBeF32(base, cam_mat + 24u);
  const float fwd_z = LoadBeF32(base, cam_mat + 40u);
  const float depth = std::fmaf(fwd_x, wx, std::fmaf(fwd_z, wz, fwd_y * wy));
  StoreBeF32(base, item_va + 224u, depth);
  rex::memory::MarkStoreCards(item_va, 228u);
  return true;
}

inline void CullBucketItems(PPCContext& ctx, uint8_t* base, uint32_t frustum_va, uint32_t arr_va, uint32_t count) {
  bool any_culled = false;
  for (uint32_t i = 0u; i < count; ++i) {
    const uint32_t item_va = arr_va + i * 240u;
    const uint32_t mat_va = item_va + 16u;
    const uint32_t mesh_inst = LoadBe32(base, item_va);
    const uint32_t sm_idx = LoadBe32(base, item_va + 4u);
    const uint32_t mesh = LoadBe32(base, mesh_inst + 4u);
    const uint32_t vt = LoadBe32(base, mesh);
    const uint32_t fn20 = LoadBe32(base, vt + 20u);
    const uint32_t fn24 = LoadBe32(base, vt + 24u);
    bool visible = false;
    if (fn20 == 0x8231A560u && fn24 == 0x8231A578u) [[likely]] {
      const uint32_t sm_va = LoadBe32(base, mesh + 96u) + sm_idx * 92u;
      if (FrustumCullSphereMatRaw(base, frustum_va, sm_va + 16u, mat_va) != 0u) {
        visible = (FrustumCullAabbRaw(base, frustum_va, sm_va + 36u, sm_va + 48u, mat_va) != 0u);
      }
    } else {
      ctx.r3.u64 = mesh;
      ctx.r4.u64 = sm_idx;
      CallGuestIndirect(ctx, base, fn20);
      const uint32_t sphere_va = ctx.r3.u32;
      if (FrustumCullSphereMatRaw(base, frustum_va, sphere_va, mat_va) != 0u) {
        GuestStackFrameGuard fg(ctx, 128u);
        const uint32_t min_va = fg.sp() + 64u;
        const uint32_t max_va = fg.sp() + 80u;
        ctx.r3.u64 = mesh;
        ctx.r4.u64 = sm_idx;
        ctx.r5.u64 = min_va;
        ctx.r6.u64 = max_va;
        CallGuestIndirect(ctx, base, fn24);
        if (ctx.r3.u32 == 0u) {
          visible = true;
        } else {
          visible = (FrustumCullAabbRaw(base, frustum_va, min_va, max_va, mat_va) != 0u);
        }
      }
    }
    if (!visible) {
      StoreBe32(base, item_va, 0u);
      any_culled = true;
    }
  }
  if (any_culled) {
    rex::memory::MarkStoreCards(arr_va, count * 240u);
  }
}

[[gnu::hot]] inline void SubmitBucketLoop(PPCContext& ctx, uint8_t* base, uint32_t arr_va, uint32_t count,
                                          uint32_t view_ctx, uint32_t r23, uint32_t r16, bool clear_204,
                                          bool is_transparent, uint32_t shadow_min_idx) {
  const uint32_t end_va = arr_va + count * 240u;
  for (uint32_t item_va = arr_va; item_va < end_va; item_va += 240u) {
    if (item_va + 240u < end_va) {
      __builtin_prefetch(base + item_va + 240u, 0, 1);
    }
    const uint32_t mesh_inst = LoadBe32(base, item_va);
    const uint32_t r31 = item_va + 204u;
    if (mesh_inst != 0u) {
      if (shadow_min_idx != 0u) [[unlikely]] {
        const uint32_t mesh0 = LoadBe32(base, mesh_inst + 4u);
        if (IsValidGuestPtr(mesh0)) {
          const uint32_t vt0 = LoadBe32(base, mesh0);
          if (vt0 >= 0x82000000u && vt0 < 0x82600000u && LoadBe32(base, vt0 + 80u) == 0x8231A170u) {
            const uint32_t submeshes = LoadBe32(base, mesh0 + 96u);
            const uint32_t sm_idx = LoadBe32(base, item_va + 4u);
            if (IsValidGuestPtr(submeshes) && sm_idx <= 4096u &&
                LoadBe32(base, submeshes + sm_idx * 92u + 8u) < shadow_min_idx) {
              StoreBe32(base, item_va, 0u);
              rex::memory::MarkStoreCards(item_va, 4u);
              goto done_item;
            }
          }
        }
      }

      {
        const uint32_t g = LoadBe32(base, 0x825A85B8u);
        const uint32_t env_tex = LoadBe32(base, r31 + 4u);
        if (LoadBe32(base, g + 300u) != env_tex) {
          StoreBe32(base, g + 300u, env_tex);
          rex::memory::MarkStoreCards(g + 300u, 4u);
          if (const uint32_t p3 = LoadBe32(base, g + 272u); p3 != 0u) {
            SetTexParamRaw(ctx, base, p3, env_tex ? env_tex : (g + 296u));
          }
        }
      }

      if (const uint32_t p204 = LoadBe32(base, r31 + 0u); p204 != 0u) [[unlikely]] {
        ctx.r3.u64 = p204;
        sub_82310798(ctx, base);
      }

      const uint32_t mat_pack = item_va + 16u;
      SetTransformPackRaw(base, mat_pack);

      StoreBe32(base, 0x82578038u, LoadBe32(base, LoadBe32(base, item_va + 192u)));
      const uint32_t light_env = LoadBe32(base, item_va + 196u);
      if (light_env != LoadBe32(base, 0x82577D88u)) [[unlikely]] {
        ctx.r3.u64 = light_env;
        sub_822BFBB0(ctx, base);
      }

      if (is_transparent && (LoadBe32(base, r31 + 8u) & 0x80000000u) != 0u) [[unlikely]] {
        const uint32_t g54 = LoadBe32(base, 0x825A85B4u);
        const uint32_t fn = LoadBe32(base, LoadBe32(base, g54) + 116u);
        ctx.r3.u64 = g54;
        if (fn == 0x822AD248u) sub_822AD248(ctx, base);
        else CallGuestIndirect(ctx, base, fn);
      }

      if (r16 != 0u) [[unlikely]] {
        const uint32_t g54 = LoadBe32(base, 0x825A85B4u);
        const uint32_t fn = LoadBe32(base, LoadBe32(base, g54) + 120u);
        ctx.r3.u64 = g54;
        ctx.r4.u64 = LoadBe16(base, r31 + 10u);
        if (fn == 0x822AD288u) sub_822AD288(ctx, base);
        else CallGuestIndirect(ctx, base, fn);
      }

      // Skip no-op debug profiler refcount round-trip (sub_82129310 + sub_822C24D8 + sub_822C2C40) when
      // singleton is initialized, debug tracking (singleton+9620) is off, and mesh already has sticky bit 0x08000000.
      const uint32_t sm_idx = LoadBe32(base, item_va + 4u);
      const uint32_t mesh_pre = LoadBe32(base, mesh_inst + 4u);
      const uint32_t singleton = LoadBe32(base, 0x82577D94u);
      bool skip_debug = false;
      if (singleton != 0u && LoadBe32(base, singleton + 9620u) == 0u && IsValidGuestPtr(mesh_pre)) [[likely]] {
        const uint32_t ctrl = mesh_pre + LoadBe32(base, LoadBe32(base, mesh_pre + 8u) + 4u);
        const uint32_t rc = LoadBe32(base, ctrl + 12u);
        if ((rc & 0x48000000u) == 0x08000000u) [[likely]] {
          skip_debug = true;
        }
      }
      if (!skip_debug) [[unlikely]] {
        GuestStackFrameGuard fg(ctx, 128u);
        const uint32_t ref_slot = fg.sp() + 88u;
        ctx.r3.u64 = ref_slot;
        ctx.r4.u64 = mesh_inst;
        sub_82129310(ctx, base);
        const uint32_t ref_ptr = ctx.r3.u32;
        __imp__sub_822C24D8(ctx, base);
        ctx.r4.u64 = ref_ptr;
        ctx.r5.u64 = sm_idx;
        ctx.r6.u64 = mat_pack;
        sub_822C2C40(ctx, base);
      }

      const uint32_t mesh_cur = LoadBe32(base, LoadBe32(base, item_va) + 4u);
      const uint32_t draw_fn = LoadBe32(base, LoadBe32(base, mesh_cur) + 80u);
      if (draw_fn == 0x8231A170u) [[likely]] {
        ctx.r3.u64 = mesh_cur;
        ctx.r8.u64 = sm_idx;
        if (!juiced2::DrawSubmeshOverride(ctx, base)) [[unlikely]] {
          ctx.r4.u64 = view_ctx;
          ctx.r5.u64 = r23;
          ctx.r6.u64 = mat_pack;
          ctx.r7.u64 = 0u;
          __imp__sub_8231A170(ctx, base);
        }
      } else {
        ctx.r3.u64 = mesh_cur;
        ctx.r4.u64 = view_ctx;
        ctx.r5.u64 = r23;
        ctx.r6.u64 = mat_pack;
        ctx.r7.u64 = 0u;
        ctx.r8.u64 = sm_idx;
        CallGuestIndirect(ctx, base, draw_fn);
      }

      if (LoadBe32(base, 0x82577D94u) == 0u) [[unlikely]] {
        __imp__sub_822C24D8(ctx, base);
      }

      if (const uint32_t q = LoadBe32(base, 0x82577DACu); q != 0u) [[unlikely]] {
        if (!is_transparent) {
          const uint32_t r30 = LoadBe32(base, q);
          if (r30 != 0u) {
            const uint32_t qobj = LoadBe32(base, r30);
            if (qobj != 0u && LoadBe32(base, r30 + 20u) == 1u) {
              ctx.r3.u64 = qobj;
              ctx.r4.u64 = 1u;
              __imp__sub_82394A10(ctx, base);
              StoreBe32(base, r30 + 20u, 2u);
              rex::memory::MarkStoreCards(r30 + 20u, 4u);
            }
          }
        } else {
          ctx.r3.u64 = q;
          __imp__sub_822C0390(ctx, base);
        }
        StoreBe32(base, 0x82577DACu, 0u);
      }

      if (is_transparent && (LoadBe32(base, r31 + 8u) & 0x80000000u) != 0u) [[unlikely]] {
        const uint32_t g54 = LoadBe32(base, 0x825A85B4u);
        const uint32_t fn = LoadBe32(base, LoadBe32(base, g54) + 112u);
        ctx.r3.u64 = g54;
        if (fn == 0x822AD128u) sub_822AD128(ctx, base);
        else CallGuestIndirect(ctx, base, fn);
      }

      StoreBe32(base, 0x82578038u, 0u);
    }
  done_item:
    if (clear_204 && LoadBe32(base, r31 + 0u) != 0u) {
      StoreBe32(base, r31 + 0u, 0u);
      rex::memory::MarkStoreCards(r31 + 0u, 4u);
    }
  }
}

}  // namespace

// ---- Core 0: Sampler Config, ResetState, Transform Pack, Param Helpers, Material Expressions ----

REX_HOOK_RAW(sub_822AB2C0) {
  const uint32_t cfg_va = ctx.r3.u32;
  const uint32_t sampler = ctx.r4.u32;
  if (NativesEnabled() && juiced2::d3d::Active() && IsValidGuestPtr(cfg_va)) [[likely]] {
    if (sampler < 16u) StoreBe32(base, 0x82577C70u + (sampler << 2), 0u);
    if (const uint32_t dev = ActiveDeviceVa(base)) {
      juiced2::d3d::ApplySamplerCfg(dev, sampler, base + cfg_va);
      return;
    }
  }
  __imp__sub_822AB2C0(ctx, base);
}

REX_HOOK_RAW(sub_822D8ED0) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r4.u32) && IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
    CopyParamNoSelfRaw(base, ctx.r4.u32, ctx.r5.u32);
    return;
  }
  __imp__sub_822D8ED0(ctx, base);
}

REX_HOOK_RAW(sub_822D8F80) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r4.u32) && IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
    CopyParamFixedRaw<64u>(base, ctx.r4.u32, ctx.r5.u32);
    return;
  }
  __imp__sub_822D8F80(ctx, base);
}

REX_HOOK_RAW(sub_822D1700) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r4.u32) && IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
    CopyParamFixedRaw<16u>(base, ctx.r4.u32, ctx.r5.u32);
    return;
  }
  __imp__sub_822D1700(ctx, base);
}

REX_HOOK_RAW(sub_822D0068) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32)) [[likely]] {
    SetTransformPackRaw(base, ctx.r3.u32);
    return;
  }
  __imp__sub_822D0068(ctx, base);
}

REX_HOOK_RAW(sub_822D90F8) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32)) [[likely]] {
    SetTexParamRaw(ctx, base, ctx.r3.u32, ctx.r4.u32);
    return;
  }
  __imp__sub_822D90F8(ctx, base);
}

REX_HOOK_RAW(sub_822D6228) {
  if (NativesEnabled() && juiced2::d3d::Active()) [[likely]] {
    const uint32_t dev = ActiveDeviceVa(base);
    if (dev != 0u) [[likely]] {
      StoreBe32(base, 0x82577D88u, 0u);
      if (LoadBe32(base, 0x82577DC8u) != 0u) StoreBe32(base, 0x82577DC8u, 0u);
      juiced2::d3d::UnbindTextures16(dev);
      StoreBe32(base, 0x824AE768u, 0x00010009u);
      StoreBe32(base, 0x82577DC0u, 0u);
      std::memset(base + 0x82577CB0u, 0, 64u);
      std::memset(base + 0x82577DD4u, 0, 20u);
      StoreBe32(base, 0x824AE764u, 0xFFFFFFFFu);
      StoreBe32(base, 0x824AE760u, 0xFFFFFFFFu);
      juiced2::d3d::SetPixelShader(dev, 0u);
      if (const uint32_t cb = LoadBe32(base, 0x82577DECu); cb != 0u) [[unlikely]] {
        CallGuestIndirect(ctx, base, cb);
      }
      return;
    }
  }
  __imp__sub_822D6228(ctx, base);
}

REX_HOOK_RAW(sub_822D5718) {
  const uint32_t self_va = ctx.r3.u32;
  const uint32_t slot = ctx.r4.u32;
  const uint32_t tex_ptr_va = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(self_va) || !IsValidGuestPtr(tex_ptr_va)) {
    __imp__sub_822D5718(ctx, base);
    return;
  }
  const uint32_t val = LoadBe32(base, tex_ptr_va);
  const uint32_t dst_slot = self_va + ((slot + 5u) << 2);
  if (LoadBe32(base, dst_slot) != val) {
    StoreBe32(base, dst_slot, val);
    rex::memory::MarkStoreCards(dst_slot, 4u);
  }
  const uint32_t k = slot - 1u;
  if (k != 0u && k != 2u && k != 8u && k != 9u) {
    if (val == 0u) return;
    const uint32_t ctrl = val + LoadBe32(base, LoadBe32(base, val + 8u) + 4u);
    const uint32_t rc = LoadBe32(base, ctrl + 12u);
    if ((rc & 0x40000000u) == 0u && (rc & 0x3FFFu) != 0u) [[likely]] {
      return;  // AddRef + immediate Release on a live non-zombie object is a pure no-op.
    }
  }
  uint32_t r29 = 0u;
  if (val != 0u) {
    const uint32_t ctrl = val + LoadBe32(base, LoadBe32(base, val + 8u) + 4u);
    AtomicAddBe32(base, ctrl + 12u, 1);
    rex::memory::MarkStoreCards(ctrl + 12u, 4u);
    const uint32_t rc = LoadBe32(base, ctrl + 12u);
    if ((rc & 0x40000000u) != 0u) [[unlikely]] {
      RefRelease(ctx, base, ctrl + 8u);
      r29 = 0u;
    } else {
      r29 = val;
    }
  }
  if (k == 0u || k == 2u || k == 8u || k == 9u) {
    GuestStackFrameGuard fg(ctx, 128u);
    const uint32_t tmp_va = fg.sp() + 80u;
    StoreBe32(base, tmp_va, r29);
    const uint32_t g = LoadBe32(base, 0x825A85B8u);
    if (k == 0u) {
      if (LoadBe32(base, g + 296u) != r29) {
        ctx.r3.u64 = g + 296u;
        ctx.r4.u64 = tmp_va;
        sub_82081670(ctx, base);
      }
      const uint32_t p4 = LoadBe32(base, g + 300u);
      const uint32_t p3 = LoadBe32(base, g + 272u);
      if (p3 != 0u) SetTexParamRaw(ctx, base, p3, p4 ? p4 : (g + 296u));
    } else if (k == 2u) {
      if (const uint32_t p3 = LoadBe32(base, g + 280u); p3 != 0u) SetTexParamRaw(ctx, base, p3, tmp_va);
    } else if (k == 8u) {
      if (const uint32_t p3 = LoadBe32(base, g + 284u); p3 != 0u) SetTexParamRaw(ctx, base, p3, tmp_va);
      if (r29 != 0u && LoadBe32(base, 0x825A5E80u) != r29) {
        ctx.r3.u64 = 0x825A5E80u;
        ctx.r4.u64 = tmp_va;
        sub_82081670(ctx, base);
      }
    } else {  // k == 9u
      if (const uint32_t p3 = LoadBe32(base, g + 288u); p3 != 0u) SetTexParamRaw(ctx, base, p3, tmp_va);
    }
  }
  if (r29 != 0u) {
    const uint32_t ctrl = r29 + LoadBe32(base, LoadBe32(base, r29 + 8u) + 4u);
    RefRelease(ctx, base, ctrl + 8u);
  }
}

REX_HOOK_RAW(sub_822DAF90) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32)) [[likely]] {
    StoreBe32(base, ctx.r4.u32, LoadBe32(base, ctx.r3.u32 + 8u));
    rex::memory::MarkStoreCards(ctx.r4.u32, 4u);
    ctx.r3.u64 = 1u;
    return;
  }
  __imp__sub_822DAF90(ctx, base);
}

REX_HOOK_RAW(sub_822DAEF8) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32) &&
      IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
    EvalMatExprToGuest(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    ctx.r3.u64 = 1u;
    return;
  }
  __imp__sub_822DAEF8(ctx, base);
}

REX_HOOK_RAW(sub_822DB438) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32) &&
      IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
#if !REX_PLATFORM_SWITCH
    if (NativesVerifyOn()) {
      const uint32_t dst_va = ctx.r4.u32;
      const uint32_t saved = LoadBe32(base, dst_va);
      PPCContext nctx = ctx;
      EvalMatExprToGuest(nctx, base, ctx.r3.u32, dst_va, ctx.r5.u32);
      const uint32_t got = LoadBe32(base, dst_va);
      StoreBe32(base, dst_va, saved);
      __imp__sub_822DB438(ctx, base);
      const uint32_t ref = LoadBe32(base, dst_va);
      NoteVerify("sub_822DB438", got == ref && ctx.r3.u32 == 1u, got, ref);
      return;
    }
#endif
    EvalMatExprToGuest(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    ctx.r3.u64 = 1u;
    return;
  }
  __imp__sub_822DB438(ctx, base);
}

REX_HOOK_RAW(sub_822DBC98) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32) &&
      IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
    const uint32_t written = EvalMatExprToGuest(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    if (written != 0xFFFFFFFFu) {
      ctx.r3.u64 = written >> 2;
      return;
    }
  }
  __imp__sub_822DBC98(ctx, base);
}

// ---- Core 0: Full Native Main Draw-Bucket Submission Loop (sub_822BD0B0) ----

REX_HOOK_RAW(sub_822BD0B0) {
  const uint32_t vm = ctx.r3.u32;
  const uint32_t view_ctx = ctx.r4.u32;
  const uint32_t mask_arg = ctx.r6.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(vm) || !IsValidGuestPtr(view_ctx)) {
    __imp__sub_822BD0B0(ctx, base);
    return;
  }

  const uint32_t view_idx = LoadBe32(base, vm + 0x34194u);
  const uint32_t view_mask = LoadBe32(base, vm + 0x34198u);
  const uint32_t r22 = view_mask & mask_arg;
  const uint32_t r11 = vm + view_idx * 416u;
  const uint32_t r23 = r11 + 432u;
  const uint32_t r24 = LoadBe32(base, r11 + 800u);
  const uint32_t r16 = (LoadBe32(base, LoadBe32(base, view_ctx) + 44u) >> 3) & 1u;
  const bool clear_204 = (r22 & 0x8u) != 0u;
  const int32_t sh_thresh = REXCVAR_GET(juiced2_shadow_min_indices);
  const uint32_t shadow_min_idx = (sh_thresh > 0 && base[0x82577927u] != 0u) ? static_cast<uint32_t>(sh_thresh) : 0u;

  if (r16 != 0u) [[unlikely]] {
    const uint32_t g54 = LoadBe32(base, 0x825A85B4u);
    ctx.r3.u64 = g54;
    CallGuestIndirect(ctx, base, LoadBe32(base, LoadBe32(base, g54) + 112u));
  }

  // Bucket 0: Opaque
  if ((r22 & 0x1u) != 0u) {
    const uint32_t arr_va = LoadBe32(base, r24 + 0u);
    const uint32_t count = LoadBe32(base, r24 + 20u);
    if (count != 0u) {
      SubmitBucketLoop(ctx, base, arr_va, count, view_ctx, r23, r16, clear_204, false, shadow_min_idx);
    }
  }

  // Sky / environment special mesh (flag 0x200)
  {
    const uint32_t vc0 = LoadBe32(base, view_ctx);
    if ((LoadBe32(base, vc0 + 40u) & 0x200u) != 0u) {
      const uint32_t cam_obj = LoadBe32(base, LoadBe32(base, vc0 + 32u) + 2448u);
      const uint32_t sky_mesh = cam_obj ? LoadBe32(base, cam_obj + 332u) : 0u;
      if (sky_mesh != 0u) {
        const uint32_t ctrl = sky_mesh + LoadBe32(base, LoadBe32(base, sky_mesh + 8u) + 4u);
        AtomicAddBe32(base, ctrl + 12u, 1);
        rex::memory::MarkStoreCards(ctrl + 12u, 4u);

        GuestStackFrameGuard fg(ctx, 256u);
        const uint32_t mat_va = fg.sp() + 96u;
        const uint32_t wvp_va = fg.sp() + 144u;
        const uint32_t cam_obj2 = LoadBe32(base, LoadBe32(base, LoadBe32(base, view_ctx) + 32u) + 2448u);
        const uint32_t cam_mat = SelectPrevFrameMat(base, cam_obj2 + 112u);
        std::memcpy(base + mat_va, base + cam_mat, 48u);
        Mat4x4Mul3x4Be(base + wvp_va, base + ((r23 + 112u) & ~0xFu), base + (mat_va & ~0xFu));
        const uint32_t g = LoadBe32(base, 0x825A85B8u);
        if (const uint32_t p = LoadBe32(base, g + 124u); p != 0u) {
          CopyParamFixedRaw<64u>(base, p, wvp_va);
        }
        ctx.r3.u64 = sky_mesh;
        CallGuestIndirect(ctx, base, LoadBe32(base, LoadBe32(base, sky_mesh) + 12u));
        const uint32_t sm_cnt = ctx.r3.u32;
        for (uint32_t i = 0u; i < sm_cnt; ++i) {
          const uint32_t dfn = LoadBe32(base, LoadBe32(base, sky_mesh) + 80u);
          if (dfn == 0x8231A170u) [[likely]] {
            ctx.r3.u64 = sky_mesh;
            ctx.r8.u64 = i;
            if (!juiced2::DrawSubmeshOverride(ctx, base)) {
              ctx.r4.u64 = view_ctx;
              ctx.r5.u64 = r23;
              ctx.r6.u64 = mat_va;
              ctx.r7.u64 = 0u;
              __imp__sub_8231A170(ctx, base);
            }
          } else {
            ctx.r3.u64 = sky_mesh;
            ctx.r4.u64 = view_ctx;
            ctx.r5.u64 = r23;
            ctx.r6.u64 = mat_va;
            ctx.r7.u64 = 0u;
            ctx.r8.u64 = i;
            CallGuestIndirect(ctx, base, dfn);
          }
        }
        const uint32_t ctrl2 = sky_mesh + LoadBe32(base, LoadBe32(base, sky_mesh + 8u) + 4u);
        RefRelease(ctx, base, ctrl2 + 8u);
      }
    }
  }

  // Bucket 1: Alpha-test + flag 0x2000 + flag 0x4000 (crowd spectator batches)
  if ((r22 & 0x2u) != 0u) {
    const uint32_t arr_va = LoadBe32(base, r24 + 4u);
    const uint32_t count = LoadBe32(base, r24 + 24u);
    if (count != 0u) {
      SubmitBucketLoop(ctx, base, arr_va, count, view_ctx, r23, r16, clear_204, false, shadow_min_idx);
    }

    if ((LoadBe32(base, LoadBe32(base, view_ctx) + 40u) & 0x2000u) != 0u) {
      GuestStackFrameGuard fg(ctx, 128u);
      const uint32_t slot80 = fg.sp() + 80u;
      ctx.r3.u64 = slot80;
      __imp__sub_8224D618(ctx, base);
      if (const uint32_t p = LoadBe32(base, 0x82577B74u); p != 0u) {
        StoreBe32(base, p + 80u, 1u);
        rex::memory::MarkStoreCards(p + 80u, 4u);
      }
      if (const uint32_t obj = LoadBe32(base, slot80); obj != 0u) {
        RefRelease(ctx, base, obj);
        StoreBe32(base, slot80, 0u);
      }
    }

    const uint32_t vc1 = LoadBe32(base, view_ctx);
    if ((LoadBe32(base, vc1 + 40u) & 0x4000u) != 0u) {
      const uint32_t crowd = LoadBe32(base, LoadBe32(base, vc1 + 32u) + 16u);
      if (crowd != 0u && LoadBe32(base, 0x824AF888u) != 0u && LoadBe32(base, crowd + 8u) != 0u) {
        constexpr uint32_t kCrowdBuf = 0x824CF130u;
        StoreBe32(base, kCrowdBuf + 2932u, 0u);
        StoreBe32(base, kCrowdBuf + 2936u, 0u);
        std::memset(base + kCrowdBuf, 0, 2928u);
        rex::memory::MarkStoreCards(kCrowdBuf, 2940u);
        uint32_t entry = crowd + 516u;
        for (uint32_t i = 0u; i < 31u; ++i, entry += 336u) {
          if (LoadBe32(base, entry - 288u) != 0u) {
            const uint32_t idx = LoadBe32(base, entry);
            const uint32_t pose_arr = LoadBe32(base, crowd + 200u) + idx * 3096u + 24u;
            ctx.r3.u64 = entry - 308u;
            ctx.r4.u64 = crowd + 96u;
            ctx.r5.u64 = view_ctx;
            ctx.r6.u64 = r23;
            ctx.r7.u64 = pose_arr;
            sub_8224B5B8(ctx, base);
          }
        }
      }
    }
  }

  // Bucket 2: Transparent
  {
    uint32_t singleton = LoadBe32(base, 0x82577D94u);
    if (singleton == 0u) {
      __imp__sub_822C24D8(ctx, base);
      singleton = ctx.r3.u32;
    }
    if (LoadBe32(base, singleton + 9636u) != 0u && (r22 & 0x4u) != 0u) {
      const uint32_t arr_va = LoadBe32(base, r24 + 8u);
      const uint32_t count = LoadBe32(base, r24 + 28u);
      if (count != 0u) {
        SubmitBucketLoop(ctx, base, arr_va, count, view_ctx, r23, r16, clear_204, true, shadow_min_idx);
      }
    }
  }

  // Reset env texture override
  {
    const uint32_t g = LoadBe32(base, 0x825A85B8u);
    if (LoadBe32(base, g + 300u) != 0u) {
      StoreBe32(base, g + 300u, 0u);
      rex::memory::MarkStoreCards(g + 300u, 4u);
      if (const uint32_t p3 = LoadBe32(base, g + 272u); p3 != 0u) {
        SetTexParamRaw(ctx, base, p3, g + 296u);
      }
    }
  }

  if (r16 != 0u) [[unlikely]] {
    const uint32_t g54 = LoadBe32(base, 0x825A85B4u);
    ctx.r3.u64 = g54;
    CallGuestIndirect(ctx, base, LoadBe32(base, LoadBe32(base, g54) + 116u));
  }
}

// ---- Direct REX_HOOK_RAW bindings for previously-overridden handwritten natives (zero bypass!) ----

REX_HOOK_RAW(sub_8231A170) {
  if (juiced2::DrawSubmeshOverride(ctx, base)) [[likely]] return;
  __imp__sub_8231A170(ctx, base);
}

REX_HOOK_RAW(sub_822D6178) {
  if (juiced2::ApplyMaterialPassOverride(ctx, base)) [[likely]] return;
  __imp__sub_822D6178(ctx, base);
}

REX_HOOK_RAW(sub_822DADC0) {
  if (juiced2::MaterialParamCopyOverride(ctx, base)) [[likely]] return;
  __imp__sub_822DADC0(ctx, base);
}

REX_HOOK_RAW(sub_822431B0) {
  if (juiced2::DrawSkinnedMeshOverride(ctx, base)) [[likely]] return;
  __imp__sub_822431B0(ctx, base);
}

REX_HOOK_RAW(sub_8223E448) {
  if (juiced2::CopyPosNormStreamOverride(ctx, base)) [[likely]] return;
  __imp__sub_8223E448(ctx, base);
}

REX_HOOK_RAW(sub_822441C0) {
  if (juiced2::EvalBoneAnimsOverride(ctx, base)) [[likely]] return;
  __imp__sub_822441C0(ctx, base);
}

REX_HOOK_RAW(sub_82244F70) {
  if (juiced2::EvalTrackOverride(ctx, base)) [[likely]] return;
  __imp__sub_82244F70(ctx, base);
}

REX_HOOK_RAW(sub_82251548) {
  if (juiced2::UpdateBoneWorldMatricesOverride(ctx, base)) [[likely]] return;
  __imp__sub_82251548(ctx, base);
}

REX_HOOK_RAW(sub_822C8828) {
  if (juiced2::MeasureStringWidthOverride(ctx, base)) [[likely]] return;
  __imp__sub_822C8828(ctx, base);
}

// ---- Core 2: Frustum AABB Cull (sub_822EC968), Trans RenderItem (sub_822CFC40),
//              World View Submit (sub_822BDB70), World View Process (sub_822BC718),
//              String Lookup (sub_822540E8 / sub_82333518) ----

REX_HOOK_RAW(sub_822EC968) {
  const uint32_t frustum_va = ctx.r3.u32;
  const uint32_t min_va = ctx.r4.u32;
  const uint32_t max_va = ctx.r5.u32;
  const uint32_t mat_va = ctx.r6.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(frustum_va) || !IsValidGuestPtr(min_va) ||
      !IsValidGuestPtr(max_va) || !IsValidGuestPtr(mat_va)) {
    __imp__sub_822EC968(ctx, base);
    return;
  }
  const uint32_t res = FrustumCullAabbRaw(base, frustum_va, min_va, max_va, mat_va);
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_822EC968(ref_ctx, base);
    NoteVerify("sub_822EC968", res == ref_ctx.r3.u32, res, ref_ctx.r3.u32);
  }
#endif
  ctx.r3.u64 = res;
}

REX_HOOK_RAW(sub_822CFC40) {
  const uint32_t item_va = ctx.r3.u32;
  const uint32_t mesh_inst = ctx.r4.u32;
  const uint32_t submesh_idx = ctx.r5.u32;
  const uint32_t mat_pack = ctx.r6.u32;
  const uint32_t p7 = ctx.r7.u32;
  const uint32_t p8 = ctx.r8.u32;
  const uint32_t view_ctx = ctx.r10.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(item_va) || !IsValidGuestPtr(mesh_inst) ||
      !IsValidGuestPtr(mat_pack) || !IsValidGuestPtr(view_ctx)) {
    __imp__sub_822CFC40(ctx, base);
    return;
  }
  const uint32_t caller_sp = ctx.r1.u32;
  const uint32_t cam_ptr_va = LoadBe32(base, caller_sp + 84u);
  const uint32_t arg_208 = LoadBe32(base, caller_sp + 92u);
  const uint32_t arg_212 = LoadBe32(base, caller_sp + 100u);
#if !REX_PLATFORM_SWITCH
  uint8_t saved_before[240];
  const bool do_verify = NativesVerifyOn();
  if (do_verify) std::memcpy(saved_before, base + item_va, 240u);
#endif
  if (!InitTransRenderItemDirect(base, item_va, mesh_inst, submesh_idx, base + mat_pack, p7, p8, view_ctx,
                                 cam_ptr_va, arg_208, arg_212)) {
    __imp__sub_822CFC40(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  if (do_verify) {
    uint8_t got[240];
    std::memcpy(got, base + item_va, 240u);
    std::memcpy(base + item_va, saved_before, 240u);
    PPCContext ref_ctx = ctx;
    __imp__sub_822CFC40(ref_ctx, base);
    bool ok = (ref_ctx.r3.u32 == item_va) && (std::memcmp(got, base + item_va, 224u) == 0);
    uint32_t ga = 0, rb = 0;
    if (ok) {
      const float gf = LoadBeF32Ptr(got + 224), rf = LoadBeF32(base, item_va + 224u);
      if (std::fabs(gf - rf) > 1e-3f && !(std::isnan(gf) && std::isnan(rf))) {
        ok = false;
        ga = std::bit_cast<uint32_t>(gf);
        rb = std::bit_cast<uint32_t>(rf);
      }
    }
    NoteVerify("sub_822CFC40", ok, ga, rb);
    std::memcpy(base + item_va, got, 240u);
  }
#endif
  ctx.r3.u64 = item_va;
}

namespace {

// ----------------------------------------------------------------------------
// 0.11.0 World View & Main Thread helpers
// ----------------------------------------------------------------------------
[[gnu::hot]] inline uint32_t TestSubmeshDirVisHost(const uint8_t* base, uint32_t mesh_va, uint32_t sm_i,
                                                   float x, float y, float z, float min_ratio) noexcept {
  const uint32_t tbl = LoadBe32(base, mesh_va + 56u);
  if (tbl == 0u) return 1u;
  const uint32_t entry = tbl + sm_i * 132u;
  const float len = std::sqrt(std::fmaf(z, z, std::fmaf(x, x, y * y)));
  if (len < LoadBeF32(base, 0x824CBEACu)) return 1u;
  if ((LoadBeF32(base, entry + 128u) / len) < min_ratio) return 0u;

  const float uf = ((y / len) + 1.0f) * 15.5f;
  const uint32_t u = static_cast<uint32_t>(rex::ppc::fctiwz(static_cast<double>(uf)));
  const float xz = std::sqrt(std::fmaf(x, x, z * z)) + std::bit_cast<float>(0x34000000u);
  float vf = ((z / xz) + 1.0f) * std::bit_cast<float>(0x40FFFDF4u);
  if (!(x < 0.0f)) vf = 31.0f - vf;
  const uint32_t v = static_cast<uint32_t>(rex::ppc::fctiwz(static_cast<double>(vf)));
  const uint32_t mask = static_cast<uint32_t>(1ull << (u & 0x3Fu));
  return LoadBe32(base, entry + (v << 2)) & mask;
}

[[gnu::hot]] inline void WorldViewSubmitRaw(PPCContext& ctx, uint8_t* base, uint32_t r3_arg, uint32_t r30,
                                            uint32_t r29, uint32_t r31, uint32_t bucket_kind, uint32_t p7,
                                            uint32_t p8, uint32_t view_ctx, uint32_t arg_nrm, uint32_t arg_sc,
                                            uint32_t arg_212) {
  const uint32_t mesh0 = LoadBe32(base, r29 + 4u);
  if (!IsValidGuestPtr(mesh0)) {
    GuestStackFrameGuard fg(ctx, 128u);
    StoreBe32(base, fg.sp() + 84u, arg_nrm);
    StoreBe32(base, fg.sp() + 92u, arg_sc);
    StoreBe32(base, fg.sp() + 100u, arg_212);
    ctx.r3.u64 = r3_arg;
    ctx.r4.u64 = r30;
    ctx.r5.u64 = r29;
    ctx.r6.u64 = r31;
    ctx.r7.u64 = bucket_kind;
    ctx.r8.u64 = p7;
    ctx.r9.u64 = p8;
    ctx.r10.u64 = view_ctx;
    __imp__sub_822BDB70(ctx, base);
    return;
  }
  const uint32_t vt0 = LoadBe32(base, mesh0);
  const uint32_t fn12 = LoadBe32(base, vt0 + 12u);
  uint32_t sm_count;
  if (fn12 == 0x82318868u) [[likely]] {
    sm_count = LoadBe32(base, mesh0 + 100u);
  } else {
    GuestStackFrameGuard fg(ctx, 112u);
    ctx.r3.u64 = mesh0;
    CallGuestIndirect(ctx, base, fn12);
    sm_count = ctx.r3.u32;
  }

  const uint32_t mesh = LoadBe32(base, r29 + 4u);
  const uint32_t cam_info = r30 + 164u;
  const uint32_t vp_va = LoadBe32(base, r30 + 148u);
  const uint32_t r23 = r30 + LoadBe32(base, r30 + 128u) * 44u + 40u;

  const uint8_t* const wm = base + r31;
  const float m03 = LoadBeF32Ptr(wm + 12), m13 = LoadBeF32Ptr(wm + 28), m23 = LoadBeF32Ptr(wm + 44);
  const float cam_x_info = LoadBeF32(base, cam_info + 4u);
  const float cam_y_info = LoadBeF32(base, cam_info + 8u);
  const float cam_z_info = LoadBeF32(base, cam_info + 12u);

  const float bx = LoadBeF32(base, mesh + 20u) + m03;
  const float by = LoadBeF32(base, mesh + 24u) + m13;
  const float bz = LoadBeF32(base, mesh + 28u) + m23;
  const float br = LoadBeF32(base, mesh + 36u);

  const float dx = cam_x_info - bx, dy = cam_y_info - by, dz = cam_z_info - bz;
  float dist = std::sqrt(std::fmaf(dx, dx, std::fmaf(dz, dz, dy * dy))) - br;
  if (!(dist > 0.0f)) dist = std::bit_cast<float>(0x34000000u);

  if ((br / dist) < LoadBeF32(base, cam_info + 20u)) {
    StoreBe32(base, cam_info + 24u, LoadBe32(base, cam_info + 24u) + 1u);
    return;
  }
  StoreBe32(base, cam_info + 28u, LoadBe32(base, cam_info + 28u) + 1u);

  const bool need_vis = (LoadBe32(base, 0x82577D70u) != 0u && LoadBe32(base, mesh + 56u) != 0u);
  const float near_thresh = need_vis ? static_cast<float>(REXCVAR_GET(juiced2_car_near_cm)) : LoadBeF32(base, 0x824AE7ACu);
  const bool is_near = (dist < near_thresh);
  if (is_near) StoreBe32(base, 0x82577D7Cu, LoadBe32(base, 0x82577D7Cu) + 1u);
  else StoreBe32(base, 0x82577D78u, LoadBe32(base, 0x82577D78u) + 1u);

  if (bucket_kind >= 3u || sm_count == 0u) return;

  // Build 176-byte mat_pack directly on C++ stack (aligned 16 for NEON Mat4x4Mul3x4Be)
  alignas(16) uint8_t mat_pack[176];
  BuildRenderItemMatrixHost(mat_pack, base, vp_va, r31, arg_nrm, arg_sc);
  StoreBeF32Ptr(mat_pack + 172, is_near ? 1.0f : 0.0f);

  const uint32_t view_m4 = LoadBe32(base, view_ctx + 4u);
  if (view_m4 != 0u) {
    if ((SelectPrevFrameU32(base, view_m4) & 0x1000u) != 0u) arg_212 |= 0x80000000u;
  }

  const uint32_t cam_ptr_va = LoadBe32(base, r30 + 144u);
  const uint32_t arg_208 = LoadBe32(base, r30 + 152u);
  const float car_far_cm = static_cast<float>(REXCVAR_GET(juiced2_car_far_cm));
  const bool is_far_car = need_vis && (dist >= car_far_cm);
  float f30_val = LoadBeF32(base, cam_info + 0u);
  if (is_far_car) {
    const float rmul = static_cast<float>(REXCVAR_GET(juiced2_car_far_ratio_mul));
    if (rmul > 1.0f) f30_val *= rmul;
  }
  const uint32_t car_far_min_idx =
      is_far_car ? static_cast<uint32_t>(std::max(0, static_cast<int>(REXCVAR_GET(juiced2_car_far_min_indices)))) : 0u;

  float lcam_x = 0.0f, lcam_y = 0.0f, lcam_z = 0.0f;
  if (need_vis) [[unlikely]] {
    const float rx = cam_x_info - m03, ry = cam_y_info - m13, rz = cam_z_info - m23;
    lcam_x = std::fmaf(rx, LoadBeF32Ptr(wm + 0), std::fmaf(LoadBeF32Ptr(wm + 32), rz, LoadBeF32Ptr(wm + 16) * ry));
    lcam_y = std::fmaf(LoadBeF32Ptr(wm + 4), rx, std::fmaf(LoadBeF32Ptr(wm + 36), rz, LoadBeF32Ptr(wm + 20) * ry));
    lcam_z = std::fmaf(LoadBeF32Ptr(wm + 8), rx, std::fmaf(LoadBeF32Ptr(wm + 40), rz, LoadBeF32Ptr(wm + 24) * ry));
  }

  // Hoist loop-invariant camera, mesh, and world matrix fields outside the submesh loop
  const uint32_t vt = LoadBe32(base, mesh);
  const uint32_t submeshes = LoadBe32(base, mesh + 96u);
  const uint32_t cam_holder = LoadBe32(base, cam_ptr_va);
  const bool is_std_mesh =
      IsValidGuestPtr(submeshes) && IsValidGuestPtr(cam_holder) &&
      (bucket_kind == 2u ? (LoadBe32(base, vt + 20u) == 0x8231A560u)
                         : (LoadBe32(base, vt + 28u) == 0x8231A628u && LoadBe32(base, vt + 20u) == 0x8231A560u &&
                            LoadBe32(base, vt + 24u) == 0x8231A578u));

  float cam_x = 0.0f, cam_y = 0.0f, cam_z = 0.0f;
  float fwd_x = 0.0f, fwd_y = 0.0f, fwd_z = 0.0f;
  float pm00 = 0.0f, pm01 = 0.0f, pm02 = 0.0f, pm03 = 0.0f;
  float pm10 = 0.0f, pm11 = 0.0f, pm12 = 0.0f, pm13 = 0.0f;
  float pm20 = 0.0f, pm21 = 0.0f, pm22 = 0.0f, pm23 = 0.0f;
  float view_prio = 0.0f;
  if (is_std_mesh) [[likely]] {
    const uint32_t cam_mat = SelectPrevFrameMat(base, cam_holder + 112u);
    if (bucket_kind == 2u) {
      fwd_x = LoadBeF32(base, cam_mat + 8u);
      fwd_y = LoadBeF32(base, cam_mat + 24u);
      fwd_z = LoadBeF32(base, cam_mat + 40u);
    } else {
      cam_x = LoadBeF32(base, cam_mat + 12u);
      cam_y = LoadBeF32(base, cam_mat + 28u);
      cam_z = LoadBeF32(base, cam_mat + 44u);
      if (view_m4) view_prio = LoadBeF32(base, view_m4 + 380u);
    }
    pm00 = LoadBeF32Ptr(mat_pack + 0);  pm01 = LoadBeF32Ptr(mat_pack + 4);
    pm02 = LoadBeF32Ptr(mat_pack + 8);  pm03 = LoadBeF32Ptr(mat_pack + 12);
    pm10 = LoadBeF32Ptr(mat_pack + 16); pm11 = LoadBeF32Ptr(mat_pack + 20);
    pm12 = LoadBeF32Ptr(mat_pack + 24); pm13 = LoadBeF32Ptr(mat_pack + 28);
    pm20 = LoadBeF32Ptr(mat_pack + 32); pm21 = LoadBeF32Ptr(mat_pack + 36);
    pm22 = LoadBeF32Ptr(mat_pack + 40); pm23 = LoadBeF32Ptr(mat_pack + 44);
  }

  const uint32_t cap = (bucket_kind == 0u) ? 4000u : (bucket_kind == 1u ? 1024u : 512u);
  const uint32_t arr_off = bucket_kind * 4u;
  const uint32_t cnt_off = 20u + bucket_kind * 4u;
  const uint32_t arr_va = LoadBe32(base, r23 + arr_off);
  uint32_t cur_cnt = LoadBe32(base, r23 + cnt_off);
  const uint32_t start_cnt = cur_cnt;
  uint32_t first_item = 0u, last_item_end = 0u;

  for (uint32_t sm_i = 0u; sm_i < sm_count; ++sm_i) {
    if (need_vis) [[unlikely]] {
      if (TestSubmeshDirVisHost(base, mesh, sm_i, lcam_x, lcam_y, lcam_z, f30_val) == 0u) continue;
      if (car_far_min_idx != 0u && is_std_mesh) {
        if (LoadBe32(base, submeshes + sm_i * 92u + 8u) < car_far_min_idx) continue;
      }
    }

    if (cur_cnt >= cap) break;
    const uint32_t item_va = arr_va + cur_cnt * 240u;
    ++cur_cnt;
    if (item_va == 0u) continue;

    if (is_std_mesh) [[likely]] {
      StoreBe32(base, item_va + 0u, r29);
      StoreBe32(base, item_va + 4u, sm_i);
      CopyFixed176(base + item_va + 16u, mat_pack);
      StoreBe32(base, item_va + 192u, p7);
      StoreBe32(base, item_va + 196u, p8);
      StoreBe32(base, item_va + 204u, view_m4);
      StoreBe32(base, item_va + 208u, arg_208);
      StoreBe32(base, item_va + 212u, arg_212);

      const uint32_t sm_va = submeshes + sm_i * 92u;
      const float cx = LoadBeF32(base, sm_va + 16u);
      const float cy = LoadBeF32(base, sm_va + 20u);
      const float cz = LoadBeF32(base, sm_va + 24u);
      const float wx = std::fmaf(pm00, cx, std::fmaf(pm01, cy, pm02 * cz)) + pm03;
      const float wy = std::fmaf(pm12, cz, std::fmaf(pm10, cx, pm11 * cy)) + pm13;
      const float wz = std::fmaf(pm22, cz, std::fmaf(pm20, cx, pm21 * cy)) + pm23;

      if (bucket_kind == 2u) {
        StoreBeF32(base, item_va + 224u, std::fmaf(fwd_x, wx, std::fmaf(fwd_z, wz, fwd_y * wy)));
      } else {
        const float min_y = LoadBeF32(base, sm_va + 40u);
        const float max_y = LoadBeF32(base, sm_va + 52u);
        const float d0 = (pm13 + min_y) - cam_y;
        const float d1 = (pm13 + max_y) - cam_y;
        float y_dist = 0.0f;
        if (d0 * d1 > 0.0f) {
          const float ad0 = std::fabs(d0);
          const float ad1 = std::fabs(d1);
          y_dist = (ad0 < ad1) ? ad0 : ad1;
        }
        const float bias = std::min(y_dist * std::bit_cast<float>(0x3A83126Fu), std::bit_cast<float>(0x3ECCCCCDu));
        const float ddx = wx - cam_x, ddy = wy - cam_y, ddz = wz - cam_z;
        StoreBeF32(base, item_va + 224u, std::fmaf(ddx, ddx, std::fmaf(ddz, ddz, ddy * ddy)));
        const float prio = view_m4 ? view_prio : LoadBeF32(base, LoadBe32(base, sm_va + 0u) + 12u);
        StoreBeF32(base, item_va + 228u, prio + bias);
      }
      if (first_item == 0u) first_item = item_va;
      last_item_end = item_va + 232u;
    } else [[unlikely]] {
      StoreBe32(base, r23 + cnt_off, cur_cnt);
      rex::memory::MarkStoreCards(r23 + cnt_off, 4u);
      GuestStackFrameGuard fg(ctx, 320u);
      const uint32_t mp_va = fg.sp() + 128u;
      std::memcpy(base + mp_va, mat_pack, 176u);
      StoreBe32(base, fg.sp() + 84u, cam_ptr_va);
      StoreBe32(base, fg.sp() + 92u, arg_208);
      StoreBe32(base, fg.sp() + 100u, arg_212);
      ctx.r3.u64 = item_va;
      ctx.r4.u64 = r29;
      ctx.r5.u64 = sm_i;
      ctx.r6.u64 = mp_va;
      ctx.r7.u64 = p7;
      ctx.r8.u64 = p8;
      ctx.r9.u64 = vp_va;
      ctx.r10.u64 = view_ctx;
      if (bucket_kind == 2u) __imp__sub_822CFC40(ctx, base);
      else __imp__sub_822CFD48(ctx, base);
    }
  }

  if (cur_cnt != start_cnt) {
    StoreBe32(base, r23 + cnt_off, cur_cnt);
    rex::memory::MarkStoreCards(r23 + cnt_off, 4u);
    if (last_item_end > first_item) {
      rex::memory::MarkStoreCards(first_item, last_item_end - first_item);
    }
  }
}

[[gnu::hot]] inline uint32_t SceneObjVisTestRaw(const uint8_t* base, uint32_t obj_va, uint32_t view_ctx_va,
                                                uint32_t frustum_va) noexcept {
  float sx = 0.0f, sy = 0.0f, sz = 0.0f, sr = 0.0f;
  if (const uint32_t mesh = LoadBe32(base, obj_va + 332u); mesh != 0u) {
    const float lx = LoadBeF32(base, mesh + 20u);
    const float ly = LoadBeF32(base, mesh + 24u);
    const float lz = LoadBeF32(base, mesh + 28u);
    const float lr = LoadBeF32(base, mesh + 36u);
    const uint32_t w_va = SelectPrevFrameMat(base, obj_va + 112u);
    const uint8_t* const m = base + w_va;
    sx = std::fmaf(lx, LoadBeF32Ptr(m + 0), std::fmaf(LoadBeF32Ptr(m + 4), ly, LoadBeF32Ptr(m + 8) * lz)) +
         LoadBeF32Ptr(m + 12);
    sy = std::fmaf(LoadBeF32Ptr(m + 24), lz, std::fmaf(LoadBeF32Ptr(m + 16), lx, LoadBeF32Ptr(m + 20) * ly)) +
         LoadBeF32Ptr(m + 28);
    sz = std::fmaf(LoadBeF32Ptr(m + 40), lz, std::fmaf(LoadBeF32Ptr(m + 32), lx, LoadBeF32Ptr(m + 36) * ly)) +
         LoadBeF32Ptr(m + 44);
    sr = LoadBeF32(base, obj_va + 400u) * lr;
  }
  if (FrustumCullSphereRaw(base, frustum_va, sx, sy, sz, sr) != 0u) return 1u;
  return (~LoadBe32(base, LoadBe32(base, view_ctx_va) + 40u) >> 15) & 1u;
}

[[gnu::hot]] inline uint32_t ResolveLightEnvRaw(PPCContext& ctx, uint8_t* base, uint32_t obj_va, uint32_t scene_va,
                                                uint32_t frame_token) {
  uint32_t cur = obj_va;
  for (uint32_t depth = 0u; depth < 64u; ++depth) {
    if ((SelectPrevFrameU32(base, cur) & 0x800u) != 0u) {
      const uint32_t r30 = LoadBe32(base, cur + 24u);
      if (r30 != 0u) {
        const uint32_t epoch = LoadBe32(base, 0x82577DFCu);
        if (LoadBe32(base, r30 + 204u) >= epoch) {
          if (LoadBe32(base, r30 + 200u) == frame_token) return r30 + 8u;
          const uint32_t w_va = SelectPrevFrameMat(base, cur + 112u);
          if (LoadBeF32(base, w_va + 12u) == LoadBeF32(base, r30 + 208u) &&
              LoadBeF32(base, w_va + 28u) == LoadBeF32(base, r30 + 212u) &&
              LoadBeF32(base, w_va + 44u) == LoadBeF32(base, r30 + 216u)) {
            StoreBe32(base, r30 + 200u, frame_token);
            rex::memory::MarkStoreCards(r30 + 200u, 4u);
            return r30 + 8u;
          }
        }
      }
      {
        GuestStackFrameGuard fg(ctx, 112u);
        ctx.r3.u64 = cur;
        ctx.r4.u64 = scene_va;
        ctx.r5.u64 = frame_token;
        __imp__sub_822F32B8(ctx, base);
      }
      return ctx.r3.u32;
    }
    const uint32_t par = LoadBe32(base, cur + 40u);
    if (par == 0u) {
      const uint32_t r11 = LoadBe32(base, scene_va + 12u);
      if (r11 != 0u) {
        return LoadBe32(base, r11 + 88u) + 760u;
      }
      const uint32_t fl = LoadBe32(base, 0x825B1BA0u);
      if ((fl & 1u) == 0u) {
        StoreBe32(base, 0x825B1BA0u, fl | 1u);
        rex::memory::MarkStoreCards(0x825B1BA0u, 4u);
      }
      return 0x825B1AE0u;
    }
    cur = par;
  }
  {
    GuestStackFrameGuard fg(ctx, 112u);
    ctx.r3.u64 = cur;
    ctx.r4.u64 = scene_va;
    ctx.r5.u64 = frame_token;
    __imp__sub_822F32B8(ctx, base);
  }
  return ctx.r3.u32;
}

[[gnu::hot]] inline void SceneObjSubmitRaw(PPCContext& ctx, uint8_t* base, uint32_t obj_va, uint32_t view_inst,
                                           uint32_t view_ctx_va, uint32_t holder_va, uint32_t item_entry_va) {
  const uint32_t fl = LoadBe32(base, obj_va + 352u);
  if ((fl & 0x40u) != 0u) return;
  const uint32_t vc0 = LoadBe32(base, view_ctx_va);
  if ((SelectPrevFrameU32(base, obj_va) & LoadBe32(base, vc0 + 40u) & 447u) == 0u) return;
  if (LoadBe32(base, obj_va + 332u) == 0u) return;

  uint32_t bucket_kind = 0u;
  if (fl & 0x400u) bucket_kind = 1u;
  if (fl & 0x800u) bucket_kind = 2u;

  const uint32_t w_va = SelectPrevFrameMat(base, obj_va + 112u);
  const uint32_t scene_va = LoadBe32(base, vc0 + 32u);
  const uint32_t light_env = ResolveLightEnvRaw(ctx, base, obj_va, scene_va, LoadBe32(base, 0x82577D18u));
  WorldViewSubmitRaw(ctx, base, LoadBe32(base, holder_va), view_inst, obj_va + 328u, w_va, bucket_kind,
                     obj_va + 360u, light_env, item_entry_va, 0u, 0u, LoadBe32(base, obj_va + 108u));
}

// ----------------------------------------------------------------------------
// 0.11.0 Core 2 Main Thread: Unscaled recursive bone world-matrix walk (sub_822516A8)
// ----------------------------------------------------------------------------
#if defined(__aarch64__)
[[gnu::hot]] static void UpdateBoneWorldSimpleRec(uint8_t* base, float32x4_t p0, float32x4_t p1, float32x4_t p2,
                                                  uint32_t node, uint32_t world_base, uint32_t local_base,
                                                  uint32_t& min_out, uint32_t& max_out) noexcept {
  alignas(16) static constexpr float kRow3[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  const float32x4_t b3 = vld1q_f32(kRow3);
  while (node != 0u) {
    const uint32_t next_sibling = LoadBe32(base, node + 56u);
    if (next_sibling) __builtin_prefetch(base + next_sibling, 0, 1);
    const uint32_t mat_off = LoadBe32(base, node + 124u) * 48u;
    const uint8_t* const loc_p = base + ((local_base + mat_off) & ~15u);
    const float32x4_t b0 = LoadBeVec4(loc_p + 0);
    const float32x4_t b1 = LoadBeVec4(loc_p + 16);
    const float32x4_t b2 = LoadBeVec4(loc_p + 32);

    float32x4_t w0 = vmulq_laneq_f32(b0, p0, 0);
    float32x4_t w1 = vmulq_laneq_f32(b0, p1, 0);
    float32x4_t w2 = vmulq_laneq_f32(b0, p2, 0);
    w0 = vfmaq_laneq_f32(w0, b1, p0, 1);
    w1 = vfmaq_laneq_f32(w1, b1, p1, 1);
    w2 = vfmaq_laneq_f32(w2, b1, p2, 1);
    w0 = vfmaq_laneq_f32(w0, b2, p0, 2);
    w1 = vfmaq_laneq_f32(w1, b2, p1, 2);
    w2 = vfmaq_laneq_f32(w2, b2, p2, 2);
    w0 = vfmaq_laneq_f32(w0, b3, p0, 3);
    w1 = vfmaq_laneq_f32(w1, b3, p1, 3);
    w2 = vfmaq_laneq_f32(w2, b3, p2, 3);

    const uint32_t out_va = world_base + mat_off;
    uint8_t* const out_p = base + out_va;
    StoreBeVec4(out_p + 0, w0);
    StoreBeVec4(out_p + 16, w1);
    StoreBeVec4(out_p + 32, w2);
    if (out_va < min_out) min_out = out_va;
    if (out_va + 48u > max_out) max_out = out_va + 48u;

    const uint32_t child = LoadBe32(base, node + 52u);
    if (child != 0u) {
      UpdateBoneWorldSimpleRec(base, w0, w1, w2, child, world_base, local_base, min_out, max_out);
    }
    node = next_sibling;
  }
}
#else
inline void UpdateBoneWorldSimpleRec(uint8_t* base, const float parent[12], uint32_t node, uint32_t world_base,
                                     uint32_t local_base, uint32_t& min_out, uint32_t& max_out) noexcept {
  while (node != 0u) {
    const uint32_t mat_off = LoadBe32(base, node + 124u) * 48u;
    float loc[12], world[12];
    LoadMat3x4Host(loc, base + ((local_base + mat_off) & ~15u));
    Mat3x4MulHost(world, parent, loc);
    const uint32_t out_va = world_base + mat_off;
    StoreMat3x4Host(base + out_va, world);
    if (out_va < min_out) min_out = out_va;
    if (out_va + 48u > max_out) max_out = out_va + 48u;

    const uint32_t child = LoadBe32(base, node + 52u);
    if (child != 0u) {
      UpdateBoneWorldSimpleRec(base, world, child, world_base, local_base, min_out, max_out);
    }
    node = LoadBe32(base, node + 56u);
  }
}
#endif

// ----------------------------------------------------------------------------
// 0.11.0 Core 2 Main Thread: KD-tree spatial collision query (sub_822708F8)
// ----------------------------------------------------------------------------
[[gnu::always_inline]] inline bool AabbOverlapHost(const uint8_t* base, uint32_t box_va, float minx, float miny,
                                                   float minz, float maxx, float maxy, float maxz) noexcept {
  const uint8_t* const b = base + box_va;
  if (LoadBeF32Ptr(b + 0) > maxx) return false;
  if (LoadBeF32Ptr(b + 16) < minx) return false;
  if (LoadBeF32Ptr(b + 4) > maxy) return false;
  if (LoadBeF32Ptr(b + 20) < miny) return false;
  if (LoadBeF32Ptr(b + 8) > maxz) return false;
  if (LoadBeF32Ptr(b + 24) < minz) return false;
  return true;
}

inline void VecPushBackU32(PPCContext& ctx, uint8_t* base, uint32_t vec_va, uint32_t val) {
  const uint32_t begin = LoadBe32(base, vec_va + 0u);
  uint32_t end = LoadBe32(base, vec_va + 4u);
  const uint32_t cap = LoadBe32(base, vec_va + 8u);
  if (end == begin + (cap << 2)) [[unlikely]] {
    GuestStackFrameGuard fg(ctx, 112u);
    const uint32_t new_cap = (cap == 0u) ? 1u : (((cap + (cap << 1)) >> 1) + 1u);
    ctx.r3.u64 = vec_va;
    ctx.r4.u64 = new_cap;
    sub_82327DC0(ctx, base);
    end = LoadBe32(base, vec_va + 4u);
  }
  StoreBe32(base, vec_va + 4u, end + 4u);
  rex::memory::MarkStoreCards(vec_va + 4u, 4u);
  if (end != 0u) {
    StoreBe32(base, end, val);
    rex::memory::MarkStoreCards(end, 4u);
  }
}

struct KdQueryCtx {
  uint32_t mgr_va;
  uint32_t qflags;
  float qmin_x, qmax_x, qmin_z, qmax_z;
  float sx, sy, sz, sr;
  uint32_t verts_va, tris_va, tri_vis_va;
  uint32_t dyn_vis_va, dyn_box_va, dyn_mat_va;
  uint32_t obj176_va, obj192_va;
};

[[gnu::hot]] static void KdTreeQueryRec(PPCContext& ctx, uint8_t* base, const KdQueryCtx& q, uint32_t node_va,
                                        float bx0, float by0, float bz0, float bx1, float by1, float bz1) {
  if (q.qmin_x > bx1 || q.qmax_x < bx0 || q.qmin_z > bz1 || q.qmax_z < bz0) return;

  const uint32_t split_axis = LoadBe32(base, node_va + 0u) & 3u;
  const uint32_t lists_va = node_va + ((split_axis == 0u) ? 4u : 16u);

  if (q.qflags & 1u) {
    const uint32_t cnt = LoadBe32(base, lists_va + 0u);
    if (cnt != 0u) {
      const uint32_t arr = LoadBe32(base, lists_va + 4u);
      for (uint32_t i = 0u; i < cnt; ++i) {
        const uint32_t tri_idx = LoadBe32(base, arr + i * 4u);
        const uint32_t t = q.tris_va + (tri_idx << 5);
        const uint8_t* const v0 = base + q.verts_va + (LoadBe32(base, t + 0u) << 4);
        const uint8_t* const v1 = base + q.verts_va + (LoadBe32(base, t + 4u) << 4);
        const uint8_t* const v2 = base + q.verts_va + (LoadBe32(base, t + 8u) << 4);
        const float x0 = LoadBeF32Ptr(v0 + 0);
        if (!(x0 > q.qmin_x || LoadBeF32Ptr(v1 + 0) > q.qmin_x || LoadBeF32Ptr(v2 + 0) > q.qmin_x)) continue;
        if (!(x0 < q.qmax_x || LoadBeF32Ptr(v1 + 0) < q.qmax_x || LoadBeF32Ptr(v2 + 0) < q.qmax_x)) continue;
        const float z0 = LoadBeF32Ptr(v0 + 8);
        if (!(z0 > q.qmin_z || LoadBeF32Ptr(v1 + 8) > q.qmin_z || LoadBeF32Ptr(v2 + 8) > q.qmin_z)) continue;
        if (!(z0 < q.qmax_z || LoadBeF32Ptr(v1 + 8) < q.qmax_z || LoadBeF32Ptr(v2 + 8) < q.qmax_z)) continue;
        if ((base[q.tri_vis_va + tri_idx] & 0x80u) != 0u) continue;
        VecPushBackU32(ctx, base, q.mgr_va + 2320u, tri_idx);
        base[q.tri_vis_va + tri_idx] |= 0x80u;
        rex::memory::MarkStoreCards(q.tri_vis_va + tri_idx, 1u);
      }
    }
  }

  if (q.qflags & 4u) {
    const uint32_t cnt = LoadBe32(base, lists_va + 8u);
    if (cnt != 0u) {
      const uint32_t arr = LoadBe32(base, lists_va + 12u);
      for (uint32_t i = 0u; i < cnt; ++i) {
        const uint32_t idx = LoadBe32(base, arr + i * 4u);
        const uint8_t* const m = base + q.dyn_mat_va + idx * 48u;
        const float cx = std::fmaf(LoadBeF32Ptr(m + 0), q.sx,
                                   std::fmaf(LoadBeF32Ptr(m + 4), q.sy, LoadBeF32Ptr(m + 8) * q.sz)) +
                         LoadBeF32Ptr(m + 12);
        const float cy = std::fmaf(LoadBeF32Ptr(m + 24), q.sz,
                                   std::fmaf(LoadBeF32Ptr(m + 16), q.sx, LoadBeF32Ptr(m + 20) * q.sy)) +
                         LoadBeF32Ptr(m + 28);
        const float cz = std::fmaf(LoadBeF32Ptr(m + 40), q.sz,
                                   std::fmaf(LoadBeF32Ptr(m + 32), q.sx, LoadBeF32Ptr(m + 36) * q.sy)) +
                         LoadBeF32Ptr(m + 44);
        if (!AabbOverlapHost(base, q.dyn_box_va + (idx << 5), cx - q.sr, cy - q.sr, cz - q.sr, cx + q.sr, cy + q.sr,
                             cz + q.sr)) {
          continue;
        }
        if ((base[q.dyn_vis_va + idx] & 0x80u) != 0u) continue;
        VecPushBackU32(ctx, base, q.mgr_va + 2336u, idx);
        base[q.dyn_vis_va + idx] |= 0x80u;
        rex::memory::MarkStoreCards(q.dyn_vis_va + idx, 1u);
      }
    }
  }

  if (q.qflags & 2u) {
    const uint32_t cnt16 = LoadBe32(base, lists_va + 16u);
    if (cnt16 != 0u) {
      const uint32_t arr = LoadBe32(base, lists_va + 20u);
      for (uint32_t i = 0u; i < cnt16; ++i) {
        const uint32_t idx = LoadBe32(base, arr + i * 4u);
        const uint32_t ent = q.obj176_va + idx * 176u;
        const uint8_t* const m = base + ent;
        const float cx = std::fmaf(LoadBeF32Ptr(m + 0), q.sx,
                                   std::fmaf(LoadBeF32Ptr(m + 4), q.sy, LoadBeF32Ptr(m + 8) * q.sz)) +
                         LoadBeF32Ptr(m + 12);
        const float cy = std::fmaf(LoadBeF32Ptr(m + 24), q.sz,
                                   std::fmaf(LoadBeF32Ptr(m + 16), q.sx, LoadBeF32Ptr(m + 20) * q.sy)) +
                         LoadBeF32Ptr(m + 28);
        const float cz = std::fmaf(LoadBeF32Ptr(m + 40), q.sz,
                                   std::fmaf(LoadBeF32Ptr(m + 32), q.sx, LoadBeF32Ptr(m + 36) * q.sy)) +
                         LoadBeF32Ptr(m + 44);
        if (!AabbOverlapHost(base, ent + 48u, cx - q.sr, cy - q.sr, cz - q.sr, cx + q.sr, cy + q.sr, cz + q.sr)) {
          continue;
        }
        if ((base[ent + 156u] & 0x80u) != 0u) continue;
        VecPushBackU32(ctx, base, q.mgr_va + 2352u, idx);
        base[ent + 156u] |= 0x80u;
        rex::memory::MarkStoreCards(ent + 156u, 1u);
      }
    }

    const uint32_t cnt24 = LoadBe32(base, lists_va + 24u);
    if (cnt24 != 0u) {
      const uint32_t arr = LoadBe32(base, lists_va + 28u);
      for (uint32_t i = 0u; i < cnt24; ++i) {
        const uint32_t idx = LoadBe32(base, arr + i * 4u);
        const uint32_t ent = q.obj192_va + idx * 192u;
        const uint8_t* const m = base + ent;
        const float cx = std::fmaf(LoadBeF32Ptr(m + 0), q.sx,
                                   std::fmaf(LoadBeF32Ptr(m + 4), q.sy, LoadBeF32Ptr(m + 8) * q.sz)) +
                         LoadBeF32Ptr(m + 12);
        const float cy = std::fmaf(LoadBeF32Ptr(m + 24), q.sz,
                                   std::fmaf(LoadBeF32Ptr(m + 16), q.sx, LoadBeF32Ptr(m + 20) * q.sy)) +
                         LoadBeF32Ptr(m + 28);
        const float cz = std::fmaf(LoadBeF32Ptr(m + 40), q.sz,
                                   std::fmaf(LoadBeF32Ptr(m + 32), q.sx, LoadBeF32Ptr(m + 36) * q.sy)) +
                         LoadBeF32Ptr(m + 44);
        if (!AabbOverlapHost(base, ent + 152u, cx - q.sr, cy - q.sr, cz - q.sr, cx + q.sr, cy + q.sr, cz + q.sr)) {
          continue;
        }
        if ((base[ent + 184u] & 0x80u) != 0u) continue;
        VecPushBackU32(ctx, base, q.mgr_va + 2368u, idx);
        base[ent + 184u] |= 0x80u;
        rex::memory::MarkStoreCards(ent + 184u, 1u);
      }
    }
  }

  if (split_axis != 0u) {
    const float sv = LoadBeF32(base, node_va + 12u);
    const uint32_t left_node = LoadBe32(base, node_va + 4u);
    const uint32_t right_node = LoadBe32(base, node_va + 8u);
    if (split_axis == 1u) {
      KdTreeQueryRec(ctx, base, q, left_node, bx0, by0, bz0, sv, by1, bz1);
      KdTreeQueryRec(ctx, base, q, right_node, sv, by0, bz0, bx1, by1, bz1);
    } else if (split_axis == 2u) {
      KdTreeQueryRec(ctx, base, q, left_node, bx0, by0, bz0, bx1, sv, bz1);
      KdTreeQueryRec(ctx, base, q, right_node, bx0, sv, bz0, bx1, by1, bz1);
    } else {
      KdTreeQueryRec(ctx, base, q, left_node, bx0, by0, bz0, bx1, by1, sv);
      KdTreeQueryRec(ctx, base, q, right_node, bx0, by0, sv, bx1, by1, bz1);
    }
  }
}

inline void RunX3DAudioPan(PPCContext& ctx, uint8_t* base, uint32_t inst_va, uint32_t listener_va, uint32_t emitter_va,
                           uint32_t flags, uint32_t dsp_va) {
  const float fx = LoadBeF32(base, listener_va + 0u);
  const float fy = LoadBeF32(base, listener_va + 4u);
  const float fz = LoadBeF32(base, listener_va + 8u);
  const float tx = LoadBeF32(base, listener_va + 12u);
  const float ty = LoadBeF32(base, listener_va + 16u);
  const float tz = LoadBeF32(base, listener_va + 20u);

  const float sx = std::fmaf(ty, fz, -(tz * fy));
  const float sy = std::fmaf(tz, fx, -(tx * fz));
  const float sz = std::fmaf(tx, fy, -(ty * fx));

  const uint32_t ch_count = LoadBe32(base, emitter_va + 52u);
  if (ch_count == 0u) return;

  float rvx = 0.0f, rvy = 0.0f, rvz = 0.0f;
  if (ch_count > 1u) {
    const float rad = LoadBeF32(base, emitter_va + 56u);
    rvx = LoadBeF32(base, emitter_va + 4u) * rad;
    rvy = LoadBeF32(base, emitter_va + 8u) * rad;
    rvz = LoadBeF32(base, emitter_va + 12u) * rad;
  }

  const float kTwoPi = std::bit_cast<float>(0x40C90FDBu);
  const float kNegEps = std::bit_cast<float>(0xB4000000u);
  const float kPosEps = std::bit_cast<float>(0x34000000u);
  const float lpos_x = LoadBeF32(base, listener_va + 24u);
  const float lpos_y = LoadBeF32(base, listener_va + 28u);
  const float lpos_z = LoadBeF32(base, listener_va + 32u);

  for (uint32_t ch = 0u; ch < ch_count; ++ch) {
    float px, py, pz;
    if (ch_count > 1u) {
      const float az = LoadBeF32(base, LoadBe32(base, emitter_va + 60u) + ch * 4u);
      if (az == kTwoPi) {
        const uint32_t mat_va = LoadBe32(base, dsp_va + 0u);
        const uint32_t src_ch = LoadBe32(base, dsp_va + 8u);
        const uint32_t dst_ch = LoadBe32(base, dsp_va + 12u);
        const float gain = LoadBeF32(base, mat_va + ch * 4u);
        for (uint32_t d = 0u; d < dst_ch; ++d) {
          StoreBeF32(base, mat_va + (d * src_ch + ch) * 4u, 0.0f);
        }
        const int32_t lfe_idx = static_cast<int32_t>(LoadBe32(base, inst_va + 8u));
        if (lfe_idx != -1) {
          StoreBeF32(base, mat_va + (static_cast<uint32_t>(lfe_idx) * src_ch + ch) * 4u, gain);
        }
        if (dst_ch != 0u) rex::memory::MarkStoreCards(mat_va, dst_ch * src_ch * 4u);
        continue;
      }
      const float c = static_cast<float>(std::cos(static_cast<double>(az)));
      const float s = static_cast<float>(std::sin(static_cast<double>(az)));
      const float omc = 1.0f - c;
      const float ax = LoadBeF32(base, emitter_va + 16u);
      const float ay = LoadBeF32(base, emitter_va + 20u);
      const float az_v = LoadBeF32(base, emitter_va + 24u);
      const float ex = LoadBeF32(base, emitter_va + 28u);
      const float ey = LoadBeF32(base, emitter_va + 32u);
      const float ez = LoadBeF32(base, emitter_va + 36u);

      const float xy_omc = (ay * ax) * omc;
      const float yz_omc = (ay * az_v) * omc;
      const float xz_omc = (ax * az_v) * omc;
      const float m00 = std::fmaf(ax * ax, omc, c);
      const float m11 = std::fmaf(ay * ay, omc, c);
      const float m22 = std::fmaf(az_v * az_v, omc, c);
      const float sx_s = ax * s, sy_s = ay * s, sz_s = az_v * s;
      const float m01 = xy_omc - sz_s, m10 = sz_s + xy_omc;
      const float m12 = yz_omc - sx_s, m21 = sx_s + yz_omc;
      const float m02 = sy_s + xz_omc, m20 = xz_omc - sy_s;

      px = std::fmaf(m02, rvz, std::fmaf(m00, rvx, m01 * rvy)) + ex;
      py = std::fmaf(m10, rvx, std::fmaf(m11, rvy, m12 * rvz)) + ey;
      pz = std::fmaf(m20, rvx, std::fmaf(m22, rvz, m21 * rvy)) + ez;
    } else {
      px = LoadBeF32(base, emitter_va + 28u);
      py = LoadBeF32(base, emitter_va + 32u);
      pz = LoadBeF32(base, emitter_va + 36u);
    }

    const float dx = px - lpos_x;
    const float dy = py - lpos_y;
    const float dz = pz - lpos_z;
    const float proj_side = std::fmaf(dx, sx, std::fmaf(dz, sz, dy * sy));
    const float proj_front = std::fmaf(fx, dx, std::fmaf(fz, dz, fy * dy));

    if (!(proj_side > kPosEps) && !(proj_front > kPosEps) && !(proj_side < kNegEps) && !(proj_front < kNegEps)) {
      const int32_t lfe_idx = static_cast<int32_t>(LoadBe32(base, inst_va + 8u));
      const uint32_t dst_ch = LoadBe32(base, dsp_va + 12u);
      const uint32_t div_cnt = (lfe_idx == -1) ? dst_ch : (dst_ch - 1u);
      const uint32_t mat_va = LoadBe32(base, dsp_va + 0u);
      const uint32_t src_ch = LoadBe32(base, dsp_va + 8u);
      const float gain = LoadBeF32(base, mat_va + ch * 4u) / static_cast<float>(static_cast<double>(div_cnt));
      for (uint32_t d = 0u; d < dst_ch; ++d) {
        const bool zero_out = (static_cast<int32_t>(d) == lfe_idx) || ((flags & 0x10000u) != 0u && d == 2u);
        StoreBeF32(base, mat_va + (d * src_ch + ch) * 4u, zero_out ? 0.0f : gain);
      }
      if (dst_ch != 0u) rex::memory::MarkStoreCards(mat_va, dst_ch * src_ch * 4u);
    } else {
      GuestStackFrameGuard fg(ctx, 112u);
      const float angle = static_cast<float>(std::atan2(static_cast<double>(proj_side), static_cast<double>(proj_front)));
      ctx.r3.u64 = inst_va;
      ctx.r5.u64 = flags;
      ctx.r6.u64 = dsp_va;
      ctx.r7.u64 = ch;
      ctx.f1.f64 = static_cast<double>(angle);
      sub_823C7EB0(ctx, base);
    }
  }
}

}  // namespace

REX_HOOK_RAW(sub_8233A250) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32)) [[likely]] {
    ctx.r3.u64 = RefRelease(ctx, base, ctx.r3.u32);
    return;
  }
  __imp__sub_8233A250(ctx, base);
}

REX_HOOK_RAW(sub_820F0C50) {
  const uint32_t mesh_va = ctx.r3.u32;
  const uint32_t sm_i = ctx.r4.u32;
  const uint32_t pos_va = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(mesh_va) || !IsValidGuestPtr(pos_va)) {
    __imp__sub_820F0C50(ctx, base);
    return;
  }
  const float x = LoadBeF32(base, pos_va + 0u);
  const float y = LoadBeF32(base, pos_va + 4u);
  const float z = LoadBeF32(base, pos_va + 8u);
  const float min_ratio = static_cast<float>(ctx.f1.f64);
  const uint32_t res = TestSubmeshDirVisHost(base, mesh_va, sm_i, x, y, z, min_ratio);
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_820F0C50(ref_ctx, base);
    NoteVerify("sub_820F0C50", res == ref_ctx.r3.u32, res, ref_ctx.r3.u32);
  }
#endif
  ctx.r3.u64 = res;
}

REX_HOOK_RAW(sub_822BDB70) {
  const uint32_t r30 = ctx.r4.u32;
  const uint32_t r29 = ctx.r5.u32;
  const uint32_t r31 = ctx.r6.u32;
  const uint32_t bucket_kind = ctx.r7.u32;
  const uint32_t p7 = ctx.r8.u32;
  const uint32_t p8 = ctx.r9.u32;
  const uint32_t view_ctx = ctx.r10.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(r30) || !IsValidGuestPtr(r29) || !IsValidGuestPtr(r31) ||
      !IsValidGuestPtr(view_ctx)) {
    __imp__sub_822BDB70(ctx, base);
    return;
  }
  const uint32_t caller_sp = ctx.r1.u32;
  const uint32_t arg_nrm = LoadBe32(base, caller_sp + 84u);
  const uint32_t arg_sc = LoadBe32(base, caller_sp + 92u);
  const uint32_t arg_212 = LoadBe32(base, caller_sp + 100u);
  WorldViewSubmitRaw(ctx, base, ctx.r3.u32, r30, r29, r31, bucket_kind, p7, p8, view_ctx, arg_nrm, arg_sc, arg_212);
}

REX_HOOK_RAW(sub_82313ED8) {
  const uint32_t obj_va = ctx.r3.u32;
  const uint32_t view_ctx_va = ctx.r4.u32;
  const uint32_t frustum_va = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(obj_va) || !IsValidGuestPtr(view_ctx_va) || !IsValidGuestPtr(frustum_va)) {
    __imp__sub_82313ED8(ctx, base);
    return;
  }
  const uint32_t res = SceneObjVisTestRaw(base, obj_va, view_ctx_va, frustum_va);
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_82313ED8(ref_ctx, base);
    NoteVerify("sub_82313ED8", res == ref_ctx.r3.u32, res, ref_ctx.r3.u32);
  }
#endif
  ctx.r3.u64 = res;
}

REX_HOOK_RAW(sub_822F32B8) {
  const uint32_t obj_va = ctx.r3.u32;
  const uint32_t scene_va = ctx.r4.u32;
  const uint32_t frame_token = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(obj_va) || !IsValidGuestPtr(scene_va)) {
    __imp__sub_822F32B8(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  const bool do_verify = NativesVerifyOn();
  std::unique_lock<std::mutex> vlk(g_verify_xaudio_mu, std::defer_lock);
  PPCContext ref_ctx{};
  if (do_verify) {
    vlk.lock();
    ref_ctx = ctx;
  }
#endif
  const uint32_t res = ResolveLightEnvRaw(ctx, base, obj_va, scene_va, frame_token);
#if !REX_PLATFORM_SWITCH
  if (do_verify) {
    __imp__sub_822F32B8(ref_ctx, base);
    NoteVerify("sub_822F32B8", res == ref_ctx.r3.u32, res, ref_ctx.r3.u32);
  }
#endif
  ctx.r3.u64 = res;
}

REX_HOOK_RAW(sub_82313DF8) {
  const uint32_t obj_va = ctx.r3.u32;
  const uint32_t view_inst = ctx.r4.u32;
  const uint32_t view_ctx_va = ctx.r5.u32;
  const uint32_t holder_va = ctx.r6.u32;
  const uint32_t item_entry_va = ctx.r7.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(obj_va) || !IsValidGuestPtr(view_inst) ||
      !IsValidGuestPtr(view_ctx_va) || !IsValidGuestPtr(holder_va)) {
    __imp__sub_82313DF8(ctx, base);
    return;
  }
  SceneObjSubmitRaw(ctx, base, obj_va, view_inst, view_ctx_va, holder_va, item_entry_va);
}

REX_HOOK_RAW(sub_822F05B8) {
  const uint32_t list_va = ctx.r3.u32;
  const uint32_t view_inst = ctx.r4.u32;
  const uint32_t view_ctx_va = ctx.r5.u32;
  const uint32_t holder_va = ctx.r6.u32;
  const uint32_t frustum_va = ctx.r7.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(list_va) || !IsValidGuestPtr(view_inst) ||
      !IsValidGuestPtr(view_ctx_va) || !IsValidGuestPtr(holder_va) || !IsValidGuestPtr(frustum_va)) {
    __imp__sub_822F05B8(ctx, base);
    return;
  }
  uint32_t it = LoadBe32(base, list_va + 8u);
  uint32_t end = LoadBe32(base, list_va + 12u);
  while (it != end) {
    const uint32_t obj_va = LoadBe32(base, it + 4u);
    if (SceneObjVisTestRaw(base, obj_va, view_ctx_va, frustum_va) != 0u) {
      SceneObjSubmitRaw(ctx, base, obj_va, view_inst, view_ctx_va, holder_va, it);
    }
    it += 8u;
    end = LoadBe32(base, list_va + 12u);
  }
}

REX_HOOK_RAW(sub_822516A8) {
  const uint32_t parent_va = ctx.r3.u32;
  const uint32_t node_va = ctx.r4.u32;
  const uint32_t world_base = ctx.r5.u32;
  const uint32_t local_base = ctx.r6.u32;
  if (node_va == 0u) return;
  if (!NativesEnabled() || !IsValidGuestPtr(parent_va) || !IsValidGuestPtr(node_va) ||
      !IsValidGuestPtr(world_base) || !IsValidGuestPtr(local_base) || ((parent_va | local_base) & 15u) != 0u) {
    __imp__sub_822516A8(ctx, base);
    return;
  }
  ctx.fpscr.enableFlushMode();
  uint32_t min_out = 0xFFFFFFFFu, max_out = 0u;
#if defined(__aarch64__)
  const float32x4_t p0 = LoadBeVec4(base + parent_va + 0);
  const float32x4_t p1 = LoadBeVec4(base + parent_va + 16);
  const float32x4_t p2 = LoadBeVec4(base + parent_va + 32);
  UpdateBoneWorldSimpleRec(base, p0, p1, p2, node_va, world_base, local_base, min_out, max_out);
#else
  float parent[12];
  LoadMat3x4Host(parent, base + parent_va);
  UpdateBoneWorldSimpleRec(base, parent, node_va, world_base, local_base, min_out, max_out);
#endif
  if (max_out > min_out) {
    rex::memory::MarkStoreCards(min_out, max_out - min_out);
  }
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn() && max_out > min_out && (max_out - min_out) <= 16384u &&
      (parent_va + 48u <= min_out || parent_va >= max_out)) {
    const uint32_t len = max_out - min_out;
    uint8_t got[16384];
    std::memcpy(got, base + min_out, len);
    PPCContext ref_ctx = ctx;
    __imp__sub_822516A8(ref_ctx, base);
    bool ok = true;
    uint32_t ga = 0, rb = 0;
    for (uint32_t off = 0; off < len; off += 4u) {
      const uint32_t g = LoadBe32Ptr(got + off);
      const uint32_t r = LoadBe32(base, min_out + off);
      if (g != r) {
        const float gf = std::bit_cast<float>(g), rf = std::bit_cast<float>(r);
        if (!(std::fabs(gf - rf) <= 1e-4f)) {
          ok = false;
          ga = g;
          rb = r;
          break;
        }
      }
    }
    NoteVerify("sub_822516A8", ok, ga, rb);
    std::memcpy(base + min_out, got, len);
  }
#endif
}

REX_HOOK_RAW(sub_823A37B0) {
  const uint32_t eff_va = ctx.r3.u32;
  const uint32_t param_va = ctx.r4.u32;
  const uint32_t imm_flag = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(eff_va) || !IsValidGuestPtr(param_va)) {
    __imp__sub_823A37B0(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  const bool do_verify = NativesVerifyOn();
  std::unique_lock<std::mutex> vlk(g_verify_xaudio_mu, std::defer_lock);
  PPCContext ref_ctx{};
  if (do_verify) {
    vlk.lock();
    ref_ctx = ctx;
  }
#endif
  const uint32_t n = base[param_va + 0u];
  uint32_t ret = 0u;
  {
    XAudioSpinlockGuard lock(ctx, base);
    if (n != 0u) {
      const uint32_t src_arr = LoadBe32(base, param_va + 4u);
      const uint32_t max_entries = base[eff_va + 16u];
      const uint32_t dst_entries = LoadBe32(base, eff_va + 20u);
      const bool imm = (imm_flag & 0xFFu) != 0u;
      uint32_t min_dst = 0xFFFFFFFFu, max_dst = 0u;
      for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t idx = base[src_arr + i * 8u];
        if (idx >= max_entries) [[unlikely]] {
          ret = 0x80070057u;
          break;
        }
        const uint32_t raw_bits = rex::ppc::QuietSingleBits(LoadBe32(base, src_arr + i * 8u + 4u));
        const uint32_t dst = dst_entries + idx * 12u;
        StoreBe32(base, dst + 8u, raw_bits);
        if (imm) StoreBe32(base, dst + 4u, raw_bits);
        if (dst + 4u < min_dst) min_dst = dst + 4u;
        if (dst + 12u > max_dst) max_dst = dst + 12u;
      }
      if (max_dst > min_dst) rex::memory::MarkStoreCards(min_dst, max_dst - min_dst);
    }
  }
#if !REX_PLATFORM_SWITCH
  if (do_verify && n != 0u && ret == 0u) {
    const uint32_t max_entries = base[eff_va + 16u];
    const uint32_t dst_entries = LoadBe32(base, eff_va + 20u);
    if (max_entries <= 64u) {
      uint8_t got[64 * 12];
      std::memcpy(got, base + dst_entries, max_entries * 12u);
      __imp__sub_823A37B0(ref_ctx, base);
      const bool ok = (ref_ctx.r3.u32 == 0u) && (std::memcmp(got, base + dst_entries, max_entries * 12u) == 0);
      NoteVerify("sub_823A37B0", ok, ret, ref_ctx.r3.u32);
    }
  }
#endif
  ctx.r3.u64 = ret;
}

REX_HOOK_RAW(sub_823C85A8) {
  const uint32_t inst_va = ctx.r3.u32;
  const uint32_t listener_va = ctx.r4.u32;
  const uint32_t emitter_va = ctx.r5.u32;
  const uint32_t flags = ctx.r6.u32;
  const uint32_t dsp_va = ctx.r7.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(inst_va) || !IsValidGuestPtr(listener_va) ||
      !IsValidGuestPtr(emitter_va) || !IsValidGuestPtr(dsp_va)) {
    __imp__sub_823C85A8(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    const uint32_t mat_va = LoadBe32(base, dsp_va + 0u);
    const uint32_t src_ch = LoadBe32(base, dsp_va + 8u);
    const uint32_t dst_ch = LoadBe32(base, dsp_va + 12u);
    const uint32_t n_floats = src_ch * dst_ch;
    if (IsValidGuestPtr(mat_va) && n_floats > 0u && n_floats <= 64u) {
      PPCContext ref_ctx = ctx;
      uint8_t saved[256], got[256];
      std::memcpy(saved, base + mat_va, n_floats * 4u);
      RunX3DAudioPan(ctx, base, inst_va, listener_va, emitter_va, flags, dsp_va);
      std::memcpy(got, base + mat_va, n_floats * 4u);
      std::memcpy(base + mat_va, saved, n_floats * 4u);
      __imp__sub_823C85A8(ref_ctx, base);
      bool ok = true;
      uint32_t ga = 0, rb = 0;
      for (uint32_t i = 0u; i < n_floats; ++i) {
        const float gf = LoadBeF32Ptr(got + i * 4u);
        const float rf = LoadBeF32(base, mat_va + i * 4u);
        if (std::fabs(gf - rf) > 1e-4f && !(std::isnan(gf) && std::isnan(rf))) {
          ok = false;
          ga = std::bit_cast<uint32_t>(gf);
          rb = std::bit_cast<uint32_t>(rf);
          break;
        }
      }
      NoteVerify("sub_823C85A8", ok, ga, rb);
      std::memcpy(base + mat_va, got, n_floats * 4u);
      return;
    }
  }
#endif
  RunX3DAudioPan(ctx, base, inst_va, listener_va, emitter_va, flags, dsp_va);
}

REX_HOOK_RAW(sub_822708F8) {
  const uint32_t mgr_va = ctx.r3.u32;
  const uint32_t state_va = ctx.r4.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(mgr_va) || !IsValidGuestPtr(state_va)) {
    __imp__sub_822708F8(ctx, base);
    return;
  }
  const uint32_t node_va = LoadBe32(base, state_va + 4u);
  if (!IsValidGuestPtr(node_va)) {
    __imp__sub_822708F8(ctx, base);
    return;
  }
  const KdQueryCtx q{
      mgr_va,
      LoadBe32(base, mgr_va + 2896u),
      LoadBeF32(base, mgr_va + 2864u),
      LoadBeF32(base, mgr_va + 2880u),
      LoadBeF32(base, mgr_va + 2872u),
      LoadBeF32(base, mgr_va + 2888u),
      LoadBeF32(base, mgr_va + 2832u),
      LoadBeF32(base, mgr_va + 2836u),
      LoadBeF32(base, mgr_va + 2840u),
      LoadBeF32(base, mgr_va + 2848u),
      LoadBe32(base, mgr_va + 56u),
      LoadBe32(base, mgr_va + 64u),
      LoadBe32(base, mgr_va + 68u),
      LoadBe32(base, mgr_va + 80u),
      LoadBe32(base, mgr_va + 84u),
      LoadBe32(base, mgr_va + 88u),
      LoadBe32(base, mgr_va + 96u),
      LoadBe32(base, mgr_va + 104u),
  };
  const float bx0 = LoadBeF32(base, state_va + 12u);
  const float by0 = LoadBeF32(base, state_va + 16u);
  const float bz0 = LoadBeF32(base, state_va + 20u);
  const float bx1 = LoadBeF32(base, state_va + 28u);
  const float by1 = LoadBeF32(base, state_va + 32u);
  const float bz1 = LoadBeF32(base, state_va + 36u);

#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    static constexpr uint32_t kVecOffs[4] = {2320u, 2336u, 2352u, 2368u};
    uint32_t old_cnt[4];
    for (int k = 0; k < 4; ++k) {
      const uint32_t b = LoadBe32(base, mgr_va + kVecOffs[k] + 0u);
      const uint32_t e = LoadBe32(base, mgr_va + kVecOffs[k] + 4u);
      old_cnt[k] = (e >= b) ? ((e - b) >> 2) : 0u;
    }
    KdTreeQueryRec(ctx, base, q, node_va, bx0, by0, bz0, bx1, by1, bz1);
    std::vector<uint32_t> got[4];
    for (int k = 0; k < 4; ++k) {
      const uint32_t b = LoadBe32(base, mgr_va + kVecOffs[k] + 0u);
      const uint32_t e = LoadBe32(base, mgr_va + kVecOffs[k] + 4u);
      const uint32_t nc = (e >= b) ? ((e - b) >> 2) : 0u;
      if (nc > old_cnt[k]) {
        got[k].resize(nc - old_cnt[k]);
        for (uint32_t i = old_cnt[k]; i < nc; ++i) {
          const uint32_t idx = LoadBe32(base, b + i * 4u);
          got[k][i - old_cnt[k]] = idx;
          if (k == 0) base[q.tri_vis_va + idx] &= ~0x80u;
          else if (k == 1) base[q.dyn_vis_va + idx] &= ~0x80u;
          else if (k == 2) base[q.obj176_va + idx * 176u + 156u] &= ~0x80u;
          else base[q.obj192_va + idx * 192u + 184u] &= ~0x80u;
        }
        StoreBe32(base, mgr_va + kVecOffs[k] + 4u, b + old_cnt[k] * 4u);
      }
    }
    __imp__sub_822708F8(ref_ctx, base);
    bool ok = true;
    uint32_t ga = 0, rb = 0;
    for (int k = 0; k < 4 && ok; ++k) {
      const uint32_t b = LoadBe32(base, mgr_va + kVecOffs[k] + 0u);
      const uint32_t e = LoadBe32(base, mgr_va + kVecOffs[k] + 4u);
      const uint32_t rc = (e >= b) ? ((e - b) >> 2) : 0u;
      if (rc - old_cnt[k] != got[k].size()) {
        ok = false;
        ga = static_cast<uint32_t>(got[k].size());
        rb = rc - old_cnt[k];
        break;
      }
      for (size_t i = 0; i < got[k].size(); ++i) {
        const uint32_t rv = LoadBe32(base, b + (old_cnt[k] + static_cast<uint32_t>(i)) * 4u);
        if (got[k][i] != rv) {
          ok = false;
          ga = got[k][i];
          rb = rv;
          break;
        }
      }
    }
    NoteVerify("sub_822708F8", ok, ga, rb);
    return;
  }
#endif
  KdTreeQueryRec(ctx, base, q, node_va, bx0, by0, bz0, bx1, by1, bz1);
}

REX_HOOK_RAW(sub_822BC718) {
  const uint32_t r31 = ctx.r3.u32;
  const uint32_t r24 = ctx.r4.u32;
  const uint32_t r29_in = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(r31) || !IsValidGuestPtr(r29_in)) {
    __imp__sub_822BC718(ctx, base);
    return;
  }

  const uint32_t r25 = LoadBe32(base, r31 + 156u) + r24 * 416u + 400u;
  const uint32_t b_idx0 = LoadBe32(base, r31 + 128u);
  const uint32_t b_ptr0 = r31 + b_idx0 * 44u + 40u;
  const uint32_t r30 = r25 + 32u;
  StoreBe32(base, r31 + 144u, r25 + 208u);
  StoreBe32(base, r31 + 148u, r30);
  StoreBe32(base, r25 + 400u, b_ptr0);
  StoreBe32(base, r25 + 404u, r31);
  rex::memory::MarkStoreCards(r31 + 144u, 8u);
  rex::memory::MarkStoreCards(r25 + 400u, 8u);

  ctx.r3.u64 = r31 + 164u;
  ctx.r4.u64 = r30;
  __imp__sub_822BCD98(ctx, base);

  {
    const uint32_t bi = LoadBe32(base, r31 + 128u);
    const uint32_t ev_holder = LoadBe32(base, r31 + bi * 44u + 80u);
    ctx.r3.u64 = LoadBe32(base, ev_holder);
    ctx.r4.u64 = 0xFFFFFFFFull;
    __imp__sub_823DA900(ctx, base);
  }
  std::atomic_thread_fence(std::memory_order_seq_cst);

  if (LoadBe32(base, 0x82577D74u) != 0u) [[unlikely]] {
    ctx.r3.u64 = 0x8202BF10u - 64u;
    ctx.r4.u64 = r24;
    ctx.r5.u64 = LoadBe32(base, r31 + 128u);
    sub_82187570(ctx, base);
  }

  {
    GuestStackFrameGuard fg(ctx, 160u);
    const uint32_t ref_slot = fg.sp() + 112u;
    uint32_t ref_obj = LoadBe32(base, r29_in);
    if (ref_obj != 0u) {
      ctx.r3.u64 = ref_obj;
      sub_8233A180(ctx, base);
      if (ctx.r3.u32 == 0u) ref_obj = 0u;
    }
    StoreBe32(base, ref_slot, ref_obj);
    const uint32_t scene = LoadBe32(base, LoadBe32(base, r25) + 32u);
    const uint32_t fn108 = LoadBe32(base, LoadBe32(base, scene) + 108u);
    ctx.r3.u64 = scene;
    ctx.r4.u64 = r31;
    ctx.r5.u64 = r25;
    ctx.r6.u64 = ref_slot;
    ctx.r7.u64 = r30;
    if (fn108 == 0x82304830u) [[likely]] sub_82304830(ctx, base);
    else CallGuestIndirect(ctx, base, fn108);
    if (const uint32_t rel = LoadBe32(base, ref_slot); rel != 0u) {
      RefRelease(ctx, base, rel);
      StoreBe32(base, ref_slot, 0u);
    }
  }

  const bool do_cull = (LoadBe32(base, LoadBe32(base, r25) + 40u) & 0x8000u) != 0u;
  const uint32_t b_base = r31 + LoadBe32(base, r31 + 128u) * 44u;
  const uint32_t frustum_va = LoadBe32(base, r31 + 148u);

  // Bucket 3 (extra / no sort): count +72, arr +52
  if (const uint32_t cnt = LoadBe32(base, b_base + 72u); cnt != 0u && do_cull) {
    CullBucketItems(ctx, base, frustum_va, LoadBe32(base, b_base + 52u), cnt);
  }

  // Bucket 0 (opaque): count +60, arr +40 -> sort ascending (sub_822BE1F8)
  if (const uint32_t cnt = LoadBe32(base, b_base + 60u); cnt != 0u) {
    const uint32_t arr = LoadBe32(base, b_base + 40u);
    if (do_cull) CullBucketItems(ctx, base, frustum_va, arr, cnt);
    ctx.r3.u64 = arr;
    ctx.r4.u64 = arr + cnt * 240u;
    sub_822BE1F8(ctx, base);
  }

  // Bucket 1 (alpha-test): count +64, arr +44 -> sort ascending (sub_822BE1F8)
  if (const uint32_t cnt = LoadBe32(base, b_base + 64u); cnt != 0u) {
    const uint32_t arr = LoadBe32(base, b_base + 44u);
    if (do_cull) CullBucketItems(ctx, base, frustum_va, arr, cnt);
    ctx.r3.u64 = arr;
    ctx.r4.u64 = arr + cnt * 240u;
    sub_822BE1F8(ctx, base);
  }

  // Bucket 2 (transparent): count +68, arr +48 -> sort back-to-front (sub_822BE2E8)
  if (const uint32_t cnt = LoadBe32(base, b_base + 68u); cnt != 0u) {
    const uint32_t arr = LoadBe32(base, b_base + 48u);
    if (do_cull) CullBucketItems(ctx, base, frustum_va, arr, cnt);
    ctx.r3.u64 = arr;
    ctx.r4.u64 = arr + cnt * 240u;
    sub_822BE2E8(ctx, base);
  }

  StoreBe32(base, r31 + 144u, 0u);
  rex::memory::MarkStoreCards(r31 + 144u, 4u);
  if (LoadBe32(base, 0x82577D74u) != 0u) [[unlikely]] {
    ctx.r3.u64 = 0x8202BF10u;
    ctx.r4.u64 = r24;
    ctx.r5.u64 = LoadBe32(base, r31 + 128u);
    sub_82187570(ctx, base);
  }
  const uint32_t next_bi = (LoadBe32(base, r31 + 128u) - 1u) & 1u;
  StoreBe32(base, r31 + 128u, next_bi);
  rex::memory::MarkStoreCards(r31 + 128u, 4u);
  std::atomic_thread_fence(std::memory_order_seq_cst);

  ctx.r3.u64 = LoadBe32(base, LoadBe32(base, r25 + 408u));
  __imp__sub_82435930(ctx, base);
}

REX_HOOK_RAW(sub_82333518) {
  const uint32_t a_va = ctx.r3.u32;
  const uint32_t b_va = ctx.r4.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(a_va) || !IsValidGuestPtr(b_va)) {
    __imp__sub_82333518(ctx, base);
    return;
  }
  const char* const a = reinterpret_cast<const char*>(base + a_va);
  const char* const b = reinterpret_cast<const char*>(base + b_va);
  const size_t la = std::strlen(a);
  const size_t lb = std::strlen(b);
  int32_t res = 0;
  if (la != lb) {
    res = -1;
  } else {
    for (size_t i = 0; i <= la; ++i) {
      if (a[i] != b[i]) {
        res = static_cast<int32_t>(static_cast<int8_t>(b[i])) - static_cast<int32_t>(static_cast<int8_t>(a[i]));
        break;
      }
    }
  }
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_82333518(ref_ctx, base);
    NoteVerify("sub_82333518", uint32_t(res) == ref_ctx.r3.u32, uint32_t(res), ref_ctx.r3.u32);
  }
#endif
  ctx.r3.s64 = res;
}

REX_HOOK_RAW(sub_822540E8) {
  const uint32_t needle_va = ctx.r3.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(needle_va)) {
    __imp__sub_822540E8(ctx, base);
    return;
  }
  const uint32_t arr_begin = LoadBe32(base, 0x82583D00u);
  const uint32_t arr_end = LoadBe32(base, 0x82583D04u);
  const int32_t count = static_cast<int32_t>(arr_end - arr_begin) >> 2;
  uint32_t found = 0u;
  if (count > 0) {
    const char* const needle = reinterpret_cast<const char*>(base + needle_va);
    const char c0 = needle[0];
    for (int32_t i = 0; i < count; ++i) {
      const uint32_t entry_va = LoadBe32(base, arr_begin + static_cast<uint32_t>(i) * 4u);
      if (entry_va == 0u) continue;
      const char* const s = reinterpret_cast<const char*>(base + entry_va);
      if (s[0] == c0 && std::strcmp(s, needle) == 0) {
        found = entry_va;
        break;
      }
    }
  }
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_822540E8(ref_ctx, base);
    NoteVerify("sub_822540E8", found == ref_ctx.r3.u32, found, ref_ctx.r3.u32);
  }
#endif
  ctx.r3.u64 = found;
}

// ============================================================================
// 0.11.0-v2 Render Thread, World View, Main Thread & XAudio Natives
// ============================================================================

REX_HOOK_RAW(sub_822DABD8) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32)) [[likely]] {
#if !REX_PLATFORM_SWITCH
    if (NativesVerifyOn()) {
      const uint32_t self_va = ctx.r3.u32;
      const uint32_t dst_va = ctx.r4.u32;
      PPCContext ref_ctx = ctx;
      __imp__sub_822DABD8(ref_ctx, base);
      const uint32_t ref_words = ref_ctx.r3.u32;
      if (ref_words <= 64u) {
        uint8_t ref_bytes[256];
        std::memcpy(ref_bytes, base + dst_va, ref_words * 4u);
        const uint32_t got_words = GlobalMatParamCopyRaw(base, self_va, dst_va);
        const bool ok = (got_words == ref_words) && (std::memcmp(ref_bytes, base + dst_va, ref_words * 4u) == 0);
        NoteVerify("sub_822DABD8", ok, got_words, ref_words);
        ctx.r3.u64 = ref_words;
        return;
      }
      ctx.r3.u64 = ref_words;
      return;
    }
#endif
    ctx.r3.u64 = GlobalMatParamCopyRaw(base, ctx.r3.u32, ctx.r4.u32);
    return;
  }
  __imp__sub_822DABD8(ctx, base);
}

REX_HOOK_RAW(sub_822DC268) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32) &&
      IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
#if !REX_PLATFORM_SWITCH
    if (NativesVerifyOn()) {
      const uint32_t dst_va = ctx.r4.u32;
      const uint32_t saved = LoadBe32(base, dst_va);
      PPCContext nctx = ctx;
      EvalMatExprToGuest(nctx, base, ctx.r3.u32, dst_va, ctx.r5.u32);
      const uint32_t got = LoadBe32(base, dst_va);
      StoreBe32(base, dst_va, saved);
      __imp__sub_822DC268(ctx, base);
      const uint32_t ref = LoadBe32(base, dst_va);
      NoteVerify("sub_822DC268", got == ref && ctx.r3.u32 == 1u, got, ref);
      return;
    }
#endif
    EvalMatExprToGuest(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    ctx.r3.u64 = 1u;
    return;
  }
  __imp__sub_822DC268(ctx, base);
}

REX_HOOK_RAW(sub_822DC3B0) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32) &&
      IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
#if !REX_PLATFORM_SWITCH
    if (NativesVerifyOn()) {
      const uint32_t dst_va = ctx.r4.u32;
      const uint32_t saved = LoadBe32(base, dst_va);
      PPCContext nctx = ctx;
      EvalMatExprToGuest(nctx, base, ctx.r3.u32, dst_va, ctx.r5.u32);
      const uint32_t got = LoadBe32(base, dst_va);
      StoreBe32(base, dst_va, saved);
      __imp__sub_822DC3B0(ctx, base);
      const uint32_t ref = LoadBe32(base, dst_va);
      NoteVerify("sub_822DC3B0", got == ref && ctx.r3.u32 == 1u, got, ref);
      return;
    }
#endif
    EvalMatExprToGuest(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    ctx.r3.u64 = 1u;
    return;
  }
  __imp__sub_822DC3B0(ctx, base);
}

REX_HOOK_RAW(sub_822DB580) {
  if (NativesEnabled() && IsValidGuestPtr(ctx.r3.u32) && IsValidGuestPtr(ctx.r4.u32) &&
      IsValidGuestPtr(ctx.r5.u32)) [[likely]] {
#if !REX_PLATFORM_SWITCH
    if (NativesVerifyOn()) {
      const uint32_t dst_va = ctx.r4.u32;
      const uint32_t saved = LoadBe32(base, dst_va);
      PPCContext nctx = ctx;
      EvalMatExprToGuest(nctx, base, ctx.r3.u32, dst_va, ctx.r5.u32);
      const uint32_t got = LoadBe32(base, dst_va);
      StoreBe32(base, dst_va, saved);
      __imp__sub_822DB580(ctx, base);
      const uint32_t ref = LoadBe32(base, dst_va);
      NoteVerify("sub_822DB580", got == ref && ctx.r3.u32 == 1u, got, ref);
      return;
    }
#endif
    EvalMatExprToGuest(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    ctx.r3.u64 = 1u;
    return;
  }
  __imp__sub_822DB580(ctx, base);
}

// World View Rend (7.2%): 47-float LightEnv copy (offsets 0..155 and 160..191, skipping 156..159).
REX_HOOK_RAW(sub_8224B438) {
  const uint32_t dst_va = ctx.r3.u32;
  const uint32_t src_va = ctx.r4.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(dst_va) || !IsValidGuestPtr(src_va)) {
    __imp__sub_8224B438(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  uint8_t saved[192];
  const bool do_verify = NativesVerifyOn();
  if (do_verify) std::memcpy(saved, base + dst_va, 192u);
#endif
  uint8_t* const d = base + dst_va;
  const uint8_t* const s = base + src_va;
  CopyFixed64(d + 0, s + 0);
  CopyFixed64(d + 64, s + 64);
  CopyFixed16(d + 128, s + 128);
  std::memcpy(d + 144, s + 144, 12u);
  CopyFixed32(d + 160, s + 160);
  rex::memory::MarkStoreCards(dst_va, 192u);
#if !REX_PLATFORM_SWITCH
  if (do_verify) {
    uint8_t got[192];
    std::memcpy(got, d, 192u);
    std::memcpy(d, saved, 192u);
    PPCContext ref_ctx = ctx;
    __imp__sub_8224B438(ref_ctx, base);
    const bool ok = (std::memcmp(got, d, 192u) == 0);
    NoteVerify("sub_8224B438", ok, dst_va, src_va);
    std::memcpy(d, got, 192u);
  }
#endif
}

// Main Thread (4.1%): Catmull-Rom track spline evaluator (X, Z cubic; Y linear).
REX_HOOK_RAW(sub_822FCB08) {
  const uint32_t spline_va = ctx.r3.u32;
  const uint32_t out_va = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(spline_va) || !IsValidGuestPtr(out_va)) {
    __imp__sub_822FCB08(ctx, base);
    return;
  }
  const uint32_t vt = LoadBe32(base, spline_va);
  const uint32_t fn_cnt = LoadBe32(base, vt + 20u);
  const uint32_t fn_get = LoadBe32(base, vt + 40u);
  uint32_t arr_va = 0u;
  uint32_t stride = 0u;
  int32_t n = 0;
  if (fn_cnt == 0x821316F0u && fn_get == 0x821316E0u) [[likely]] {
    arr_va = LoadBe32(base, spline_va + 352u);
    const uint32_t arr_end = LoadBe32(base, spline_va + 356u);
    n = static_cast<int32_t>(arr_end - arr_va) / 112;
    stride = 112u;
  } else if (fn_cnt == 0x820918B0u && fn_get == 0x82091978u) {
    arr_va = LoadBe32(base, spline_va + 336u);
    const uint32_t arr_end = LoadBe32(base, spline_va + 340u);
    n = static_cast<int32_t>(arr_end - arr_va) >> 4;
    stride = 16u;
  } else {
    __imp__sub_822FCB08(ctx, base);
    return;
  }
  if (n <= 0 || !IsValidGuestPtr(arr_va)) {
    __imp__sub_822FCB08(ctx, base);
    return;
  }

  const float param = static_cast<float>(ctx.f1.f64);
  int32_t idx = static_cast<int32_t>(rex::ppc::fctiwz(ctx.f1.f64));
  if (idx < 0) idx = 0;
  const float t = param - static_cast<float>(static_cast<double>(idx));
  const bool clamped = (LoadBe32(base, spline_va + 324u) != 0u);
  auto wrap_idx = [n, clamped](int32_t i) noexcept -> uint32_t {
    if (clamped) {
      if (i < 0) i = 0;
      else if (i > n - 1) i = n - 1;
    } else {
      if (i < 0) i += n;
      if (i >= n) i -= n;
    }
    return static_cast<uint32_t>(i);
  };

  const uint32_t i0 = wrap_idx(idx - 1);
  const uint32_t i1 = wrap_idx(idx);
  const uint32_t i2 = wrap_idx(idx + 1);
  const uint32_t i3 = wrap_idx(idx + 2);
  if (i0 >= uint32_t(n) || i1 >= uint32_t(n) || i2 >= uint32_t(n) || i3 >= uint32_t(n)) {
    __imp__sub_822FCB08(ctx, base);
    return;
  }

  const uint8_t* const p0 = base + arr_va + i0 * stride;
  const uint8_t* const p1 = base + arr_va + i1 * stride;
  const uint8_t* const p2 = base + arr_va + i2 * stride;
  const uint8_t* const p3 = base + arr_va + i3 * stride;

  const float x0 = LoadBeF32Ptr(p0 + 0), z0 = LoadBeF32Ptr(p0 + 8);
  const float x1 = LoadBeF32Ptr(p1 + 0), y1 = LoadBeF32Ptr(p1 + 4), z1 = LoadBeF32Ptr(p1 + 8);
  const float x2 = LoadBeF32Ptr(p2 + 0), y2 = LoadBeF32Ptr(p2 + 4), z2 = LoadBeF32Ptr(p2 + 8);
  const float x3 = LoadBeF32Ptr(p3 + 0), z3 = LoadBeF32Ptr(p3 + 8);

  const float ax = std::fmaf(x1, 1.5f, -std::fmaf(x2, 1.5f, -(x3 * 0.5f))) - (x0 * 0.5f);
  const float bx = -std::fmaf(x1, 2.5f, -std::fmaf(x2, 2.0f, -(x3 * 0.5f))) + x0;
  const float cx = (x2 * 0.5f) - (x0 * 0.5f);
  const float ox = std::fmaf(std::fmaf(std::fmaf(ax, t, bx), t, cx), t, x1);

  const float oy = std::fmaf(y2 - y1, t, y1);

  const float az = -std::fmaf(z0, 0.5f, -std::fmaf(z1, 1.5f, std::fmaf(z3, 0.5f, -(z2 * 1.5f))));
  const float bz = -std::fmaf(z1, 2.5f, -std::fmaf(z2, 2.0f, -(z3 * 0.5f))) + z0;
  const float cz = -std::fmaf(z0, 0.5f, -(z2 * 0.5f));
  const float oz = std::fmaf(std::fmaf(std::fmaf(az, t, bz), t, cz), t, z1);

  StoreBeF32(base, out_va + 0u, ox);
  StoreBeF32(base, out_va + 4u, oy);
  StoreBeF32(base, out_va + 8u, oz);
  rex::memory::MarkStoreCards(out_va, 12u);

#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    PPCContext ref_ctx = ctx;
    __imp__sub_822FCB08(ref_ctx, base);
    const float rx = LoadBeF32(base, out_va + 0u);
    const float ry = LoadBeF32(base, out_va + 4u);
    const float rz = LoadBeF32(base, out_va + 8u);
    const float tol_x = 1e-3f * std::max(1.0f, std::fabs(rx));
    const float tol_y = 1e-3f * std::max(1.0f, std::fabs(ry));
    const float tol_z = 1e-3f * std::max(1.0f, std::fabs(rz));
    const bool ok = (std::fabs(ox - rx) <= tol_x) && (std::fabs(oy - ry) <= tol_y) && (std::fabs(oz - rz) <= tol_z);
    NoteVerify("sub_822FCB08", ok, std::bit_cast<uint32_t>(ox), std::bit_cast<uint32_t>(rx));
    StoreBeF32(base, out_va + 0u, ox);
    StoreBeF32(base, out_va + 4u, oy);
    StoreBeF32(base, out_va + 8u, oz);
  }
#endif
}

// XAudio Peon (38.0% of XT@823A5740): 256-sample circular delay-line crossfader.
namespace {
[[gnu::hot]] inline void RunXAudioDelayCrossfade(uint8_t* base, uint32_t st_va, uint32_t in_va,
                                                 uint32_t out_va) noexcept {
  uint8_t* const st = GuestHostPtr(base, st_va);
  const uint8_t* const in_p = GuestHostPtr(base, in_va);
  uint8_t* const out_p = GuestHostPtr(base, out_va);

  alignas(16) float ring[256];
  alignas(16) float in_f[256];
  alignas(16) float out_f[256];
  uint8_t* const ring_guest = st + 32;

#if defined(__aarch64__)
  for (uint32_t i = 0; i < 256u; i += 4u) {
    vst1q_f32(ring + i, LoadBeVec4(ring_guest + i * 4u));
    vst1q_f32(in_f + i, LoadBeVec4(in_p + i * 4u));
  }
#else
  for (uint32_t i = 0; i < 256u; ++i) {
    ring[i] = LoadBeF32Ptr(ring_guest + i * 4u);
    in_f[i] = LoadBeF32Ptr(in_p + i * 4u);
  }
#endif

  // out[0] = st->prev_sample
  CopyFixed4(out_p, st + 20);

  float f12 = LoadBeF32Ptr(st + 4);
  const float kStep = std::bit_cast<float>(0x3951B717u);  // 0.0002f
  const uint32_t half = static_cast<uint32_t>(rex::ppc::fctidz(static_cast<double>(f12 * 10000.0f))) >> 1;

  uint32_t tap_cur = LoadBe32Ptr(st + 8);
  uint32_t tap_prev = LoadBe32Ptr(st + 12);

  if (half >= 256u) {
    float f13 = 1.0f - f12;
    for (uint32_t i = 0u; i < 256u; ++i) {
      const float a = ring[(i - tap_cur) & 0xFFu];
      const float b = ring[(i - tap_prev) & 0xFFu];
      ring[i] = in_f[i];
      out_f[i] = (a * f13) + (b * f12);
      f12 -= kStep;
      f13 += kStep;
    }
    StoreBeF32Ptr(st + 4, f12);
  } else {
    float f13 = 1.0f - f12;
    for (uint32_t i = 0u; i < half; ++i) {
      const float a = ring[(i - tap_cur) & 0xFFu];
      const float b = ring[(i - tap_prev) & 0xFFu];
      ring[i] = in_f[i];
      out_f[i] = std::fmaf(b, f12, a * f13);
      f12 -= kStep;
      f13 += kStep;
    }
    const uint32_t tap_target = LoadBe32Ptr(st + 16);
    f12 = (tap_target != tap_cur) ? 1.0f : 0.0f;
    f13 = 1.0f - f12;
    tap_prev = tap_cur;
    tap_cur = tap_target;
    StoreBe32Ptr(st + 8, tap_cur);
    StoreBe32Ptr(st + 12, tap_prev);
    for (uint32_t i = half; i < 256u; ++i) {
      const float a = ring[(i - tap_cur) & 0xFFu];
      const float b = ring[(i - tap_prev) & 0xFFu];
      ring[i] = in_f[i];
      out_f[i] = std::fmaf(b, f12, a * f13);
      f12 -= kStep;
      f13 += kStep;
    }
    StoreBeF32Ptr(st + 4, f12);
  }

#if defined(__aarch64__)
  for (uint32_t i = 0; i < 256u; i += 4u) {
    StoreBeVec4(ring_guest + i * 4u, vld1q_f32(ring + i));
    StoreBeVec4(out_p + 4u + i * 4u, vld1q_f32(out_f + i));
  }
#else
  for (uint32_t i = 0; i < 256u; ++i) {
    StoreBeF32Ptr(ring_guest + i * 4u, ring[i]);
    StoreBeF32Ptr(out_p + 4u + i * 4u, out_f[i]);
  }
#endif
  StoreBeF32Ptr(st + 20, out_f[255]);
  StoreBe32Ptr(st + 24, 0u);
  rex::memory::MarkStoreCards(st_va, 1056u);
  rex::memory::MarkStoreCards(out_va, 1028u);
}

// XAudio Supervisor (22.4% of XT@823A5678): mono int16 linear resampler slow/boundary path (sub_823B81B8).
[[gnu::hot]] inline bool RunXAudioSrcSlow(PPCContext& ctx, uint8_t* base, uint32_t st_va) noexcept {
  if (!RangeOk(st_va, 56u)) return false;
  uint8_t* const s = GuestHostPtr(base, st_va);
  if (s[13] != 1u) return false;

  const uint32_t src_base = LoadBe32Ptr(s + 0);
  const uint32_t max_in = LoadBe32Ptr(s + 4);
  const uint32_t in_pos = LoadBe32Ptr(s + 8);
  const uint32_t out_base = LoadBe32Ptr(s + 20);
  const uint32_t max_out = LoadBe32Ptr(s + 24);
  const uint32_t out_pos = LoadBe32Ptr(s + 28);
  if (in_pos >= max_in || out_pos >= max_out) return false;

  const uint32_t rem_in = max_in - in_pos;
  uint32_t rem_out = max_out - out_pos;
  if (rem_out > 4096u || rem_in > 65536u) return false;

  const uint32_t in_va = src_base + (in_pos << 1);
  const uint32_t out_va = out_base + (out_pos << 2);
  if (!RangeOk(in_va, uint64_t(rem_in) * 2ull) || !RangeOk(out_va, uint64_t(rem_out) * 4ull)) return false;
  // Disjointness check
  const uint64_t out_end = uint64_t(out_va) + uint64_t(rem_out) * 4ull;
  if (uint64_t(in_va) < out_end && uint64_t(out_va) < uint64_t(in_va) + uint64_t(rem_in) * 2ull) return false;
  if (uint64_t(st_va) < out_end && uint64_t(out_va) < uint64_t(st_va) + 56ull) return false;

  const float v0 = LoadBeF32Ptr(s + 36);
  const float v1 = LoadBeF32Ptr(s + 40);
  const float pitch = LoadBeF32Ptr(s + 44);
  const float frac = LoadBeF32Ptr(s + 48);
  if (!(pitch >= 0.0f) || !(pitch < 256.0f) || std::isnan(frac) || frac < -1.0f || frac > 256.0f) return false;

  ctx.fpscr.disableFlushMode();
  int64_t pos64 = rex::ppc::fctidz(static_cast<double>(frac) * 4294967296.0);
  const int64_t step64 = rex::ppc::fctidz(static_cast<double>(pitch) * 4294967296.0);
  const float vol_step = (v1 - v0) * (1.0f / static_cast<float>(rem_out));
  float vol = v0;

  const uint8_t* const in_p = GuestHostPtr(base, in_va);
  uint8_t* out_p = GuestHostPtr(base, out_va);
  uint32_t out_cur = out_va;
  constexpr float kInv32768 = 1.0f / 32768.0f;
  constexpr float kInv2p31 = 1.0f / 2147483648.0f;

  ctx.fpscr.enableFlushModeUnconditional();

  // Loop 1: negative fractional position (interpolating from saved prev_samp at s+52 to in_p[0])
  if (pos64 < 0 && rem_out > 0u) {
    const float prev_s = LoadBeF32Ptr(s + 52);
    const float x1 = static_cast<float>(LoadBeS16Ptr(in_p)) * kInv32768;
    const float dx = x1 - prev_s;
    while (pos64 < 0 && rem_out > 0u) {
      const float f = static_cast<float>(static_cast<uint32_t>(pos64) >> 1) * kInv2p31;
      const float y = (dx * (f * vol)) + (prev_s * vol);
      StoreBeF32Ptr(out_p, y);
      out_p += 4;
      out_cur += 4u;
      vol += vol_step;
      pos64 += step64;
      --rem_out;
    }
  }

  int64_t idx = (pos64 >> 32) - (pos64 >> 63);
  const int64_t lim = static_cast<int64_t>(rem_in) - 1;

  // Loop 2: main in-bounds linear interpolation
  while (idx < lim && rem_out > 0u) {
    const float x0 = static_cast<float>(LoadBeS16Ptr(in_p + static_cast<uint32_t>(idx) * 2u)) * kInv32768;
    const float x1 = static_cast<float>(LoadBeS16Ptr(in_p + static_cast<uint32_t>(idx + 1) * 2u)) * kInv32768;
    const float f = static_cast<float>(static_cast<uint32_t>(pos64) >> 1) * kInv2p31;
    const float y = ((x1 - x0) * (f * vol)) + (x0 * vol);
    StoreBeF32Ptr(out_p, y);
    out_p += 4;
    out_cur += 4u;
    vol += vol_step;
    pos64 += step64;
    idx = pos64 >> 32;
    --rem_out;
  }

  // Tail: save last input sample if stopped at final sample, or clamp overshoot
  if (rem_out > 0u) {
    if (idx == lim) {
      const float last_s = static_cast<float>(LoadBeS16Ptr(in_p + static_cast<uint32_t>(lim) * 2u)) * kInv32768;
      StoreBeF32Ptr(s + 52, last_s);
      ++idx;
    } else if (idx > static_cast<int64_t>(rem_in)) {
      pos64 += (idx - static_cast<int64_t>(rem_in)) << 32;
    }
  }

  StoreBeF32Ptr(s + 36, vol);
  ctx.fpscr.disableFlushMode();
  const int64_t new_frac64 = pos64 - (idx << 32);
  const float new_frac =
      static_cast<float>(static_cast<double>(new_frac64) * std::bit_cast<double>(0x3DF0000000000000ull));
  StoreBeF32Ptr(s + 48, new_frac);

  const uint32_t consumed = std::min(max_in, in_pos + static_cast<uint32_t>(idx));
  StoreBe32Ptr(s + 8, consumed);
  const uint32_t written = std::min(max_out, (out_cur - out_base) >> 2);
  StoreBe32Ptr(s + 28, written);

  if (out_cur > out_va) rex::memory::MarkStoreCards(out_va, out_cur - out_va);
  rex::memory::MarkStoreCards(st_va, 56u);
  return true;
}
}  // namespace

REX_HOOK_RAW(sub_823ACC58) {
  const uint32_t st_va = ctx.r3.u32;
  const uint32_t in_va = ctx.r4.u32;
  const uint32_t out_va = ctx.r5.u32;
  // Note: the game normally passes out_va = in_va - 8 (writing [in_va-8 .. in_va+1019] strictly behind
  // in_va+i*4). Only reject if out_va falls inside [in_va, in_va+1024) where out[0] would clobber in[].
  if (!NativesEnabled() || !RangeOk(st_va, 1056u) || !RangeOk(in_va, 1024u) || !RangeOk(out_va, 1028u) ||
      LoadBe32(base, st_va + 24u) != 0u ||
      (uint64_t(out_va) >= uint64_t(in_va) && uint64_t(out_va) < uint64_t(in_va) + 1024ull) ||
      (uint64_t(out_va) < uint64_t(st_va) + 1056ull && uint64_t(st_va) < uint64_t(out_va) + 1028ull)) {
    __imp__sub_823ACC58(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    std::lock_guard<std::mutex> vlk(g_verify_xaudio_mu);
    uint8_t saved_st[1056], saved_out[1028], got_st[1056], got_out[1028];
    std::memcpy(saved_st, GuestHostPtr(base, st_va), 1056u);
    std::memcpy(saved_out, GuestHostPtr(base, out_va), 1028u);
    RunXAudioDelayCrossfade(base, st_va, in_va, out_va);
    std::memcpy(got_st, GuestHostPtr(base, st_va), 1056u);
    std::memcpy(got_out, GuestHostPtr(base, out_va), 1028u);
    std::memcpy(GuestHostPtr(base, st_va), saved_st, 1056u);
    std::memcpy(GuestHostPtr(base, out_va), saved_out, 1028u);
    PPCContext ref_ctx = ctx;
    __imp__sub_823ACC58(ref_ctx, base);
    bool ok = (LoadBe32Ptr(got_st + 8) == LoadBe32(base, st_va + 8u)) &&
              (LoadBe32Ptr(got_st + 12) == LoadBe32(base, st_va + 12u)) &&
              (LoadBe32Ptr(got_st + 24) == LoadBe32(base, st_va + 24u)) &&
              (std::memcmp(got_st + 32, GuestHostPtr(base, st_va) + 32, 1024u) == 0);
    uint32_t ga = 0, rb = 0;
    if (ok) {
      const float gf = LoadBeF32Ptr(got_st + 4), rf = LoadBeF32(base, st_va + 4u);
      if (std::fabs(gf - rf) > 1e-4f) {
        ok = false;
        ga = std::bit_cast<uint32_t>(gf);
        rb = std::bit_cast<uint32_t>(rf);
      }
    }
    if (ok) {
      const uint8_t* const ro = GuestHostPtr(base, out_va);
      for (uint32_t off = 0u; off < 1028u; off += 4u) {
        const float gf = LoadBeF32Ptr(got_out + off);
        const float rf = LoadBeF32Ptr(ro + off);
        if (std::fabs(gf - rf) > 1e-4f && !(std::isnan(gf) && std::isnan(rf))) {
          ok = false;
          ga = std::bit_cast<uint32_t>(gf);
          rb = std::bit_cast<uint32_t>(rf);
          break;
        }
      }
    }
    NoteVerify("sub_823ACC58", ok, ga, rb);
    std::memcpy(GuestHostPtr(base, st_va), got_st, 1056u);
    std::memcpy(GuestHostPtr(base, out_va), got_out, 1028u);
    return;
  }
#endif
  RunXAudioDelayCrossfade(base, st_va, in_va, out_va);
}

REX_HOOK_RAW(sub_823B81B8) {
  const uint32_t st_va = ctx.r3.u32;
  if (NativesEnabled()) [[likely]] {
#if !REX_PLATFORM_SWITCH
    if (NativesVerifyOn() && RangeOk(st_va, 56u)) {
      std::lock_guard<std::mutex> vlk(g_verify_xaudio_mu);
      const uint8_t* const s0 = GuestHostPtr(base, st_va);
      const uint32_t out_base = LoadBe32Ptr(s0 + 20);
      const uint32_t max_out = LoadBe32Ptr(s0 + 24);
      const uint32_t out_pos = LoadBe32Ptr(s0 + 28);
      if (s0[13] == 1u && out_pos < max_out && (max_out - out_pos) <= 4096u &&
          RangeOk(out_base + (out_pos << 2), uint64_t(max_out - out_pos) * 4ull)) {
        const uint32_t out_va = out_base + (out_pos << 2);
        const uint32_t out_bytes = (max_out - out_pos) * 4u;
        std::vector<uint8_t> saved_out(out_bytes), got_out(out_bytes);
        uint8_t saved_st[56], got_st[56];
        std::memcpy(saved_st, s0, 56u);
        std::memcpy(saved_out.data(), GuestHostPtr(base, out_va), out_bytes);
        PPCContext nctx = ctx;
        const uint32_t saved_csr = ctx.fpscr.getcsr();
        const bool ran = RunXAudioSrcSlow(nctx, base, st_va);
        ctx.fpscr.setcsr(saved_csr);
        if (ran) {
          std::memcpy(got_st, GuestHostPtr(base, st_va), 56u);
          std::memcpy(got_out.data(), GuestHostPtr(base, out_va), out_bytes);
          std::memcpy(GuestHostPtr(base, st_va), saved_st, 56u);
          std::memcpy(GuestHostPtr(base, out_va), saved_out.data(), out_bytes);
          __imp__sub_823B81B8(ctx, base);
          const uint8_t* const rs = GuestHostPtr(base, st_va);
          const uint8_t* const ro = GuestHostPtr(base, out_va);
          bool ok = (LoadBe32Ptr(got_st + 8) == LoadBe32Ptr(rs + 8)) &&
                    (LoadBe32Ptr(got_st + 28) == LoadBe32Ptr(rs + 28)) &&
                    (std::fabs(LoadBeF32Ptr(got_st + 36) - LoadBeF32Ptr(rs + 36)) <= 1e-3f) &&
                    (std::fabs(LoadBeF32Ptr(got_st + 48) - LoadBeF32Ptr(rs + 48)) <= 1e-3f) &&
                    (std::fabs(LoadBeF32Ptr(got_st + 52) - LoadBeF32Ptr(rs + 52)) <= 1e-4f);
          uint32_t ga = LoadBe32Ptr(got_st + 8), rb = LoadBe32Ptr(rs + 8);
          if (ok) {
            const uint32_t w = (LoadBe32Ptr(rs + 28) - out_pos) * 4u;
            for (uint32_t off = 0u; off < w; off += 4u) {
              const float gf = LoadBeF32Ptr(got_out.data() + off);
              const float rf = LoadBeF32Ptr(ro + off);
              if (std::fabs(gf - rf) > 1e-3f && !(std::isnan(gf) && std::isnan(rf))) {
                ok = false;
                ga = std::bit_cast<uint32_t>(gf);
                rb = std::bit_cast<uint32_t>(rf);
                break;
              }
            }
          }
          NoteVerify("sub_823B81B8", ok, ga, rb);
          return;
        }
      }
    }
#endif
    if (RunXAudioSrcSlow(ctx, base, st_va)) [[likely]] {
      return;
    }
  }
  __imp__sub_823B81B8(ctx, base);
}

// Render Thread (0.44 ms/f): Set texture parameter + mark material descriptor dirty (sub_822D6918).
REX_HOOK_RAW(sub_822D6918) {
  const uint32_t mat_va = ctx.r3.u32;
  const uint32_t param_va = ctx.r4.u32;
  const uint32_t src_va = ctx.r5.u32;
  if (!NativesEnabled() || !IsValidGuestPtr(mat_va)) {
    __imp__sub_822D6918(ctx, base);
    return;
  }
#if !REX_PLATFORM_SWITCH
  if (NativesVerifyOn()) {
    const uint32_t m16 = LoadBe32(base, mat_va + 16u);
    const uint32_t m28 = IsValidGuestPtr(m16) ? LoadBe32(base, m16 + 28u) : 0u;
    if (IsValidGuestPtr(m28)) {
      PPCContext ref_ctx = ctx;
      SetMatTexParamDirtyRaw(ctx, base, mat_va, param_va, src_va);
      const uint32_t got_flag = LoadBe32(base, m28 + 64u);
      StoreBe32(base, m28 + 64u, 0u);
      __imp__sub_822D6918(ref_ctx, base);
      NoteVerify("sub_822D6918", got_flag == LoadBe32(base, m28 + 64u), got_flag, LoadBe32(base, m28 + 64u));
      return;
    }
  }
#endif
  SetMatTexParamDirtyRaw(ctx, base, mat_va, param_va, src_va);
}

// XAudio Supervisor (11.2% of XT@823A5678): SRC fast/slow dispatcher (sub_823C1400).
REX_HOOK_RAW(sub_823C1400) {
  const uint32_t st_va = ctx.r3.u32;
  if (!NativesEnabled() || !RangeOk(st_va, 56u)) {
    __imp__sub_823C1400(ctx, base);
    return;
  }
  const uint8_t* const s = GuestHostPtr(base, st_va);
  const uint32_t out_pos = LoadBe32Ptr(s + 28);
  const uint32_t max_out = LoadBe32Ptr(s + 24);
  const uint32_t rem_out = max_out - out_pos;
  const uint32_t out_va = LoadBe32Ptr(s + 20) + (out_pos << 2);
  const uint32_t in_pos = LoadBe32Ptr(s + 8);
  const uint32_t max_in = LoadBe32Ptr(s + 4);
  const uint32_t rem_in = max_in - in_pos;
  const uint32_t ch = s[13];
  const uint32_t in_va = LoadBe32Ptr(s + 0) + ((ch * in_pos) << 1);
  const float frac = LoadBeF32Ptr(s + 48);
  const float pitch = LoadBeF32Ptr(s + 44);
  if ((((rem_out & 7u) | out_va) & 0xFu) == 0u &&
      static_cast<float>(static_cast<int32_t>(rem_in - 1u)) >
          std::fmaf(pitch, static_cast<float>(static_cast<int32_t>(rem_out)), frac) &&
      frac >= 0.0f) {
    ctx.r3.u64 = in_va;
    ctx.r4.u64 = rem_in;
    ctx.r5.u64 = out_va;
    ctx.r6.u64 = rem_out;
    ctx.r7.u64 = st_va;
    sub_823C4390(ctx, base);
    return;
  }
  ctx.r3.u64 = st_va;
  sub_823B81B8(ctx, base);
}
