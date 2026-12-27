/**
 * @file    gpu/d3d/hooks/state.cpp
 * @brief   N&B's D3D state calls, hooked with the native ports (d3d_native.h).
 *
 * The render and sampler state setters are the ones N&B's state tables name
 * (D3D::InitializeApiState puts them into every device's dispatch table,
 * which the game's inline SetRenderState / SetSamplerState call through).
 * The rest are D3DDevice_Set* and the CDevice internals that write the ring.
 */
#include "renut_engine/gpu/ssasr_host50.h"  // ssasr-nx (2026-11-26, batch 4)
#include <rex/latched_switch.h>  // port 459
#include <cstring>

#include <rex/hook.h>

#include "renut_engine/gpu/banjo_renut_select.h"
#include <rex/types.h>

#include "renut_engine/gpu/d3d/d3d_native.h"
#include "renut_engine/gpu/d3d/juiced2_direct_d3d.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"  // blur-nx (2026-11-10, port 76; its key 213): OcclusionQueriesOn
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/render/surfaces.h"  // blur-nx (2026-11-10, port 76; its key 215): NoteSurfaceHeader
#include "renut_engine/gpu/backend/queued.h"  // dmc_devil-nx: FlushDeferredVertices (D3DDevice_EndIndexedVertices_hook)
// Port 395 (Gears-NX): real occlusion queries (renut_occlusion_real)
#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/banjo_renut_record.h"  // record::ReportCounter
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <plume_render_interface.h>
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif
#include <algorithm>
#include <bit>
#include <chrono>

#include <rex/cvar.h>
#include "renut_engine/gpu/occlusion_count_rule.h"  // port 550 (tested)

// katamari-nx (2026-11-24, the collection screen's columns 2 and 4): the game's viewport and scissor calls as given,
// and what the device holds after each, for a short window.
REXCVAR_DEFINE_INT32(katamari_diag_viewport_log_s, 0, "Katamari/Debug",
                     "Diagnostic: this many seconds after the first SetViewport, log the next "
                     "katamari_diag_viewport_log_count SetViewport / SetScissorRect calls with their arguments and the "
                     "device's viewport and window scissor after each ([vplog]; 0 = off)");
REXCVAR_DEFINE_INT32(katamari_diag_viewport_log_count, 400, "Katamari/Debug",
                     "Diagnostic: how many calls katamari_diag_viewport_log_s logs");
