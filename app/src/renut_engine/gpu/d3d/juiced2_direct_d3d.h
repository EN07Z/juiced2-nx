#pragma once

#include <cstdint>

struct PPCContext;

namespace juiced2 {

// Direct C++ implementation of Juiced 2's texture binding wrapper (sub_822AAB90),
// called from both sub_822AAB90 hook and Renut's sub_822D7EF8 / sub_822D7C50 hooks.
void BindTextureObjDirect(PPCContext& ctx, uint8_t* base, uint32_t tex_obj, uint32_t sampler);

namespace d3d {

bool Active() noexcept;
void SetIndices(uint32_t device_va, uint32_t d3d_ib) noexcept;
void SetStreamSource0(uint32_t device_va, uint32_t d3d_vb, uint32_t stride) noexcept;
void SetVertexDeclaration(uint32_t device_va, uint32_t d3d_decl) noexcept;
void SetTexture(uint32_t device_va, uint32_t sampler, uint32_t d3d_tex) noexcept;
void SetTextureNull(uint32_t device_va, uint32_t sampler) noexcept;
void UnbindTextures16(uint32_t device_va) noexcept;
void ApplySamplerCfg(uint32_t device_va, uint32_t sampler, const uint8_t* cfg_bytes) noexcept;
void SetVertexShader(uint32_t device_va, uint32_t shader) noexcept;
void SetPixelShader(uint32_t device_va, uint32_t shader) noexcept;
void SetRenderState(uint32_t device_va, uint32_t state, uint32_t value) noexcept;
void DrawIndexed(uint32_t device_va, uint32_t prim_type, uint32_t start_index, uint32_t index_count) noexcept;

#if !defined(__SWITCH__)
bool VerifyTextureCacheHit(uint32_t device_va, uint32_t sampler, uint32_t d3d_tex) noexcept;
#endif

// Copies vec_count big-endian vec4 float constants from src_bytes into device->m_Constants
// starting at register start_reg (is_pixel: 0 = VS, 1 = PS).
// When compare_on_set is true, only writes and marks dirty the 64-byte (4-vec4) constant
// groups whose bytes actually differ from device->m_Constants.
bool UploadShaderConstants(uint32_t device_va, uint32_t is_pixel, uint32_t start_reg, uint32_t vec_count,
                           const uint8_t* src_bytes, bool compare_on_set) noexcept;

}  // namespace d3d
}  // namespace juiced2