// dmc_devil-nx (527367bb, its D3DDevice_EndVertices_hook; BUGLOG DMC-02): see D3DDevice_EndIndexedVertices_hook.
REXCVAR_DEFINE_BOOL(dmc_end_vertices_flush, true, "Banjo/Enhancements",
                    "dmc_devil-nx: the end of a Begin*Vertices draw (EndIndexedVertices, or XDK 21119's called "
                    "EndVertices, where a port binds the same body) queues the device's deferred draw at once, with "
                    "its vertices and indices as the game has written them, as an ordinary draw is queued at its call "
                    "(on the 360 the inline data is complete in the ring at End). Exact: the device's next hook "
                    "copied the same bytes. "
                    "Inert until a port binds the hook. false: the ring pointer restored only, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

using namespace renut::gpu;

namespace {

// Whether this call is in katamari_diag_viewport_log_s's window (game thread only): from that second for 15 s, calls
// that pass 'wanted' (the full-screen ones are thousands a frame), at most katamari_diag_viewport_log_count.
bool ViewportLogOn(bool wanted = true) {
  static const int32_t at = REXCVAR_GET(katamari_diag_viewport_log_s);
  if (at <= 0) [[likely]]
    return false;
  static const auto start = std::chrono::steady_clock::now();
  static int32_t left = REXCVAR_GET(katamari_diag_viewport_log_count);
  const auto since = std::chrono::steady_clock::now() - start;
  if (!wanted || left <= 0 || since < std::chrono::seconds(at) || since > std::chrono::seconds(at + 15))
    return false;
  --left;
  return true;
}

void ViewportLogAfter(const char *what, u32 device) {
  const native::Device d = native::DeviceAt(device);
  if (!d)
    return;
  const auto f = [&](u32 o) { return std::bit_cast<float>(d.W(o)); };
  const u32 tl = d.W(native::off::WindowScissorTL), br = d.W(native::off::WindowScissorBR);
  RGPU_INFO("[vplog]   after {}: viewport {} {} {} {} | scissor rect {} {} {} {} test {} | window {},{} - {},{} | "
            "vport x {} + {} y {} + {}",
            what, f(0x3160), f(0x3164), f(0x3168), f(0x316C), i32(d.W(0x317C)), i32(d.W(0x3180)), i32(d.W(0x3184)),
            i32(d.W(0x3188)), d.W(0x2E48), tl & 0x7FFF, (tl >> 16) & 0x7FFF, br & 0x7FFF, (br >> 16) & 0x7FFF,
            f(0x2908), f(0x290C), f(0x2910), f(0x2914));
}

template <u32 State>
void SetRenderStateHook(u32 device, u32 value) {
  // ssasr-nx (2026-11-26, batch 4 #11): the state's function at compile time; pgr4-nx (A/B 610): the item from the
  // setter line
  const native::SetterHot &h = native::g_setter_hot;
  if (h.on ? h.fixed_states : ::ssasr::host50::On(11)) {
    native::SetRenderStateFixed<State>(native::DeviceAt(device), value);
    return;
  }
  native::SetRenderState(native::DeviceAt(device), State, value);
}

template <u32 State>
void SetSamplerStateHook(u32 device, u32 sampler, u32 value) {
  const native::SetterHot &h = native::g_setter_hot;  // pgr4-nx (A/B 610)
  if (h.on ? h.fixed_samplers : ::ssasr::host50::On(10)) {  // ssasr-nx (2026-11-26, batch 4 #10)
    native::SetSamplerStateFixed<State>(native::DeviceAt(device), sampler, value);
    return;
  }
  native::SetSamplerState(native::DeviceAt(device), sampler, State, value);
}

template <u32 State>
u32 GetRenderStateHook(u32 device) {
  return native::GetRenderState(native::DeviceAt(device), State);
}

template <u32 State>
u32 GetSamplerStateHook(u32 device, u32 sampler) {
  return native::GetSamplerState(native::DeviceAt(device), sampler, State);
}

// The device's AddRef of a resource it hands out (D3DResource_AddRef,
// resource.cpp).
u32 AddRefResource(u32 resource) {
  return native::AddRefResource(resource);
}

// D3DSurface *GetRenderTarget(D3DDevice*, DWORD Index) [0x82636ED0]
u32 D3DDevice_GetRenderTarget_hook(u32 device, u32 index) {
  const native::Device d = native::DeviceAt(device);
  const u32 surface = d && index < 4 ? d.W(native::off::RenderTargets + index * 4) : 0;
  if (surface)
    AddRefResource(surface);
  return surface;
}

// D3DSurface *GetDepthStencilSurface(D3DDevice*) [0x82636F10]
u32 D3DDevice_GetDepthStencilSurface_hook(u32 device) {
  const native::Device d = native::DeviceAt(device);
  const u32 surface = d ? d.W(native::off::DepthStencil) : 0;
  if (surface)
    AddRefResource(surface);
  return surface;
}

// D3DVertexBuffer *GetStreamSource(D3DDevice*, UINT StreamNumber,
//     UINT *pOffsetInBytes, UINT *pStride) [0x82636E40]: the offset is the
// stream's fetch constant address less the buffer's.
u32 D3DDevice_GetStreamSource_hook(u32 device, u32 stream, mapped_u32 offset, mapped_u32 stride) {
  const native::Device d = native::DeviceAt(device);
  if (!d || stream >= 16)
    return 0;
  const u32 buffer = d.W(native::off::StreamSources + stream * 4);
  u32 bytes = 0;
  if (buffer) {
    const u32 fetch = d.W(native::off::TextureFetch + (95 - stream) * 8);
    bytes = fetch - native::GpuAddress(GuestPtr<const be_u32>(buffer)[6]);
    AddRefResource(buffer);
  }
  if (offset)
    *offset = bytes;
  if (stride)
    *stride = u32(d.B(native::off::StreamStrides + stream)) << 2;
  return buffer;
}

// void D3DDevice_GetViewport(D3DDevice*, D3DVIEWPORT9*) [0x82244B18]
void D3DDevice_GetViewport_hook(u32 device, mapped_u32 viewport) {
  const native::Device d = native::DeviceAt(device);
  if (!d || !viewport)
    return;
  for (u32 i = 0; i < 4; ++i)  // fctidz, the low word
    viewport[i] = u32(native::TruncateToI64(d.F(d3d::kDeviceOffsetViewport + i * 4)));  // dmc_devil-nx: d3d.h's (katamari-nx: 0x3170->0x3160)
  viewport[4] = d.W(d3d::kDeviceOffsetViewport + 16);  // min z, 0x3170 (katamari-nx: 0x3180->0x3170)
  viewport[5] = d.W(d3d::kDeviceOffsetViewport + 20);  // max z, 0x3174 (katamari-nx: 0x3184->0x3174)
}

// void D3DDevice_SetClipPlane(D3DDevice*, DWORD Index, const float *pPlane) [0x826370E8]
void D3DDevice_SetClipPlane_hook(u32 device, u32 index, mapped_u32 plane) {
  native::Device d = native::DeviceAt(device);
  if (!d || !plane || index >= 6)
    return;
  for (u32 i = 0; i < 4; ++i)
    d.SetW(0x2820 + index * 16 + i * 4, plane[i]);
  d.Dirty(4, u64(1) << (54 - index));
}

// void D3DDevice_SetVertexFetchConstant(D3DDevice*, UINT VertexFetchRegister,
//     D3DVertexBuffer*, UINT Offset) [0x82637138]: a vertex fetch slot of the
// 3 in a fetch constant, made a vertex fetch constant first.
void D3DDevice_SetVertexFetchConstant_hook(u32 device, u32 reg, u32 vertex_buffer, u32 offset) {
  native::Device d = native::DeviceAt(device);
  const auto *vb = vertex_buffer ? GuestPtr<const be_u32>(vertex_buffer) : nullptr;
  if (!d || !vb || reg > 0x5F)
    return;
  const u32 slot = (0x5F - reg) / 3;
  const u32 part = (0x5F - reg) - slot * 3;
  const u32 constant = native::off::TextureFetch + slot * 24;
  const u32 type = d.W(constant) & 3;
  if (type == 0 || type == 2)
    std::memset(d.bytes + constant, 0, 24);
  d.TouchRange(constant, 24);  // banjo-nx (2026-10-26, banjo_renut_tags)
  d.SetW(constant, native::Insert(d.W(constant), 1, 0, 2));
  d.Dirty(3, u64(1) << (31 - slot));
  d.SetW(constant + part * 8, native::GpuAddress(u32(vb[6]) + offset));
  d.SetW(constant + part * 8 + 4, native::Insert(u32(vb[7]) - offset, 1, 28, 2));
}

// The boolean and integer shader constants (D3DDevice_Set{Vertex,Pixel}
// ShaderConstant{B,I}): bits from 0x2780 (vertex) / 0x2790 (pixel), a word
// of x, y, z bytes each from 0x27A0 / 0x27E0.
void SetShaderConstantsB(u32 device, u32 base, u32 start, mapped_u32 data, u32 count) {
  native::Device d = native::DeviceAt(device);
  if (!d || !data)
    return;
  // pgr4-nx (2026-12-10, the main game thread's host code): each word's bits gathered and set once (SetW's
  // compare-on-set and mark once a word, not once a bool). The same words, the same marks.
  for (u32 i = 0; i < count;) {
    const u32 first = start & 31;
    const u32 n = std::min<u32>(32 - first, count - i);
    u32 mask = 0, bits = 0;
    for (u32 k = 0; k < n; ++k) {
      mask |= 1u << (first + k);
      bits |= (u32(data[i + k]) & 1) << (first + k);
    }
    const u32 word = base + (start >> 5) * 4;
    d.SetW(word, (d.W(word) & ~mask) | bits);
    i += n;
    start += n;
  }
  d.Dirty(4, u64(1) << 56);
}

void SetShaderConstantsI(u32 device, u32 base, u32 start, mapped_u32 data, u32 count) {
  native::Device d = native::DeviceAt(device);
  if (!d || !data)
    return;
  for (u32 i = 0; i < count; ++i) {
    const u32 x = u32(data[i * 4]) & 0xFF, y = u32(data[i * 4 + 1]) & 0xFF;
    const u32 z = u32(data[i * 4 + 2]) & 0xFF;
    d.SetW(base + (start + i) * 4, (z << 16) | (y << 8) | x);
  }
  d.Dirty(4, u64(1) << 56);
}

// void D3DDevice_SetVertexShaderConstantB(D3DDevice*, UINT StartRegister,
//     const BOOL*, UINT BoolCount) [0x821F0B40], and the others alike.
void D3DDevice_SetVertexShaderConstantB_hook(u32 device, u32 start, mapped_u32 data, u32 count) {
  SetShaderConstantsB(device, 0x2780, start, data, count);
}
void D3DDevice_SetPixelShaderConstantB_hook(u32 device, u32 start, mapped_u32 data, u32 count) {
  SetShaderConstantsB(device, 0x2790, start, data, count);
}
void D3DDevice_SetVertexShaderConstantI_hook(u32 device, u32 start, mapped_u32 data, u32 count) {
  SetShaderConstantsI(device, 0x27A0, start, data, count);
}
void D3DDevice_SetPixelShaderConstantI_hook(u32 device, u32 start, mapped_u32 data, u32 count) {
  SetShaderConstantsI(device, 0x27E0, start, data, count);
}

// void D3DDevice_EndIndexedVertices(D3DDevice*) [0x8263ED90]: the inline end
// of BeginIndexedVertices, back to the ring pointer it saved.
// dmc_devil-nx (527367bb): XDK 21119 ends both Begin*Vertices forms with a called D3DDevice_EndVertices (DmC's
// sub_8253A390, "D3DDevice_EndVertices / EndIndexedVertices"); a port at such an XDK binds this body there:
//   BANJO_RENUT_HOOK(sub_<its address>, D3DDevice_EndIndexedVertices_hook);
// The saved ring pointer is d3d.h's kDeviceOffsetVerticesRingEnd (0x3474 here, the literal before), the one
// BeginVertices / BeginIndexedVertices store, so a port's remap of d3d.h moves both.
void D3DDevice_EndIndexedVertices_hook(u32 device) {
  native::Device d = native::DeviceAt(device);
  if (d)
    d.SetW(native::off::Ring, d.W(d3d::kDeviceOffsetVerticesRingEnd));  // katamari-nx: 0x3484->0x3474
  // dmc_devil-nx (dmc_end_vertices_flush): the draw's data is complete here; queued now rather than at the device's
  // next hook (the same bytes: the game writes a Begin*Vertices draw's data only between Begin and End).
  static std::atomic<int8_t> flush_latch{0};  // port 459: latched without a guard
  const bool flush = ::rex::LatchedFlag(flush_latch, [&] { return bool(REXCVAR_GET(dmc_end_vertices_flush)); });
  if (flush && d)
    FlushDeferredVertices(device);
}

// Keep Juiced 2's texture cache (0x82577C70[0..15]) synchronized with D3D device bindings.
[[gnu::always_inline]] inline void ClearJ2TexCacheSlot(u32 sampler) noexcept {
  if (sampler < 16u) {
    if (auto *slot = GuestPtr<be_u32>(0x82577C70u + (sampler << 2)))
      *slot = 0u;
  }
}

[[gnu::always_inline]] inline void ClearJ2TexCacheAll() noexcept {
  if (auto *tbl = GuestPtr<u8>(0x82577C70u))
    std::memset(tbl, 0, 64u);
}

// void D3DDevice_SetTexture(D3DDevice*, DWORD Sampler, D3DBaseTexture*,
//     UINT64 PendingMask3) [0x821FE558]; the mask is the sampler's fetch
// constant bit, which the port derives from Sampler.
void D3DDevice_SetTexture_hook(u32 device, u32 sampler, u32 texture) {
  ClearJ2TexCacheSlot(sampler);
  namespace h50 = ::ssasr::host50;
  if (h50::CensusOn()) [[unlikely]] {  // ssasr-nx (2026-11-26, batch 4 #50, #8): its time, and whether it changed anything
    const native::Device d = native::DeviceAt(device);
    const uint64_t before = d ? native::g_touch[d.slot].chunks : 0;
    if (d)
      native::g_touch[d.slot].chunks = 0;
    const uint64_t t0 = h50::Ticks();
    native::SetTexture(d, sampler, texture);
    h50::Add(h50::kTextureTicks, h50::Ticks() - t0);
    h50::Add(h50::kTextureCalls);
    if (d) {
      if (!native::g_touch[d.slot].chunks)
        h50::Add(h50::kTextureSame);
      native::g_touch[d.slot].chunks |= before;
    }
    return;
  }
  native::SetTexture(native::DeviceAt(device), sampler, texture);
}

// void D3DDevice_SetStreamSource(D3DDevice*, UINT StreamNumber, D3DVertexBuffer*,
//     UINT OffsetInBytes, UINT Stride, UINT64 PendingMask3) [0x821F9438]
void D3DDevice_SetStreamSource_hook(u32 device, u32 stream, u32 vertex_buffer, u32 offset,
                                    u32 stride) {
  namespace h50 = ::ssasr::host50;
  if (h50::CensusOn()) [[unlikely]] {  // ssasr-nx (2026-11-26, batch 4 #50, #12)
    const native::Device d = native::DeviceAt(device);
    const uint64_t before = d ? native::g_touch[d.slot].chunks : 0;
    if (d)
      native::g_touch[d.slot].chunks = 0;
    const uint64_t t0 = h50::Ticks();
    native::SetStreamSource(d, stream, vertex_buffer, offset, stride);
    h50::Add(h50::kStreamTicks, h50::Ticks() - t0);
    h50::Add(h50::kStreamCalls);
    if (d) {
      if (!native::g_touch[d.slot].chunks)
        h50::Add(h50::kStreamSame);
      native::g_touch[d.slot].chunks |= before;
    }
    return;
  }
  native::SetStreamSource(native::DeviceAt(device), stream, vertex_buffer, offset, stride);
}

// void D3DDevice_SetIndices(D3DDevice*, D3DIndexBuffer*) [0x821DE438]
void D3DDevice_SetIndices_hook(u32 device, u32 index_buffer) {
  native::SetIndices(native::DeviceAt(device), index_buffer);
}

// void D3DDevice_SetVertexDeclaration(D3DDevice*, D3DVertexDeclaration*) [0x821D5060]
void D3DDevice_SetVertexDeclaration_hook(u32 device, u32 declaration) {
  native::SetVertexDeclaration(native::DeviceAt(device), declaration);
}

// void D3DDevice_SetViewport(D3DDevice*, const D3DVIEWPORT9*) [0x821F2090]
void D3DDevice_SetViewport_hook(u32 device, u32 viewport) {
  static std::atomic<int8_t> vplog_latch{0};  // port 459: latched without a guard
  const bool vplog = ::rex::LatchedFlag(vplog_latch, [&] { return bool(REXCVAR_GET(katamari_diag_viewport_log_s) > 0); });
  const auto *v = vplog ? GuestPtr<const be_u32>(viewport) : nullptr;
  if (v && ViewportLogOn(u32(v[2]) <= 300 || u32(v[3]) <= 300)) [[unlikely]] {
      RGPU_INFO("[vplog] SetViewport(struct {:08X}): {} {} {} {} z {} {}", viewport, u32(v[0]), u32(v[1]), u32(v[2]),
                u32(v[3]), std::bit_cast<float>(u32(v[4])), std::bit_cast<float>(u32(v[5])));
    native::SetViewport(native::DeviceAt(device), viewport);
    ViewportLogAfter("SetViewport", device);
    return;
  }
  native::SetViewport(native::DeviceAt(device), viewport);
}

// void D3D::SetViewport(D3DDevice*, float X, float Y, float Width, float Height,
//     float MinZ, float MaxZ) [0x821F2110]
void D3D_SetViewport_hook(u32 device, float x, float y, float width, float height, float min_z,
                          float max_z) {
  static std::atomic<int8_t> vplog_latch{0};  // port 459: latched without a guard
  const bool vplog = ::rex::LatchedFlag(vplog_latch, [&] { return bool(REXCVAR_GET(katamari_diag_viewport_log_s) > 0); });
  if (vplog && ViewportLogOn(width <= 300.0f || height <= 300.0f)) [[unlikely]] {
    RGPU_INFO("[vplog] D3D::SetViewport(floats): {} {} {} {} z {} {}", x, y, width, height, min_z, max_z);
    native::SetViewport(native::DeviceAt(device), x, y, width, height, min_z, max_z);
    ViewportLogAfter("D3D::SetViewport", device);
    return;
  }
  native::SetViewport(native::DeviceAt(device), x, y, width, height, min_z, max_z);
}

// void D3DDevice_SetScissorRect(D3DDevice*, const RECT*) [0x821F2368]
void D3DDevice_SetScissorRect_hook(u32 device, mapped_u32 rect) {
  if (!rect)
    return;
  static std::atomic<int8_t> vplog_latch{0};  // port 459: latched without a guard
  const bool vplog = ::rex::LatchedFlag(vplog_latch, [&] { return bool(REXCVAR_GET(katamari_diag_viewport_log_s) > 0); });
  const bool log = vplog && ViewportLogOn(!(u32(rect[0]) == 0 && u32(rect[1]) == 0 &&
                                            ((u32(rect[2]) == 65535 && u32(rect[3]) == 65535) ||
                                             (u32(rect[2]) == 1280 && u32(rect[3]) == 720))));
  if (log) [[unlikely]]
    RGPU_INFO("[vplog] SetScissorRect: {} {} {} {}", i32(u32(rect[0])), i32(u32(rect[1])), i32(u32(rect[2])),
              i32(u32(rect[3])));
  native::SetScissorRect(native::DeviceAt(device), i32(u32(rect[0])), i32(u32(rect[1])),
                         i32(u32(rect[2])), i32(u32(rect[3])));
  if (log) [[unlikely]]
    ViewportLogAfter("SetScissorRect", device);
}

// void D3D::SetSurfaceClip(CDevice*, int, int, int, int) [0x821F2460]: the
// window scissor and per-tile clip packets, nothing else.
void D3D_SetSurfaceClip_hook(u32 /*device*/, u32, u32, u32, u32) {}

// void D3DDevice_SetRenderTarget(D3DDevice*, DWORD Index, D3DSurface*) [0x82248BD0]
void D3DDevice_SetRenderTarget_hook(u32 device, u32 index, u32 surface) {
  NoteSurfaceHeader(surface);  // blur-nx (2026-11-10, port 76; its key 215: blur_renut_stack_surface_headers)
  native::SetRenderTarget(native::DeviceAt(device), index, surface);
}

// void D3DDevice_SetDepthStencilSurface(D3DDevice*, D3DSurface*) [0x82248FB0]
void D3DDevice_SetDepthStencilSurface_hook(u32 device, u32 surface) {
  NoteSurfaceHeader(surface);  // blur-nx (2026-11-10, port 76; its key 215: blur_renut_stack_surface_headers)
  native::SetDepthStencilSurface(native::DeviceAt(device), surface);
}

// void D3D::SetSurfaceInfo(CDevice*, D3DSurface*) [0x82248F20]
void D3D_SetSurfaceInfo_hook(u32 device, u32 surface) {
  native::SetSurfaceInfo(native::DeviceAt(device), surface);
}

// void D3DDevice_SetPredication(D3DDevice*, DWORD PredicationMask) [0x821F9A48]
void D3DDevice_SetPredication_hook(u32 device, u32 mask) {
  native::SetPredication(native::DeviceAt(device), mask);
}

// void D3DDevice_SetCommandBufferPredication(D3DDevice*, DWORD TilePredication,
//     DWORD RunPredication) [0x826411C0]
void D3DDevice_SetCommandBufferPredication_hook(u32 device, u32 tile_predication,
                                                u32 run_predication) {
  native::SetCommandBufferPredication(native::DeviceAt(device), tile_predication,
                                      run_predication);
}

// void D3DDevice_SetShaderGPRAllocation(D3DDevice*, DWORD Flags,
//     DWORD VertexShaderCount, DWORD PixelShaderCount) [0x821EFD38]
void D3DDevice_SetShaderGPRAllocation_hook(u32 device, u32 flags, u32 vertex_count,
                                           u32 pixel_count) {
  native::SetShaderGPRAllocation(native::DeviceAt(device), flags, vertex_count, pixel_count);
}

// void D3D::CleanupGprAllocationSetup(CDevice*) [0x82637208]
void D3D_CleanupGprAllocationSetup_hook(u32 device) {
  native::CleanupGprAllocationSetup(native::DeviceAt(device));
}

// void D3DDevice_SetScreenExtentQueryMode(D3DDevice*, D3DSCREENEXTENTQUERYMODE)
// [0x826414C0]
void D3DDevice_SetScreenExtentQueryMode_hook(u32 device, u32 mode) {
  native::SetScreenExtentQueryMode(native::DeviceAt(device), mode);
}

// void D3DDevice_UnsetAll(D3DDevice*) [0x82634C10]
void D3DDevice_UnsetAll_hook(u32 device) {
  ClearJ2TexCacheAll();
  native::UnsetAll(native::DeviceAt(device));
}

// void D3D::ResetAllState(CDevice*, BOOL) [0x82255C98]
void D3D_ResetAllState_hook(u32 device, u32 /*skip_packets*/) {
  ClearJ2TexCacheAll();
  native::ResetAllState(native::DeviceAt(device));
}

// void D3D::InvalidateConstants(D3DDevice*) [0x82634B90]
void D3D_InvalidateConstants_hook(u32 device) {
  native::InvalidateConstants(native::DeviceAt(device));
}

// void D3DDevice_BlockUntilIdle(D3DDevice*) [0x82640010] (IDA: the second
// D3D::InvalidateConstants): waits for the device's current fence (N&B calls
// it before releasing a device).
void D3DDevice_BlockUntilIdle_hook(u32 device) {
  native::InvalidateConstantsAndWait(native::DeviceAt(device));
}

// juiced2-nx: void* D3DDevice_GpuBeginShaderConstantF4(D3DDevice*, DWORD Type, DWORD Start, DWORD Count)
// [0x82397038]: Juiced 2 loads all VS/PS float constants through this helper (from sub_822D75F8 /
// sub_822D77F8) instead of SetVertexShaderConstantF / SetPixelShaderConstantF, so the game's
// constants only went to its Xenos ring packet while device->m_Constants stayed zeroed. Hand out
// the slot inside m_Constants directly (16-byte aligned for stvx128) and mark its dirty groups.
// Fast O(1) raw hook: d.Dirty(word, mask) already updates m_Pending[word] + TouchLogged, avoiding
// redundant GuestPtr lookups, bit-by-bit loops, and per-call atomic fetch_add RMWs.
[[gnu::always_inline]] inline u32 D3DDevice_GpuBeginShaderConstantF4_fast(
    u32 device_va, u32 constant_type, u32 start, u32 count) {
  native::Device d = native::DeviceAt(device_va);
  if (!d || constant_type > 1u || count == 0u || start >= 256u || start + count > 256u) [[unlikely]] {
    static u32 skipped = 0;
    if (skipped < 8u) {
      ++skipped;
      RGPU_WARN("[juiced2] GpuBeginShaderConstantF4 fallback: dev={:08X} type={} start={} count={}",
                device_va, constant_type, start, count);
    }
    return 0u;
  }
  const u32 g0 = start >> 2;
  const u32 g1 = (start + count - 1u) >> 2;
  const u32 nbits = g1 - g0 + 1u;
  const uint64_t mask = (nbits >= 64u ? ~0ull : ((uint64_t(1) << nbits) - 1ull)) << (63u - g1);
  d.Dirty(constant_type, mask);
  const u32 base_off = constant_type ? (0x480u + 0x1300u) : (0x480u + 0x300u);
  return device_va + base_off + start * 16u;
}

} // namespace

// blur-nx (2026-11-10/11, port 76; its key 213: blur_renut_occlusion_queries): D3DQuery_GetData's answer. Renut runs no
// GPU packets, so the counts an occlusion query waits for never come: under Renut, Issue(END) leaves the sample blocks
// as they were (zeros, then whatever the memory held) and GetData said "not ready" to every query for ever, so whatever
// a game hides by a query was never drawn (Blur's light glows, the tail lights' red glow). AnswerOcclusionQuery, called
// before the game's own GetData runs, writes into every block of an issued occlusion query what the reference's GPU
// writes at the ZPASS event (the SDK's command_processor.cpp, ExecutePacketType3_EVENT_WRITE_ZPD): the block zeroed,
// Total_A and ZPass_A = 1000 samples passed (little-endian, as the GPU writes them), and clears the issue's fence word,
// which GetData compares with the GPU's read pointer: the counts are in.
// The query object as XDK 2.0.11164's GetData reads it (blur-nx, sub_8224CD70; D3DQuery_Issue is sub_8224CAE8, the two
// functions holding the 0xFFFFFEED sentinel): type 9 (occlusion) at +4, issued (bit 0x40) in the byte at +20, the fence
// at +24, up to 30 sample-block pointers from +28 and their number at +148, 64-byte blocks (END counts at +0, BEGIN at
// +32). A game at another XDK checks its own GetData against this before it registers it.
// Not hooked in the base: Beautiful Katamari's XDK 2.0.5632 image links no D3DQuery_Issue / GetData (no instruction or
// data word of it holds 0xFFFFFEED). A game whose image has GetData adds RENUT_D3DQUERY_GETDATA_HOOK(sub_<address>) to
// the hook list below (or calls AnswerOcclusionQuery from a GetData hook of its own), and runs post-codegen again
// (tools/post_codegen.py: direct_calls.py --redo) so GetData's callers go through the hooked entry.
namespace renut::gpu::native {
namespace {
constexpr u32 kQueryFakeSamples = 1000;  // the SDK's query_occlusion_fake_sample_count
u32 QueryBe(const u8 *p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | u32(p[3]); }
void QueryLe(u8 *p, u32 v) {
  p[0] = u8(v);
  p[1] = u8(v >> 8);
  p[2] = u8(v >> 16);
  p[3] = u8(v >> 24);
}
}  // namespace

// blur-nx (2026-11-11, port 76; its key 213): a query block's physical address as the game's GetData forms it from a
// pointer at query +28: (p & 0x1FFFFFFF) + (((p >> 20) + 0x200) & 0x1000), read through the 0xC0000000 mapping. A
// pointer in the 0xE0000000 range (Blur's blocks: E6D8DFC0) is a page further on (the console's 4 KB offset of that
// range). Answers written at the pointer's own page were never read: GetData read the sentinel there and said not ready.
u32 QueryBlockPhysical(u32 p) { return (p & 0x1FFFFFFFu) + ((((p >> 20) + 0x200u) & 0x1000u)); }

// Port 395 (Gears-NX, StevensND/Gears-NX 1.0.0, 2026-11-20; renut_occlusion_real, off): real occlusion queries. A game
// that culls by occlusion queries (Gears' UE3 culls nearly everything it draws by them) read "1000 samples passed" for
// every one, so nothing behind a wall was ever culled. With this on (deko3d), the game's D3DQuery_Issue (a port's
// RENUT_D3DQUERY_ISSUE_HOOK) puts a samples-passed report of the GPU (DkCounter_SamplesPassed) into the render
// thread's stream at BEGIN and END, in order with the draws, into a ring of report pairs; AnswerOcclusionQuery (the
// port's RENUT_D3DQUERY_GETDATA_HOOK, blur_renut_occlusion_queries on) answers END minus BEGIN once the GPU has written
// both (each report's timestamp word, zeroed when its pair is handed out, no longer 0), and 1000 until then, as before:
// never a wait (UE3 spins on GetData until it is ready, so a query the GPU has not run yet reads visible instead of
// stalling the game on the GPU). Gears' console: 442,000 -> 317,000-335,000 draws a 10 s, GPU 28.5 -> 24.1 ms, render
// thread 23.2 -> 16.4 ms, 23 -> 26-27 fps; a picture change only in that culled primitives are not drawn, as on the 360.
// The query object's layout (the type at +4, the issued state, the fence, the blocks and their count) is the XDK's:
// this file's is Blur's XDK; Gears' 2.0.3529 had to change AnswerOcclusionQuery's offsets (its docs/gears-notes.md).
REXCVAR_DEFINE_BOOL(renut_occlusion_real, false, "Banjo/Renut",
                    "deko3d, with blur_renut_occlusion_queries and a port's D3DQuery_Issue and GetData hooks: occlusion "
                    "queries answered with the GPU's real count of samples passed when it is in by the time the game "
                    "asks (visible until then): primitives behind walls culled as on the 360 (Gears-NX: 23 -> 26-27 "
                    "fps). false: every query reads 1000 samples passed, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
constexpr u32 kOcclusionPairs = 4096;  // ~100 queries a frame: a pair is handed out again ~40 frames later
// Port 550 (fnxf_xiii-2, renut_edram_stencil): report pairs of the renderer's own draws inside an open query, after the
// query pairs in the same pool (OcclusionExcludeBeginLocked); a query pair keeps up to kExclusionsPerPair of them.
constexpr u32 kExcludePairs = 64, kExclusionsPerPair = 4;
std::unique_ptr<plume::RenderQueryPool> g_occlusion_pool;           // render thread
std::atomic<const volatile uint64_t *> g_occlusion_words{nullptr};  // its memory (CPU uncached), 2 words a report
std::atomic<bool> g_occlusion_pool_asked{false};
std::mutex g_occlusion_mutex;
struct OcclusionPair {
  u32 pair = 0;
  bool ended = false;
  // pgr3-nx (2026-12-01, OcclusionLatest): the ended pairs this query object had before, newest first. A game that
  // issues the same query every frame and reads it before issuing it again (PGR3's sun glare) would never find its
  // newest pair in: under Renut the render thread and the GPU run a frame or two behind the game.
  u32 older[3] = {};
  u32 older_count = 0;
  uint64_t begun_ns = 0;  // pgr3-nx: when the newest pair's BEGIN was issued (steady clock), for OcclusionLatest
};
std::unordered_map<u32, OcclusionPair> g_occlusion_queries;  // by query object; g_occlusion_mutex
u32 g_occlusion_next = 0;
std::atomic<uint64_t> g_occlusion_counts[4];  // answered with a count above 0, with 0, not in yet, without a pair
// pgr3-nx (2026-12-01): host samples per guest sample of each pair's draws (the render thread's
// g_occlusion_draw_ratio at its END; 0: no draw between, taken as 1).
std::atomic<float> g_occlusion_ratio[kOcclusionPairs];
// Port 550: each query pair's exclusions (the renderer's own draws while it was open: indices into the exclusion pairs);
// g_occlusion_mutex. Render thread: the open pair and the next exclusion pair.
struct OcclusionExclusions {
  u32 slot[kExclusionsPerPair] = {};
  u32 count = 0;
};
OcclusionExclusions g_occlusion_excl[kOcclusionPairs];
u32 g_occlusion_open_pair = UINT32_MAX;
u32 g_occlusion_excl_next = 0;
int32_t g_occlusion_excl_pending = -1;  // the exclusion pair begun and not ended (-1: none)
}  // namespace
bool g_occlusion_query_open = false;  // render thread: between a BEGIN and its END (draw.cpp keeps such draws)
float g_occlusion_draw_ratio = 0.0f;  // render thread: render/draw.cpp's BindTargets, inside a query (pgr3-nx)

bool RealOcclusionOn() {
#if defined(PLUME_DEKO3D)
  static const bool on = REXCVAR_GET(renut_occlusion_real) && IsDeko3D() && banjo::renut_gpu::OcclusionQueriesOn();
  return on;
#else
  return false;
#endif
}

namespace {
void OcclusionReportLocked(u32 index) {
#if defined(PLUME_DEKO3D)
  VideoState &s = State();
  // Through the record wrapper: with the deko3d command stage (port 251) the list is the stage's proxy (plume's own call
  // on it aborted deko3d at the first query in Gears-NX).
  if (s.command_list && g_occlusion_pool)
    banjo::renut_gpu::record::ReportCounter(s.command_list, g_occlusion_pool.get(), index, 2);  // DkCounter_SamplesPassed
#else
  (void)index;
#endif
}
}  // namespace

// D3DQuery_Issue(query, flags), on the game's thread, after the game's own: BEGIN (flags bit 2) hands the query a pair
// and queues its first report, END (bit 1) its second; the draws between went into the stream in between (the deferred
// Begin*Vertices ones are flushed first).
void NoteOcclusionIssue(u32 query, u32 flags) {
  if (!RealOcclusionOn())
    return;
  const u8 *q = GuestPtr<u8>(query);
  if (!q || QueryBe(q + 4) != 9 || !(flags & 3))
    return;
  const u32 device_va = QueryBe(q);
  if (IsRecordingCommandBuffer(device_va))
    return;
  const volatile uint64_t *words = g_occlusion_words.load(std::memory_order_acquire);
  if (!words) {
    if (!g_occlusion_pool_asked.exchange(true)) {
      render_thread::Queue([] {
        VideoState &s = State();
        g_occlusion_pool = s.device ? s.device->createQueryPool((kOcclusionPairs + kExcludePairs) * 2) : nullptr;
#if defined(PLUME_DEKO3D)
        if (g_occlusion_pool)
          g_occlusion_words.store(plume::Deko3DQueryPoolWords(g_occlusion_pool.get()), std::memory_order_release);
#endif
        RGPU_INFO("[renut] occlusion queries: a ring of {} report pairs {} (renut_occlusion_real)", kOcclusionPairs,
                  g_occlusion_pool ? "made" : "NOT made");
      });
    }
    return;
  }
  FlushDeferredVertices(device_va);
  u32 index;
  {
    std::lock_guard lock(g_occlusion_mutex);
    if (flags & 2) {  // BEGIN
      const u32 pair = g_occlusion_next++ % kOcclusionPairs;
      auto *w = const_cast<uint64_t *>(words) + size_t(pair) * 4;  // both reports' value and timestamp words
      w[0] = w[1] = w[2] = w[3] = 0;
      OcclusionPair next{pair, false};
      next.begun_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch()).count());
      // pgr3-nx (2026-12-01): the query's earlier pairs kept, newest first (OcclusionLatest); OcclusionSamples (Gears)
      // reads only the newest, as before.
      if (const auto it = g_occlusion_queries.find(query); it != g_occlusion_queries.end()) {
        const OcclusionPair &was = it->second;
        if (was.ended)
          next.older[next.older_count++] = was.pair;
        for (u32 i = 0; i < was.older_count && next.older_count < 3; ++i)
          next.older[next.older_count++] = was.older[i];
      }
      g_occlusion_queries[query] = next;
      g_occlusion_excl[pair].count = 0;  // port 550: the pair's exclusions start again
      index = pair * 2;
    } else {  // END
      const auto it = g_occlusion_queries.find(query);
      if (it == g_occlusion_queries.end() || it->second.ended)
        return;
      it->second.ended = true;
      index = it->second.pair * 2 + 1;
    }
  }
  const bool begin = (flags & 2) != 0;
  render_thread::Queue([index, begin] {
    OcclusionReportLocked(index);
    // pgr3-nx (2026-12-01): the units of the pair's count, from the targets its draws went to (BindTargets).
    if (begin)
      g_occlusion_draw_ratio = 0.0f;
    else
      g_occlusion_ratio[index / 2].store(g_occlusion_draw_ratio, std::memory_order_release);
    g_occlusion_query_open = begin;
    g_occlusion_open_pair = begin ? index / 2 : UINT32_MAX;  // port 550: the pair the renderer's own draws are taken off
  });
}

// Port 550 (fnxf_xiii-2, renut_edram_stencil; gpu/occlusion_count_rule.h): the renderer's own samples inside a query
// pair (its exclusions' report pairs); false while any of them is not written yet.
bool PairOwnSamples(u32 pair, const volatile uint64_t *words, uint64_t &own) {
  own = 0;
  OcclusionExclusions excl;
  {
    std::lock_guard lock(g_occlusion_mutex);
    excl = g_occlusion_excl[pair % kOcclusionPairs];
  }
  for (u32 i = 0; i < excl.count && i < kExclusionsPerPair; ++i) {
    const volatile uint64_t *w = words + size_t(kOcclusionPairs + excl.slot[i] % kExcludePairs) * 4;
    if (!w[1] || !w[3])
      return false;
    own += OcclusionOwnSamples(w[0], w[2]);
  }
  return true;
}

// Port 550 (renut_edram_stencil, render/draw.cpp EdramStencilFromColourLocked): render thread, State().mutex held. The
// renderer's own draws between these two, while a game query is open, are kept out of its count: a pair of reports of
// their own around them, taken off the query's when it is answered. Nothing while no query is open.
void OcclusionExcludeBeginLocked() {
  g_occlusion_excl_pending = -1;
  if (!RealOcclusionOn() || !g_occlusion_query_open || g_occlusion_open_pair >= kOcclusionPairs)
    return;
  const volatile uint64_t *words = g_occlusion_words.load(std::memory_order_acquire);
  if (!words)
    return;
  const u32 e = g_occlusion_excl_next++ % kExcludePairs;
  auto *w = const_cast<uint64_t *>(words) + size_t(kOcclusionPairs + e) * 4;
  w[0] = w[1] = w[2] = w[3] = 0;
  OcclusionReportLocked((kOcclusionPairs + e) * 2);
  g_occlusion_excl_pending = int32_t(e);
}

void OcclusionExcludeEndLocked() {
  if (g_occlusion_excl_pending < 0)
    return;
  const u32 e = u32(g_occlusion_excl_pending);
  g_occlusion_excl_pending = -1;
  OcclusionReportLocked((kOcclusionPairs + e) * 2 + 1);
  if (g_occlusion_open_pair >= kOcclusionPairs)
    return;
  std::lock_guard lock(g_occlusion_mutex);
  OcclusionExclusions &x = g_occlusion_excl[g_occlusion_open_pair];
  if (x.count < kExclusionsPerPair) {
    x.slot[x.count++] = e;
  } else {
    static std::atomic<bool> told{false};
    if (!told.exchange(true))
      RGPU_INFO("[renut] occlusion queries: more than {} renderer draws in one query: the rest counted as the game's "
                "(renut_edram_stencil)", kExclusionsPerPair);
  }
}

// pgr3-nx (2026-12-01, the user: "please fix the sun glare"; renut_occlusion_real): the newest of a query object's
// pairs (its last BEGIN / END, then up to three before it) that the GPU has written both reports of, its count in
// guest samples (divided by g_occlusion_ratio: the render scale squared and the host's samples per pixel over the
// guest's). Unlike OcclusionSamples (Gears: the newest pair or visible), a game reading a query each frame before it
// issues it again gets a count a frame or two old.
// The answer (d3d_native.h OcclusionAnswer): kOcclusionIn with the count; kOcclusionPending while the query was issued
// under a second ago and no pair is in (a GetData hook answers "not ready", S_FALSE, as the console's D3D does while its
// GPU has not written the counts); kOcclusionNever for a query never issued (the console's GetData then sums blocks
// holding no counts: S_OK, 0 samples; PGR3's glare issues a query only after a GetData that said S_OK, so answering
// S_FALSE there stopped every glare query for good: Ryujinx run ryuglare4); kOcclusionStale when it has been pending
// for a second (a GPU that writes no reports: the hook answers as without real queries); kOcclusionOff.
int OcclusionLatest(u32 query, u32 &samples) {
  if (!RealOcclusionOn())
    return kOcclusionOff;
  const volatile uint64_t *words = g_occlusion_words.load(std::memory_order_acquire);
  if (!words)
    return kOcclusionNever;  // the pool is being made: its first query is issued after this answer
  u32 pairs[4];
  u32 count = 0;
  bool known = false;
  uint64_t begun_ns = 0;
  {
    std::lock_guard lock(g_occlusion_mutex);
    const auto it = g_occlusion_queries.find(query);
    if (it != g_occlusion_queries.end()) {
      known = true;
      begun_ns = it->second.begun_ns;
      if (it->second.ended)
        pairs[count++] = it->second.pair;
      for (u32 i = 0; i < it->second.older_count; ++i)
        pairs[count++] = it->second.older[i];
    }
  }
  bool in = false;
  for (u32 i = 0; i < count && !in; ++i) {
    const volatile uint64_t *w = words + size_t(pairs[i]) * 4;
    if (!w[1] || !w[3])
      continue;
    const uint64_t a = w[0], b = w[2];
    if (b < a)
      continue;
    uint64_t own = 0;  // port 550: the renderer's own draws inside it
    if (!PairOwnSamples(pairs[i], words, own))
      continue;
    float ratio = g_occlusion_ratio[pairs[i]].load(std::memory_order_acquire);
    if (!(ratio > 0.0f))
      ratio = 1.0f;
    samples = u32(std::min(double(OcclusionGameSamples(a, b, own)) / double(ratio) + 0.5, double(0xFFFFFFFFu)));
    g_occlusion_counts[samples ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    in = true;
  }
  int answer = kOcclusionIn;
  if (!in) {
    const uint64_t now_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch()).count());
    answer = !known ? kOcclusionNever : now_ns - begun_ns < 1'000'000'000ull ? kOcclusionPending : kOcclusionStale;
    g_occlusion_counts[answer == kOcclusionPending ? 2 : 3].fetch_add(1, std::memory_order_relaxed);
  }
  static std::atomic<uint32_t> calls{0};
  const uint32_t n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 4 || n % 2000 == 0)
    RGPU_INFO("[renut] occlusion queries (renut_occlusion_real, OcclusionLatest), so far: {} with the GPU's count ({} "
              "of them 0 samples), {} not in yet, {} never issued or stale; this one {:08X}: {}",
              g_occlusion_counts[0].load() + g_occlusion_counts[1].load(), g_occlusion_counts[1].load(),
              g_occlusion_counts[2].load(), g_occlusion_counts[3].load(), query,
              in ? fmt::format("{} samples", samples)
                 : std::string(answer == kOcclusionPending ? "not in yet"
                               : answer == kOcclusionNever ? "never issued" : "stale"));
  return answer;
}

// The samples GetData reads for an issued query: the GPU's count once both reports are in, else the fallback.
u32 OcclusionSamples(u32 query, u32 fallback) {
  if (!RealOcclusionOn())
    return fallback;
  const volatile uint64_t *words = g_occlusion_words.load(std::memory_order_acquire);
  u32 pair = 0;
  bool have = false;
  {
    std::lock_guard lock(g_occlusion_mutex);
    const auto it = g_occlusion_queries.find(query);
    if (it != g_occlusion_queries.end() && it->second.ended) {
      pair = it->second.pair;
      have = true;
    }
  }
  u32 samples = fallback;
  if (!have || !words) {
    g_occlusion_counts[3].fetch_add(1, std::memory_order_relaxed);
  } else {
    const volatile uint64_t *w = words + size_t(pair) * 4;
    uint64_t own = 0;  // port 550: the renderer's own draws inside it
    if (w[1] && w[3] && PairOwnSamples(pair, words, own)) {
      const uint64_t a = w[0], b = w[2];
      samples = b >= a ? u32(std::min<uint64_t>(OcclusionGameSamples(a, b, own), 0xFFFFFFFFull)) : fallback;
      g_occlusion_counts[samples ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    } else {
      g_occlusion_counts[2].fetch_add(1, std::memory_order_relaxed);
    }
  }
  static std::atomic<uint32_t> calls{0};
  if ((calls.fetch_add(1, std::memory_order_relaxed) + 1) % 5000 == 0)
    RGPU_INFO("[renut] occlusion queries (renut_occlusion_real), so far: {} answered with the GPU's count ({} of them 0 "
              "samples: culled), {} not in yet (visible), {} without a pair (visible)",
              g_occlusion_counts[0].load() + g_occlusion_counts[1].load(), g_occlusion_counts[1].load(),
              g_occlusion_counts[2].load(), g_occlusion_counts[3].load());
  return samples;
}

bool AnswerOcclusionQuery(u32 query) {
  if (!banjo::renut_gpu::OcclusionQueriesOn())
    return false;
  u8 *q = GuestPtr<u8>(query);
  // XDK 11164+ sets bit 0x40 of q[20] on Issue(END); XDK 5632 (Juiced 2) sets q[16] = 1 instead.
  if (!q || QueryBe(q + 4) != 9 || (!(q[20] & 0x40) && q[16] != 1))
    return false;
  const u32 blocks = std::min<u32>(QueryBe(q + 148), 30);
  // Port 395 (Gears-NX): the GPU's count in the first block and 0 in the rest with renut_occlusion_real; off, 1000 in
  // every block, as before.
  const bool real = RealOcclusionOn();
  u32 samples = real ? OcclusionSamples(query, kQueryFakeSamples) : kQueryFakeSamples;
  bool answered = false;
  for (u32 i = 0; i < blocks; ++i) {
    const u32 pointer = QueryBe(q + 28 + 4 * i);
    if (!pointer)
      continue;
    // Every issued query, not only blocks holding the sentinel (under Renut they hold zeros or leftover memory): the
    // reference's answer for every query is 1000 passed.
    u8 *block = GuestPhysicalPtr<u8>(QueryBlockPhysical(pointer));
    std::memset(block, 0, 64);
    QueryLe(block + 0, samples);   // Total_A
    QueryLe(block + 16, samples);  // ZPass_A
    if (real)
      samples = 0;  // port 395: the later blocks add nothing (the count is the first block's)
    answered = true;
  }
  if (answered) {
    std::memset(q + 24, 0, 4);
    static uint32_t logged = 0;
    if (logged++ < 4)
      RGPU_INFO("[renut] occlusion query {:08X}: {} block(s) answered with {} samples passed, as the reference's GPU "
                "does (blur_renut_occlusion_queries)", query, blocks, kQueryFakeSamples);
  }
  return answered;
}
}  // namespace renut::gpu::native

// blur-nx (2026-11-10/11, port 76; its key 213): D3DQuery_GetData(query, data, size, flags) at the game's own address:
// the answer above, then the game's GetData (its __imp__), whose result the game gets. Under the emulated renderer the
// game's GetData alone (BANJO_RENUT_HOOK). One line in the hook list: RENUT_D3DQUERY_GETDATA_HOOK(sub_8224CD70);
// (blur-nx's address; the base registers none, see AnswerOcclusionQuery).
#define RENUT_D3DQUERY_GETDATA_HOOK(subroutine)                                                                   \
  REX_IMPORT(__imp__##subroutine, renut_query_get_data_original_##subroutine, u32(u32, u32, u32, u32));          \
  static u32 renut_query_get_data_##subroutine(u32 query, u32 data, u32 size, u32 flags) {                        \
    ::renut::gpu::native::AnswerOcclusionQuery(query);                                                            \
    return renut_query_get_data_original_##subroutine(query, data, size, flags);                                  \
  }                                                                                                               \
  BANJO_RENUT_HOOK(subroutine, renut_query_get_data_##subroutine)

// Port 395 (Gears-NX; renut_occlusion_real): a port's D3DQuery_Issue (the device at query +0, flags bit 2 BEGIN, bit 1
// END), the game's own first, then the query's report into the render thread's stream. One line in the hook list:
// RENUT_D3DQUERY_ISSUE_HOOK(sub_82242AC0); (Gears' address; the base registers none).
#define RENUT_D3DQUERY_ISSUE_HOOK(subroutine)                                                                     \
  REX_IMPORT(__imp__##subroutine, renut_query_issue_original_##subroutine, void(u32, u32));                       \
  static void renut_query_issue_##subroutine(u32 query, u32 flags) {                                              \
    renut_query_issue_original_##subroutine(query, flags);                                                        \
    ::renut::gpu::native::NoteOcclusionIssue(query, flags);                                                       \
  }                                                                                                               \
  BANJO_RENUT_HOOK(subroutine, renut_query_issue_##subroutine)

// Port 629 (nier-nx dc28b744, 2026-12-08; LoLrD/nier-nx): the XDK's D3DDevice_GpuLoadShaderConstantF4Pointer(device,
// pixel, start, count, constant buffer, offset in vectors) loads a shader's float constants from a constant buffer by a
// LOAD_ALU_CONSTANT packet the game's own code writes into its ring, past every SetShaderConstantF: Renut never saw them
// (NieR's sky, many of its materials and every effect pass drew with the constants before). At the game's own address the
// constants are copied from the buffer (its data address at +24, as a vertex buffer's) into the device's m_Constants and
// their groups marked in m_Pending, as SetVertexShaderConstantF / SetPixelShaderConstantF do. Hardened: at most 256
// registers, the device, the buffer and its data checked. renut_gpu_load_shader_constants = false: the game's own
// function, as before. One line in the hook list: RENUT_GPU_LOAD_SHADER_CONSTANTS_HOOK(sub_8260C7D0); (NieR's address;
// the base registers none: Katamari does not call it).
REXCVAR_DEFINE_BOOL(renut_gpu_load_shader_constants, true, "Renut",
                    "A port's D3DDevice_GpuLoadShaderConstantF4Pointer (RENUT_GPU_LOAD_SHADER_CONSTANTS_HOOK) copies "
                    "the constants into the device as SetShaderConstantF does (nier-nx). false: the game's own "
                    "function, whose ring packet Renut does not read")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
namespace renut::gpu::native {
bool GpuLoadShaderConstantsOn() {
  static const bool on = REXCVAR_GET(renut_gpu_load_shader_constants);
  return on;
}
void GpuLoadShaderConstantF4Pointer(u32 device_va, u32 pixel, u32 start, u32 count, u32 buffer_va, u32 offset) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  const auto *buffer = GuestPtr<const be_u32>(buffer_va);
  if (!device || !buffer || !count || start >= 256)
    return;
  count = std::min(count, 256u - start);
  const u32 data_va = u32(buffer[6]) + offset * 16;
  const auto *data = GuestPtr<const u8>(data_va);
  if (!data)
    return;
  auto *registers = pixel ? device->m_Constants.PixelShaderF : device->m_Constants.VertexShaderF;
  std::memcpy(registers[start], data, size_t(count) * 16);
  uint64_t mask = 0;
  for (u32 group = start >> 2; group <= (start + count - 1) >> 2; ++group)
    mask |= uint64_t(1) << (63 - group);
  device->m_Pending[pixel ? 1 : 0] = uint64_t(device->m_Pending[pixel ? 1 : 0]) | mask;
  static uint32_t logged = 0;
  if (logged++ < 4)
    RGPU_INFO("[renut] GpuLoadShaderConstantF4Pointer: {} constants {}-{} from {:08X} (renut_gpu_load_shader_constants)",
              pixel ? "pixel" : "vertex", start, start + count - 1, data_va);
}
}  // namespace renut::gpu::native
#define RENUT_GPU_LOAD_SHADER_CONSTANTS_HOOK(subroutine)                                                           \
  REX_IMPORT(__imp__##subroutine, renut_gpu_load_constants_original_##subroutine,                                 \
             void(u32, u32, u32, u32, u32, u32));                                                                \
  static void renut_gpu_load_constants_##subroutine(u32 device, u32 pixel, u32 start, u32 count, u32 buffer,        \
                                                    u32 offset) {                                                   \
    if (::renut::gpu::native::GpuLoadShaderConstantsOn()) {                                                         \
      ::renut::gpu::native::GpuLoadShaderConstantF4Pointer(device, pixel, start, count, buffer, offset);            \
      return;                                                                                                       \
    }                                                                                                               \
    renut_gpu_load_constants_original_##subroutine(device, pixel, start, count, buffer, offset);                    \
  }                                                                                                                 \
  BANJO_RENUT_HOOK(subroutine, renut_gpu_load_constants_##subroutine)

// Render states, by their index in N&B's table (off_82E506F0).
BANJO_RENUT_HOOK(sub_82386B30, SetRenderStateHook<10>);  // D3DDevice_SetRenderState_ZEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386BA0, SetRenderStateHook<11>);  // D3DDevice_SetRenderState_ZFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386B70, SetRenderStateHook<12>);  // D3DDevice_SetRenderState_ZWriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386410, SetRenderStateHook<13>);  // D3DDevice_SetRenderState_FillMode (juiced2-nx)
BANJO_RENUT_HOOK(sub_823863E0, SetRenderStateHook<14>);  // D3DDevice_SetRenderState_CullMode (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386478, SetRenderStateHook<15>);  // D3DDevice_SetRenderState_AlphaBlendEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386808, SetRenderStateHook<16>);  // D3DDevice_SetRenderState_SeparateAlphaBlendEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386938, SetRenderStateHook<17>);  // D3DDevice_SetRenderState_BlendFactor (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386598, SetRenderStateHook<18>);  // D3DDevice_SetRenderState_SrcBlend (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386628, SetRenderStateHook<19>);  // D3DDevice_SetRenderState_DestBlend (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386508, SetRenderStateHook<20>);  // D3DDevice_SetRenderState_BlendOp (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386728, SetRenderStateHook<21>);  // D3DDevice_SetRenderState_SrcBlendAlpha (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386798, SetRenderStateHook<22>);  // D3DDevice_SetRenderState_DestBlendAlpha (juiced2-nx)
BANJO_RENUT_HOOK(sub_823866B8, SetRenderStateHook<23>);  // D3DDevice_SetRenderState_BlendOpAlpha (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386440, SetRenderStateHook<24>);  // D3DDevice_SetRenderState_AlphaTestEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_823868A0, SetRenderStateHook<25>);  // D3DDevice_SetRenderState_AlphaRef (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386908, SetRenderStateHook<26>);  // D3DDevice_SetRenderState_AlphaFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386BD8, SetRenderStateHook<27>);  // D3DDevice_SetRenderState_StencilEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386C18, SetRenderStateHook<28>);  // D3DDevice_SetRenderState_TwoSidedStencilMode (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386C80, SetRenderStateHook<29>);  // D3DDevice_SetRenderState_StencilFail (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386CB8, SetRenderStateHook<30>);  // D3DDevice_SetRenderState_StencilZFail (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386CF0, SetRenderStateHook<31>);  // D3DDevice_SetRenderState_StencilPass (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386C50, SetRenderStateHook<32>);  // D3DDevice_SetRenderState_StencilFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386DF0, SetRenderStateHook<33>);  // D3DDevice_SetRenderState_StencilRef (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E10, SetRenderStateHook<34>);  // D3DDevice_SetRenderState_StencilMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E30, SetRenderStateHook<35>);  // D3DDevice_SetRenderState_StencilWriteMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386D50, SetRenderStateHook<36>);  // D3DDevice_SetRenderState_CCWStencilFail (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386D88, SetRenderStateHook<37>);  // D3DDevice_SetRenderState_CCWStencilZFail (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386DC0, SetRenderStateHook<38>);  // D3DDevice_SetRenderState_CCWStencilPass (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386D20, SetRenderStateHook<39>);  // D3DDevice_SetRenderState_CCWStencilFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E50, SetRenderStateHook<40>);  // D3DDevice_SetRenderState_CCWStencilRef (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E70, SetRenderStateHook<41>);  // D3DDevice_SetRenderState_CCWStencilMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E90, SetRenderStateHook<42>);  // D3DDevice_SetRenderState_CCWStencilWriteMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386EB0, SetRenderStateHook<43>);  // D3DDevice_SetRenderState_ClipPlaneEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_823871E8, SetRenderStateHook<44>);  // D3DDevice_SetRenderState_PointSize (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387248, SetRenderStateHook<45>);  // D3DDevice_SetRenderState_PointSizeMin (juiced2-nx)
BANJO_RENUT_HOOK(sub_823871D8, SetRenderStateHook<46>);  // D3DDevice_SetRenderState_PointSpriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_823872A0, SetRenderStateHook<47>);  // D3DDevice_SetRenderState_PointSizeMax (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387088, SetRenderStateHook<48>);  // D3DDevice_SetRenderState_MultiSampleAntiAlias (juiced2-nx)
BANJO_RENUT_HOOK(sub_823870B8, SetRenderStateHook<49>);  // D3DDevice_SetRenderState_MultiSampleMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386F00, SetRenderStateHook<50>);  // D3DDevice_SetRenderState_ScissorTestEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386F18, SetRenderStateHook<51>);  // D3DDevice_SetRenderState_SlopeScaleDepthBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386FE0, SetRenderStateHook<52>);  // D3DDevice_SetRenderState_DepthBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_823870D8, SetRenderStateHook<53>);  // D3DDevice_SetRenderState_ColorWriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387118, SetRenderStateHook<54>);  // D3DDevice_SetRenderState_ColorWriteEnable1 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387158, SetRenderStateHook<55>);  // D3DDevice_SetRenderState_ColorWriteEnable2 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387198, SetRenderStateHook<56>);  // D3DDevice_SetRenderState_ColorWriteEnable3 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823879D8, SetRenderStateHook<57>);  // D3DDevice_SetRenderState_TessellationMode (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387968, SetRenderStateHook<58>);  // D3DDevice_SetRenderState_MinTessellationLevel (juiced2-nx)
BANJO_RENUT_HOOK(sub_823879A0, SetRenderStateHook<59>);  // D3DDevice_SetRenderState_MaxTessellationLevel (juiced2-nx)
BANJO_RENUT_HOOK(sub_823872F8, SetRenderStateHook<60>);  // D3DDevice_SetRenderState_Wrap0 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387318, SetRenderStateHook<61>);  // D3DDevice_SetRenderState_Wrap1 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387340, SetRenderStateHook<62>);  // D3DDevice_SetRenderState_Wrap2 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387368, SetRenderStateHook<63>);  // D3DDevice_SetRenderState_Wrap3 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387390, SetRenderStateHook<64>);  // D3DDevice_SetRenderState_Wrap4 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823873B8, SetRenderStateHook<65>);  // D3DDevice_SetRenderState_Wrap5 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823873E0, SetRenderStateHook<66>);  // D3DDevice_SetRenderState_Wrap6 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387408, SetRenderStateHook<67>);  // D3DDevice_SetRenderState_Wrap7 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387428, SetRenderStateHook<68>);  // D3DDevice_SetRenderState_Wrap8 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387448, SetRenderStateHook<69>);  // D3DDevice_SetRenderState_Wrap9 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387470, SetRenderStateHook<70>);  // D3DDevice_SetRenderState_Wrap10 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387498, SetRenderStateHook<71>);  // D3DDevice_SetRenderState_Wrap11 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823874C0, SetRenderStateHook<72>);  // D3DDevice_SetRenderState_Wrap12 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823874E8, SetRenderStateHook<73>);  // D3DDevice_SetRenderState_Wrap13 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387510, SetRenderStateHook<74>);  // D3DDevice_SetRenderState_Wrap14 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387538, SetRenderStateHook<75>);  // D3DDevice_SetRenderState_Wrap15 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387658, SetRenderStateHook<76>);  // D3DDevice_SetRenderState_ViewportEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_823876A8, SetRenderStateHook<77>);  // D3DDevice_SetRenderState_HighPrecisionBlendEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387758, SetRenderStateHook<78>);  // D3DDevice_SetRenderState_HighPrecisionBlendEnable1 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387808, SetRenderStateHook<79>);  // D3DDevice_SetRenderState_HighPrecisionBlendEnable2 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823878B8, SetRenderStateHook<80>);  // D3DDevice_SetRenderState_HighPrecisionBlendEnable3 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387A10, SetRenderStateHook<81>);  // D3DDevice_SetRenderState_HalfPixelOffset (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387A48, SetRenderStateHook<82>);  // D3DDevice_SetRenderState_PrimitiveResetEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387A78, SetRenderStateHook<83>);  // D3DDevice_SetRenderState_PrimitiveResetIndex (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387AA0, SetRenderStateHook<84>);  // D3DDevice_SetRenderState_AlphaToMaskEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387AD0, SetRenderStateHook<85>);  // D3DDevice_SetRenderState_AlphaToMaskOffsets (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387B08, SetRenderStateHook<86>);  // D3DDevice_SetRenderState_GuardBand_X (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387B38, SetRenderStateHook<87>);  // D3DDevice_SetRenderState_GuardBand_Y (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387B68, SetRenderStateHook<88>);  // D3DDevice_SetRenderState_DiscardBand_X (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387B90, SetRenderStateHook<89>);  // D3DDevice_SetRenderState_DiscardBand_Y (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387C58, SetRenderStateHook<90>);  // D3DDevice_SetRenderState_HiStencilEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387C88, SetRenderStateHook<91>);  // D3DDevice_SetRenderState_HiStencilWriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387CB8, SetRenderStateHook<92>);  // D3DDevice_SetRenderState_HiStencilFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387CE8, SetRenderStateHook<93>);  // D3DDevice_SetRenderState_HiStencilRef (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387D08, SetRenderStateHook<94>);  // D3DDevice_SetRenderState_PresentInterval (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387D18, SetRenderStateHook<95>);  // D3DDevice_SetRenderState_PresentImmediateThreshold (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387BC0, SetRenderStateHook<96>);  // D3DDevice_SetRenderState_HiZEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387BF0, SetRenderStateHook<97>);  // D3DDevice_SetRenderState_HiZWriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386A58, SetRenderStateHook<98>);  // D3DDevice_SetRenderState_LastPixel (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386A90, SetRenderStateHook<99>);  // D3DDevice_SetRenderState_LineWidth (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386B00, SetRenderStateHook<100>);  // D3DDevice_SetRenderState_Buffer2Frames (juiced2-nx)

// Sampler states, by their index in N&B's table (off_82E50BD0).
BANJO_RENUT_HOOK(sub_82388478, SetSamplerStateHook<0>);  // D3DDevice_SetSamplerState_AddressU (juiced2-nx)
BANJO_RENUT_HOOK(sub_823884C8, SetSamplerStateHook<1>);  // D3DDevice_SetSamplerState_AddressV (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388518, SetSamplerStateHook<2>);  // D3DDevice_SetSamplerState_AddressW (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388408, SetSamplerStateHook<3>);  // D3DDevice_SetSamplerState_BorderColor (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387EC8, SetSamplerStateHook<4>);  // D3DDevice_SetSamplerState_MagFilter (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387D38, SetSamplerStateHook<5>);  // D3DDevice_SetSamplerState_MinFilter (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388058, SetSamplerStateHook<6>);  // D3DDevice_SetSamplerState_MipFilter (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388268, SetSamplerStateHook<7>);  // D3DDevice_SetSamplerState_MipMapLodBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388308, SetSamplerStateHook<8>);  // D3DDevice_SetSamplerState_MaxMipLevel (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388148, SetSamplerStateHook<9>);  // D3DDevice_SetSamplerState_MaxAnisotropy (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387FC0, SetSamplerStateHook<10>);  // D3DDevice_SetSamplerState_MagFilterZ (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387E30, SetSamplerStateHook<11>);  // D3DDevice_SetSamplerState_MinFilterZ (juiced2-nx)
BANJO_RENUT_HOOK(sub_823880B0, SetSamplerStateHook<12>);  // D3DDevice_SetSamplerState_SeparateZFilterEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388388, SetSamplerStateHook<13>);  // D3DDevice_SetSamplerState_MinMipLevel (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388568, SetSamplerStateHook<14>);  // D3DDevice_SetSamplerState_TrilinearThreshold (juiced2-nx)
BANJO_RENUT_HOOK(sub_823881C0, SetSamplerStateHook<15>);  // D3DDevice_SetSamplerState_AnisotropyBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_823885C0, SetSamplerStateHook<16>);  // D3DDevice_SetSamplerState_HGradientExpBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388618, SetSamplerStateHook<17>);  // D3DDevice_SetSamplerState_VGradientExpBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388670, SetSamplerStateHook<18>);  // D3DDevice_SetSamplerState_WhiteBorderColorW (juiced2-nx)
BANJO_RENUT_HOOK(sub_823886C8, SetSamplerStateHook<19>);  // D3DDevice_SetSamplerState_PointBorderEnable (juiced2-nx)

BANJO_RENUT_HOOK_RAW(sub_8238B6B8) {
  D3DDevice_SetTexture_hook(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
}
BANJO_RENUT_UNHOOKED_HOOK(sub_824A3D40, D3DDevice_SetTexture_hook);  // D3DDevice_SetTexture_Inline (not found in juiced2)
// juiced2-nx: SetStreamSource (sub_823888A8) LTCG-folded OffsetInBytes = 0.
BANJO_RENUT_HOOK_RAW(sub_823888A8) {
  D3DDevice_SetStreamSource_hook(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, 0u, ctx.r7.u32);
}
BANJO_RENUT_HOOK_RAW(sub_823889C0) {
  D3DDevice_SetIndices_hook(ctx.r3.u32, ctx.r4.u32);
}
BANJO_RENUT_UNHOOKED_HOOK(sub_824D4B48, D3DDevice_SetVertexDeclaration_hook);  // D3DDevice_SetVertexDeclaration (not found in juiced2)
BANJO_RENUT_HOOK(sub_82388828, D3DDevice_SetViewport_hook);  // D3DDevice_SetViewport (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386178, D3D_SetViewport_hook);  // D3D_SetViewport (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388728, D3DDevice_SetScissorRect_hook);  // D3DDevice_SetScissorRect (juiced2-nx)
BANJO_RENUT_HOOK(sub_82385E98, D3D_SetSurfaceClip_hook);  // D3D_SetSurfaceClip (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388A50, D3DDevice_SetRenderTarget_hook);  // D3DDevice_SetRenderTarget (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388DB8, D3DDevice_SetDepthStencilSurface_hook);  // D3DDevice_SetDepthStencilSurface (juiced2-nx)
BANJO_RENUT_HOOK(sub_82385E00, D3D_SetSurfaceInfo_hook);  // D3D_SetSurfaceInfo (juiced2-nx)
BANJO_RENUT_HOOK(sub_823938D0, D3DDevice_SetPredication_hook);  // D3DDevice_SetPredication (juiced2-nx)
BANJO_RENUT_UNHOOKED_HOOK_SHARED(sub_826411C0, D3DDevice_SetCommandBufferPredication_hook);  // D3DDevice_SetCommandBufferPredication  // katamari-nx: not hooked (D3DDevice_SetCommandBufferPredication: see SetPredication)
BANJO_RENUT_HOOK(sub_82392918, D3DDevice_SetShaderGPRAllocation_hook);  // D3DDevice_SetShaderGPRAllocation (juiced2-nx)
BANJO_RENUT_HOOK(sub_82391E00, D3D_CleanupGprAllocationSetup_hook);  // D3D_CleanupGprAllocationSetup (juiced2-nx)
BANJO_RENUT_HOOK(sub_823950E0, D3DDevice_SetScreenExtentQueryMode_hook);  // D3DDevice_SetScreenExtentQueryMode (juiced2-nx)
RENUT_D3DQUERY_GETDATA_HOOK(sub_82394C98);  // D3DQuery_GetData (juiced2-nx: fixes flashing spectators)
BANJO_RENUT_HOOK(sub_8238C440, D3DDevice_UnsetAll_hook);  // D3DDevice_UnsetAll (juiced2-nx)
BANJO_RENUT_HOOK(sub_8239DFF8, D3D_ResetAllState_hook);  // D3D_ResetAllState (juiced2-nx)
BANJO_RENUT_UNHOOKED_HOOK_SHARED(sub_82634B90, D3D_InvalidateConstants_hook);  // D3D_InvalidateConstants  // katamari-nx: not hooked (D3D_InvalidateConstants: ambiguous (0.65 / 0.61))
BANJO_RENUT_HOOK(sub_82391780, D3DDevice_BlockUntilIdle_hook);  // D3DDevice_BlockUntilIdle (juiced2-nx)
// Through a thunk (j_D3DDevice_SetRenderTarget 0x82636EC8).
BANJO_RENUT_UNHOOKED_HOOK(sub_82636EC8, D3DDevice_SetRenderTarget_hook);  // D3DDevice_SetRenderTarget_Thunk  // katamari-nx: not hooked (signature too weak or ambiguous (sub_8257F318 1.00, next 1.00))
BANJO_RENUT_UNHOOKED_HOOK(sub_82636ED0, D3DDevice_GetRenderTarget_hook);  // D3DDevice_GetRenderTarget  // katamari-nx: not hooked (signature too weak or ambiguous (sub_824B12B8 0.63, next 0.63))
BANJO_RENUT_UNHOOKED_HOOK(sub_82636F10, D3DDevice_GetDepthStencilSurface_hook);  // D3DDevice_GetDepthStencilSurface  // katamari-nx: not hooked (signature too weak or ambiguous (sub_824B12B8 0.69, next 0.69))
BANJO_RENUT_UNHOOKED_HOOK(sub_82636E40, D3DDevice_GetStreamSource_hook);  // D3DDevice_GetStreamSource  // katamari-nx: not hooked (signature too weak or ambiguous (sub_824DE100 0.56, next 0.42))
BANJO_RENUT_UNHOOKED_HOOK(sub_82244B18, D3DDevice_GetViewport_hook);  // D3DDevice_GetViewport  // katamari-nx: not hooked (signature too weak or ambiguous (sub_824DC1A0 0.20, next 0.11))
BANJO_RENUT_UNHOOKED_HOOK(sub_826370E8, D3DDevice_SetClipPlane_hook);  // D3DDevice_SetClipPlane  // katamari-nx: not hooked (signature too weak or ambiguous (sub_824D5048 0.34, next 0.33))
BANJO_RENUT_UNHOOKED_HOOK(sub_82637138, D3DDevice_SetVertexFetchConstant_hook);  // D3DDevice_SetVertexFetchConstant  // katamari-nx: not hooked (signature too weak or ambiguous (sub_824DE100 0.38, next 0.29))
BANJO_RENUT_UNHOOKED_HOOK(sub_824D4470, D3DDevice_SetVertexShaderConstantB_hook);  // D3DDevice_SetVertexShaderConstantB (not found in juiced2)
BANJO_RENUT_UNHOOKED_HOOK(sub_824D44D0, D3DDevice_SetPixelShaderConstantB_hook);  // D3DDevice_SetPixelShaderConstantB (not found in juiced2)
BANJO_RENUT_UNHOOKED_HOOK(sub_826374B0, D3DDevice_SetVertexShaderConstantI_hook);  // D3DDevice_SetVertexShaderConstantI  // katamari-nx: not hooked (signature too weak or ambiguous (sub_824D4588 0.33, next 0.33))
BANJO_RENUT_UNHOOKED_HOOK(sub_82637500, D3DDevice_SetPixelShaderConstantI_hook);  // D3DDevice_SetPixelShaderConstantI  // katamari-nx: not hooked (signature too weak or ambiguous (sub_824D4588 0.33, next 0.33))
BANJO_RENUT_UNHOOKED_HOOK(sub_8263ED90, D3DDevice_EndIndexedVertices_hook);  // D3DDevice_EndIndexedVertices  // katamari-nx: not hooked (signature too weak or ambiguous (sub_8255A1E8 0.63, next 0.31))

// Render state getters, by their index in N&B's table (off_82E506F0, field 0).
BANJO_RENUT_HOOK(sub_82386B68, GetRenderStateHook<10>);  // D3DDevice_GetRenderState_ZEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386BC8, GetRenderStateHook<11>);  // D3DDevice_GetRenderState_ZFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386B90, GetRenderStateHook<12>);  // D3DDevice_GetRenderState_ZWriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386430, GetRenderStateHook<13>);  // D3DDevice_GetRenderState_FillMode (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386400, GetRenderStateHook<14>);  // D3DDevice_GetRenderState_CullMode (juiced2-nx)
BANJO_RENUT_HOOK(sub_823864F8, GetRenderStateHook<15>);  // D3DDevice_GetRenderState_AlphaBlendEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386890, GetRenderStateHook<16>);  // D3DDevice_GetRenderState_SeparateAlphaBlendEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_823869D8, GetRenderStateHook<17>);  // D3DDevice_GetRenderState_BlendFactor (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386618, GetRenderStateHook<18>);  // D3DDevice_GetRenderState_SrcBlend (juiced2-nx)
BANJO_RENUT_HOOK(sub_823866A8, GetRenderStateHook<19>);  // D3DDevice_GetRenderState_DestBlend (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386588, GetRenderStateHook<20>);  // D3DDevice_GetRenderState_BlendOp (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386788, GetRenderStateHook<21>);  // D3DDevice_GetRenderState_SrcBlendAlpha (juiced2-nx)
BANJO_RENUT_HOOK(sub_823867F8, GetRenderStateHook<22>);  // D3DDevice_GetRenderState_DestBlendAlpha (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386718, GetRenderStateHook<23>);  // D3DDevice_GetRenderState_BlendOpAlpha (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386468, GetRenderStateHook<24>);  // D3DDevice_GetRenderState_AlphaTestEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_823868D8, GetRenderStateHook<25>);  // D3DDevice_GetRenderState_AlphaRef (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386928, GetRenderStateHook<26>);  // D3DDevice_GetRenderState_AlphaFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386C10, GetRenderStateHook<27>);  // D3DDevice_GetRenderState_StencilEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386C40, GetRenderStateHook<28>);  // D3DDevice_GetRenderState_TwoSidedStencilMode (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386CA8, GetRenderStateHook<29>);  // D3DDevice_GetRenderState_StencilFail (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386CE0, GetRenderStateHook<30>);  // D3DDevice_GetRenderState_StencilZFail (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386D10, GetRenderStateHook<31>);  // D3DDevice_GetRenderState_StencilPass (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386C70, GetRenderStateHook<32>);  // D3DDevice_GetRenderState_StencilFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E08, GetRenderStateHook<33>);  // D3DDevice_GetRenderState_StencilRef (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E28, GetRenderStateHook<34>);  // D3DDevice_GetRenderState_StencilMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E48, GetRenderStateHook<35>);  // D3DDevice_GetRenderState_StencilWriteMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386D78, GetRenderStateHook<36>);  // D3DDevice_GetRenderState_CCWStencilFail (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386DB0, GetRenderStateHook<37>);  // D3DDevice_GetRenderState_CCWStencilZFail (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386DE0, GetRenderStateHook<38>);  // D3DDevice_GetRenderState_CCWStencilPass (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386D40, GetRenderStateHook<39>);  // D3DDevice_GetRenderState_CCWStencilFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E68, GetRenderStateHook<40>);  // D3DDevice_GetRenderState_CCWStencilRef (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386E88, GetRenderStateHook<41>);  // D3DDevice_GetRenderState_CCWStencilMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386EA8, GetRenderStateHook<42>);  // D3DDevice_GetRenderState_CCWStencilWriteMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386EF0, GetRenderStateHook<43>);  // D3DDevice_GetRenderState_ClipPlaneEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387238, GetRenderStateHook<44>);  // D3DDevice_GetRenderState_PointSize (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387290, GetRenderStateHook<45>);  // D3DDevice_GetRenderState_PointSizeMin (juiced2-nx)
BANJO_RENUT_HOOK(sub_823871E0, GetRenderStateHook<46>);  // D3DDevice_GetRenderState_PointSpriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_823872E8, GetRenderStateHook<47>);  // D3DDevice_GetRenderState_PointSizeMax (juiced2-nx)
BANJO_RENUT_HOOK(sub_823870A8, GetRenderStateHook<48>);  // D3DDevice_GetRenderState_MultiSampleAntiAlias (juiced2-nx)
BANJO_RENUT_HOOK(sub_823870D0, GetRenderStateHook<49>);  // D3DDevice_GetRenderState_MultiSampleMask (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386F10, GetRenderStateHook<50>);  // D3DDevice_GetRenderState_ScissorTestEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386FC0, GetRenderStateHook<51>);  // D3DDevice_GetRenderState_SlopeScaleDepthBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387078, GetRenderStateHook<52>);  // D3DDevice_GetRenderState_DepthBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387110, GetRenderStateHook<53>);  // D3DDevice_GetRenderState_ColorWriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387150, GetRenderStateHook<54>);  // D3DDevice_GetRenderState_ColorWriteEnable1 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387190, GetRenderStateHook<55>);  // D3DDevice_GetRenderState_ColorWriteEnable2 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823871D0, GetRenderStateHook<56>);  // D3DDevice_GetRenderState_ColorWriteEnable3 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387A00, GetRenderStateHook<57>);  // D3DDevice_GetRenderState_TessellationMode (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387990, GetRenderStateHook<58>);  // D3DDevice_GetRenderState_MinTessellationLevel (juiced2-nx)
BANJO_RENUT_HOOK(sub_823879C8, GetRenderStateHook<59>);  // D3DDevice_GetRenderState_MaxTessellationLevel (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387558, GetRenderStateHook<60>);  // D3DDevice_GetRenderState_Wrap0 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387568, GetRenderStateHook<61>);  // D3DDevice_GetRenderState_Wrap1 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387578, GetRenderStateHook<62>);  // D3DDevice_GetRenderState_Wrap2 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387588, GetRenderStateHook<63>);  // D3DDevice_GetRenderState_Wrap3 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387598, GetRenderStateHook<64>);  // D3DDevice_GetRenderState_Wrap4 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823875A8, GetRenderStateHook<65>);  // D3DDevice_GetRenderState_Wrap5 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823875B8, GetRenderStateHook<66>);  // D3DDevice_GetRenderState_Wrap6 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823875C8, GetRenderStateHook<67>);  // D3DDevice_GetRenderState_Wrap7 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823875D8, GetRenderStateHook<68>);  // D3DDevice_GetRenderState_Wrap8 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823875E8, GetRenderStateHook<69>);  // D3DDevice_GetRenderState_Wrap9 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823875F8, GetRenderStateHook<70>);  // D3DDevice_GetRenderState_Wrap10 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387608, GetRenderStateHook<71>);  // D3DDevice_GetRenderState_Wrap11 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387618, GetRenderStateHook<72>);  // D3DDevice_GetRenderState_Wrap12 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387628, GetRenderStateHook<73>);  // D3DDevice_GetRenderState_Wrap13 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387638, GetRenderStateHook<74>);  // D3DDevice_GetRenderState_Wrap14 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387648, GetRenderStateHook<75>);  // D3DDevice_GetRenderState_Wrap15 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387698, GetRenderStateHook<76>);  // D3DDevice_GetRenderState_ViewportEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387750, GetRenderStateHook<77>);  // D3DDevice_GetRenderState_HighPrecisionBlendEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387800, GetRenderStateHook<78>);  // D3DDevice_GetRenderState_HighPrecisionBlendEnable1 (juiced2-nx)
BANJO_RENUT_HOOK(sub_823878B0, GetRenderStateHook<79>);  // D3DDevice_GetRenderState_HighPrecisionBlendEnable2 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387960, GetRenderStateHook<80>);  // D3DDevice_GetRenderState_HighPrecisionBlendEnable3 (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387A38, GetRenderStateHook<81>);  // D3DDevice_GetRenderState_HalfPixelOffset (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387A68, GetRenderStateHook<82>);  // D3DDevice_GetRenderState_PrimitiveResetEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387A98, GetRenderStateHook<83>);  // D3DDevice_GetRenderState_PrimitiveResetIndex (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387AC0, GetRenderStateHook<84>);  // D3DDevice_GetRenderState_AlphaToMaskEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387AF0, GetRenderStateHook<85>);  // D3DDevice_GetRenderState_AlphaToMaskOffsets (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387B30, GetRenderStateHook<86>);  // D3DDevice_GetRenderState_GuardBand_X (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387B60, GetRenderStateHook<87>);  // D3DDevice_GetRenderState_GuardBand_Y (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387B88, GetRenderStateHook<88>);  // D3DDevice_GetRenderState_DiscardBand_X (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387BB8, GetRenderStateHook<89>);  // D3DDevice_GetRenderState_DiscardBand_Y (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387C78, GetRenderStateHook<90>);  // D3DDevice_GetRenderState_HiStencilEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387CA8, GetRenderStateHook<91>);  // D3DDevice_GetRenderState_HiStencilWriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387CD8, GetRenderStateHook<92>);  // D3DDevice_GetRenderState_HiStencilFunc (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387D00, GetRenderStateHook<93>);  // D3DDevice_GetRenderState_HiStencilRef (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387D10, GetRenderStateHook<94>);  // D3DDevice_GetRenderState_PresentInterval (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387D28, GetRenderStateHook<95>);  // D3DDevice_GetRenderState_PresentImmediateThreshold (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387BE0, GetRenderStateHook<96>);  // D3DDevice_GetRenderState_HiZEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387C48, GetRenderStateHook<97>);  // D3DDevice_GetRenderState_HiZWriteEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386A80, GetRenderStateHook<98>);  // D3DDevice_GetRenderState_LastPixel (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386AD0, GetRenderStateHook<99>);  // D3DDevice_GetRenderState_LineWidth (juiced2-nx)
BANJO_RENUT_HOOK(sub_82386B20, GetRenderStateHook<100>);  // D3DDevice_GetRenderState_Buffer2Frames (juiced2-nx)

// Sampler state getters (off_82E50BD0, field 0).
BANJO_RENUT_HOOK(sub_823884B0, GetSamplerStateHook<0>);  // D3DDevice_GetSamplerState_AddressU (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388500, GetSamplerStateHook<1>);  // D3DDevice_GetSamplerState_AddressV (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388550, GetSamplerStateHook<2>);  // D3DDevice_GetSamplerState_AddressW (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388458, GetSamplerStateHook<3>);  // D3DDevice_GetSamplerState_BorderColor (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387F88, GetSamplerStateHook<4>);  // D3DDevice_GetSamplerState_MagFilter (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387DF8, GetSamplerStateHook<5>);  // D3DDevice_GetSamplerState_MinFilter (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388098, GetSamplerStateHook<6>);  // D3DDevice_GetSamplerState_MipFilter (juiced2-nx)
BANJO_RENUT_HOOK(sub_823882C8, GetSamplerStateHook<7>);  // D3DDevice_GetSamplerState_MipMapLodBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388378, GetSamplerStateHook<8>);  // D3DDevice_GetSamplerState_MaxMipLevel (juiced2-nx)
BANJO_RENUT_HOOK(sub_823881B0, GetSamplerStateHook<9>);  // D3DDevice_GetSamplerState_MaxAnisotropy (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388048, GetSamplerStateHook<10>);  // D3DDevice_GetSamplerState_MagFilterZ (juiced2-nx)
BANJO_RENUT_HOOK(sub_82387EB8, GetSamplerStateHook<11>);  // D3DDevice_GetSamplerState_MinFilterZ (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388138, GetSamplerStateHook<12>);  // D3DDevice_GetSamplerState_SeparateZFilterEnable (juiced2-nx)
BANJO_RENUT_HOOK(sub_823883F8, GetSamplerStateHook<13>);  // D3DDevice_GetSamplerState_MinMipLevel (juiced2-nx)
BANJO_RENUT_HOOK(sub_823885A8, GetSamplerStateHook<14>);  // D3DDevice_GetSamplerState_TrilinearThreshold (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388220, GetSamplerStateHook<15>);  // D3DDevice_GetSamplerState_AnisotropyBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388600, GetSamplerStateHook<16>);  // D3DDevice_GetSamplerState_HGradientExpBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388658, GetSamplerStateHook<17>);  // D3DDevice_GetSamplerState_VGradientExpBias (juiced2-nx)
BANJO_RENUT_HOOK(sub_823886B0, GetSamplerStateHook<18>);  // D3DDevice_GetSamplerState_WhiteBorderColorW (juiced2-nx)
BANJO_RENUT_HOOK(sub_82388710, GetSamplerStateHook<19>);  // D3DDevice_GetSamplerState_PointBorderEnable (juiced2-nx)
BANJO_RENUT_HOOK_RAW(sub_82397038) {  // D3DDevice_GpuBeginShaderConstantF4 (juiced2-nx)
  ctx.r3.u64 = D3DDevice_GpuBeginShaderConstantF4_fast(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
}

// Juiced 2 inlines D3DDevice_SetTexture(device, sampler, NULL) inside its parameter-setter
// vtable methods sub_822D7EF8 (single) and sub_822D7C50 (batch), zeroing device Textures[sampler]
// (+0x30F8 + sampler*4) without updating TouchLogged / host state. Route both through the
// direct C++ BindTextureObjDirect (sub_822AAB90) when non-null and D3DDevice_SetTexture_hook(dev, sampler, 0) when null.
[[gnu::always_inline]] static inline u32 LoadGuestU32Base(const uint8_t *base, u32 va) noexcept {
  u32 raw;
  std::memcpy(&raw, base + va, 4u);
  return __builtin_bswap32(raw);
}

[[gnu::always_inline]] static inline u32 Juiced2ActiveDeviceVaBase(const uint8_t *base) noexcept {
  const u32 holder = LoadGuestU32Base(base, 0x825A85B4u);
  return holder ? LoadGuestU32Base(base, holder + 2020u) : 0u;
}

BANJO_RENUT_HOOK_RAW(sub_822D7EF8) {
  const u32 obj = ctx.r3.u32;
  const u32 param = LoadGuestU32Base(base, obj + 8u);
  const u32 tex = param ? LoadGuestU32Base(base, param + 32u) : 0u;
  const u32 sampler = LoadGuestU32Base(base, obj + 12u);
  if (tex) {
    juiced2::BindTextureObjDirect(ctx, base, tex, sampler);
  } else if (const u32 device_va = Juiced2ActiveDeviceVaBase(base)) {
    if (sampler < 16u && LoadGuestU32Base(base, device_va + 0x30F8u + (sampler << 2)) == 0u &&
        LoadGuestU32Base(base, 0x82577C70u + (sampler << 2)) == 0u) [[likely]] {
      return;
    }
    juiced2::d3d::SetTextureNull(device_va, sampler);
  }
}

BANJO_RENUT_HOOK_RAW(sub_822D7C50) {
  const u32 vec = LoadGuestU32Base(base, ctx.r3.u32 + 8u);
  if (!vec)
    return;
  const u32 start_idx = LoadGuestU32Base(base, vec + 4u) >> 3;
  const u32 end_idx = (LoadGuestU32Base(base, vec + 8u) + 7u) >> 3;
  u32 device_va = 0u;
  for (u32 i = start_idx; i < end_idx; ++i) {
    const u32 entry = vec + ((i + 4u) << 3);
    const u32 tex = LoadGuestU32Base(base, entry + 4u);
    const u32 sampler = LoadGuestU32Base(base, entry);
    if (tex) {
      juiced2::BindTextureObjDirect(ctx, base, tex, sampler);
    } else {
      if (!device_va)
        device_va = Juiced2ActiveDeviceVaBase(base);
      if (device_va) {
        if (sampler < 16u && LoadGuestU32Base(base, device_va + 0x30F8u + (sampler << 2)) == 0u &&
            LoadGuestU32Base(base, 0x82577C70u + (sampler << 2)) == 0u) [[likely]] {
          continue;
        }
        juiced2::d3d::SetTextureNull(device_va, sampler);
      }
    }
  }
}

namespace juiced2::d3d {

namespace {
[[gnu::always_inline]] inline u32 LoadBe32Raw(const uint8_t *p) noexcept {
  u32 raw;
  std::memcpy(&raw, p, 4u);
  return __builtin_bswap32(raw);
}

[[gnu::always_inline]] inline bool CopyIfDiff64(u8 *dst, const u8 *src) noexcept {
#if defined(__aarch64__)
  const uint8x16_t s0 = vld1q_u8(src + 0);
  const uint8x16_t s1 = vld1q_u8(src + 16);
  const uint8x16_t s2 = vld1q_u8(src + 32);
  const uint8x16_t s3 = vld1q_u8(src + 48);
  const uint8x16_t d0 = vld1q_u8(dst + 0);
  const uint8x16_t d1 = vld1q_u8(dst + 16);
  const uint8x16_t d2 = vld1q_u8(dst + 32);
  const uint8x16_t d3 = vld1q_u8(dst + 48);
  const uint8x16_t diff = vorrq_u8(vorrq_u8(veorq_u8(s0, d0), veorq_u8(s1, d1)),
                                   vorrq_u8(veorq_u8(s2, d2), veorq_u8(s3, d3)));
  if (vmaxvq_u32(vreinterpretq_u32_u8(diff)) == 0u) [[likely]]
    return false;
  vst1q_u8(dst + 0, s0);
  vst1q_u8(dst + 16, s1);
  vst1q_u8(dst + 32, s2);
  vst1q_u8(dst + 48, s3);
  return true;
#else
  if (std::memcmp(dst, src, 64u) == 0)
    return false;
  std::memcpy(dst, src, 64u);
  return true;
#endif
}
}  // namespace

bool Active() noexcept {
  return ::banjo::renut_gpu::Active();
}

[[gnu::hot]] void SetIndices(uint32_t device_va, uint32_t d3d_ib) noexcept {
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return;
  if (d3d_ib != 0u && d.W(native::off::IndexBuffer) == d3d_ib) [[likely]]
    return;
  native::SetIndices(d, d3d_ib);
}

[[gnu::hot]] void SetStreamSource0(uint32_t device_va, uint32_t d3d_vb, uint32_t stride) noexcept {
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return;
  if (d3d_vb != 0u && d.W(native::off::StreamSources) == d3d_vb &&
      d.B(native::off::StreamStrides) == u8(stride >> 2)) {
    const auto *vb = GuestPtr<const be_u32>(d3d_vb);
    const u32 fetch = native::off::VertexFetch + 17u * 8u;
    if (vb && d.W(fetch) == native::GpuAddress(u32(vb[6])) && d.W(fetch + 4u) == u32(vb[7])) [[likely]]
      return;
  }
  D3DDevice_SetStreamSource_hook(device_va, 0u, d3d_vb, 0u, stride);
}

[[gnu::hot]] void SetVertexDeclaration(uint32_t device_va, uint32_t d3d_decl) noexcept {
  native::SetVertexDeclaration(native::DeviceAt(device_va), d3d_decl);
}

[[gnu::hot]] void SetTexture(uint32_t device_va, uint32_t sampler, uint32_t d3d_tex) noexcept {
  if (::ssasr::host50::CensusOn()) [[unlikely]] {
    D3DDevice_SetTexture_hook(device_va, sampler, d3d_tex);
    return;
  }
  native::SetTexture(native::DeviceAt(device_va), sampler, d3d_tex);
}

[[gnu::hot]] void SetTextureNull(uint32_t device_va, uint32_t sampler) noexcept {
  ClearJ2TexCacheSlot(sampler);
  native::Device d = native::DeviceAt(device_va);
  if (!d || sampler >= 26u)
    return;
  if (d.W(native::off::Textures + sampler * 4u) == 0u) [[likely]]
    return;
  native::SetTexture(d, sampler, 0u);
}

[[gnu::hot]] void UnbindTextures16(uint32_t device_va) noexcept {
  ClearJ2TexCacheAll();
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return;
  for (u32 s = 0u; s < 16u; ++s) {
    if (d.W(native::off::Textures + s * 4u) != 0u)
      native::SetTexture(d, s, 0u);
  }
}

[[gnu::hot]] void ApplySamplerCfg(uint32_t device_va, uint32_t sampler, const uint8_t *cfg_bytes) noexcept {
  native::Device d = native::DeviceAt(device_va);
  if (!d || !cfg_bytes || sampler >= 26u)
    return;
  // Exact match to sub_822AB2C0: MinFilter(5), MagFilter(4), MipFilter(6), AddressU(0), AddressV(1), MipMapLodBias(7).
  native::SetSamplerStateFixed<5>(d, sampler, LoadBe32Raw(cfg_bytes + 0u));
  native::SetSamplerStateFixed<4>(d, sampler, LoadBe32Raw(cfg_bytes + 4u));
  native::SetSamplerStateFixed<6>(d, sampler, LoadBe32Raw(cfg_bytes + 8u));
  native::SetSamplerStateFixed<0>(d, sampler, LoadBe32Raw(cfg_bytes + 12u));
  native::SetSamplerStateFixed<1>(d, sampler, LoadBe32Raw(cfg_bytes + 16u));
  native::SetSamplerStateFixed<7>(d, sampler, LoadBe32Raw(cfg_bytes + 20u));
}

#if !defined(__SWITCH__)
bool VerifyTextureCacheHit(uint32_t device_va, uint32_t sampler, uint32_t d3d_tex) noexcept {
  native::Device d = native::DeviceAt(device_va);
  if (!d || sampler >= 16u)
    return false;
  if (d.W(native::off::Textures + sampler * 4u) != d3d_tex)
    return false;
  const auto *header = GuestPtr<const be_u32>(d3d_tex);
  if (!header)
    return d3d_tex == 0u;
  const u32 fbase = native::off::TextureFetch + sampler * 24u;
  const u32 t0 = header[7], t1 = header[8], t2 = header[9], t3 = header[10], t4 = header[11], t5 = header[12];
  const u32 f0 = d.W(fbase + 0u), f1 = d.W(fbase + 4u), f2 = d.W(fbase + 8u);
  const u32 f3 = d.W(fbase + 12u), f4 = d.W(fbase + 16u), f5 = d.W(fbase + 20u);
  const u32 mip_base = (t5 & 0x1FFFFE00u) + (((t5 >> 20) + 0x200u) & 0x1000u);
  u32 dword4 = (t4 & 0x3FCu) | (f4 & 0xFFFFFC03u);
  u32 max_level = d.B(0x2EA6u + sampler);
  if (native::Extract(t4, 2, 4) > max_level)
    max_level = native::Extract(t4, 2, 4);
  dword4 = native::Insert(dword4, max_level, 2, 4);
  u32 min_level = d.B(0x2EC0u + sampler);
  const u32 texture_min = native::Extract(t4, 6, 4);
  if (texture_min < min_level)
    min_level = texture_min;
  dword4 = native::Insert(dword4, min_level, 6, 4);
  const u32 w0 = (t0 & ~0x3FFC00u) | (f0 & 0x3FFC00u);
  const u32 w1 = (native::GpuAddress(t1) & ~0x800u) | (f1 & 0x800u);
  const u32 w3 = (t3 & ~0x7FF80000u) | (f3 & 0x7FF80000u);
  const u32 w5 = (mip_base & ~0x1FFu) | (f5 & 0x1FFu);
  return f0 == w0 && f1 == w1 && f2 == t2 && f3 == w3 && f4 == dword4 && f5 == w5;
}
#endif

void SetRenderState(uint32_t device_va, uint32_t state, uint32_t value) noexcept {
  native::SetRenderState(native::DeviceAt(device_va), state, value);
}

[[gnu::hot]] bool UploadShaderConstants(uint32_t device_va, uint32_t is_pixel, uint32_t start_reg, uint32_t vec_count,
                                        const uint8_t *src_bytes, bool compare_on_set) noexcept {
  native::Device d = native::DeviceAt(device_va);
  if (!d || is_pixel > 1u || vec_count == 0u || start_reg >= 256u || start_reg + vec_count > 256u) [[unlikely]]
    return false;
  const u32 base_off = is_pixel ? (0x480u + 0x1300u) : (0x480u + 0x300u);
  u8 *const dst = d.bytes + base_off + start_reg * 16u;
  if (!compare_on_set) [[unlikely]] {
    std::memcpy(dst, src_bytes, size_t(vec_count) * 16u);
    const u32 g0 = start_reg >> 2;
    const u32 g1 = (start_reg + vec_count - 1u) >> 2;
    const u32 nbits = g1 - g0 + 1u;
    const uint64_t mask = (nbits >= 64u ? ~0ull : ((uint64_t(1) << nbits) - 1ull)) << (63u - g1);
    d.Dirty(is_pixel, mask);
    return true;
  }

  uint64_t dirty_mask = 0;
  if (((start_reg | vec_count) & 3u) == 0u) [[likely]] {
    const u32 g0 = start_reg >> 2;
    const u32 ng = vec_count >> 2;
    for (u32 g = 0; g < ng; ++g) {
      if (CopyIfDiff64(dst + g * 64u, src_bytes + g * 64u))
        dirty_mask |= uint64_t(1) << (63u - (g0 + g));
    }
  } else {
    for (u32 v = 0; v < vec_count; ++v) {
      u8 *const dv = dst + v * 16u;
      const u8 *const sv = src_bytes + v * 16u;
      if (std::memcmp(dv, sv, 16u) != 0) {
        std::memcpy(dv, sv, 16u);
        dirty_mask |= uint64_t(1) << (63u - ((start_reg + v) >> 2));
      }
    }
  }
  if (dirty_mask)
    d.Dirty(is_pixel, dirty_mask);
  return true;
}

}  // namespace juiced2::d3d
