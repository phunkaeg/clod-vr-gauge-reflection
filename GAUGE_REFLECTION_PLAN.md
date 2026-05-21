# Gauge Reflection Implementation Plan

Generated: 2026-05-20
Evidence source: RenderDoc capture `Launcher64_2026.05.18_06.10.48_frame5545.rdc`
MCP live investigation: shader disassembly, texture content view, pixel sampling, find_draws cross-reference.

---

## Problem

IL-2 Cliffs of Dover renders the instrument-panel gauge reflection as a
single baked fisheye image of the cockpit interior, alpha-blended over the
already-rendered dial cluster. The image is identical regardless of where
the pilot moves their head, which reads as "translucent sticker on the dial"
rather than real glass.

Goal: keep the existing reflection texture (it has correctly themed canopy
frame + sky + cockpit-interior content), but at runtime show only a
zoomed-in portion of it whose location pans with HMD pitch and yaw. The
result should feel like real flat-or-slightly-convex gauge glass that picks
up a small moving slice of the surrounding cockpit, not a fixed sticker.

---

## What The Reflection Actually Is

The reflection is rendered by exactly one draw call per eye, dedicated
entirely to applying the fisheye texture on top of the gauge cluster. It is
not the dial face itself - the dial markings, needles, and bezels are
rendered in earlier draws using different shaders and textures.

| Property | Finding |
| --- | --- |
| Draw call | `DrawIndexed(1506)`, TriangleStrip, batched single mesh covering all dial face positions in the panel |
| Pixel shader | `ResourceId::15343`, DXBC hash `62ca2cc9-bd1711a5-15b4b612-50a601ab` |
| Vertex shader | `ResourceId::15342`, paired only with PS 15343 |
| Diffuse texture | `ResourceId::15345`, 256x256 BC3_SRGB |
| Render targets | 5-target G-buffer (`ResourceId::256/253/260/278/281`) but PS writes `o0` only |
| Sky-region alpha | ~0.145 (sampled at texel 96,96) - it is a subtle alpha-blended overlay |
| Texture content | Faded fisheye view of canopy frame + sky + cockpit interior. No gauge markings present. |
| Texture uniqueness | Used by no other draw in the capture (find_draws by texture_id) |
| Shader uniqueness | Used by no other draw in the capture (find_draws by shader_id) |
| Existing view-dependent specular | Yes - lines 391-401 of PS disassembly compute a proper Phong reflection using `eyePos_virt`; that highlight is already theoretically head-aware. The fisheye texture is the only static element. |

Because both the shader and the texture are dedicated to this single draw,
substituting either has zero collateral effect on the rest of the scene.

---

## Approach: Texture Substitution

Do not replace the shader. Do not modify a constant buffer (the UV used by
the shader is a vertex attribute, not a constant - there is no UV transform
knob to twist). Instead, swap the texture that the shader samples with a
per-frame remapped copy of the original, and let the game's existing pixel
shader keep doing everything else it already does (atmospheric scattering,
shadow PCF, sun lighting, alpha compositing).

```
                    ORIGINAL FLOW
   game binds 15345  ->  PS 15343 samples  ->  fisheye blends to G-buffer

                    AFTER SUBSTITUTION
   game binds 15345  ->  our hook sees it
                        ->  swap to substitute SRV
                        ->  PS 15343 samples our remap
                        ->  zoomed-and-panned reflection blends to G-buffer
                            (with all atmospherics intact)
```

Our substitute texture is the same size and format as the original
(256x256 R8G8B8A8_UNORM), produced by a tiny remap pass that reads from the
original 15345 and writes UV-transformed pixels into our RT.

---

## Per-Frame Algorithm

```
Once at init:
  - Create 256x256 R8G8B8A8_UNORM RT + SRV pair: g_remap_rt, g_remap_srv
  - Create CLAMP sampler: g_remap_sampler
  - Compile remap VS + PS (fullscreen quad with UV transform cbuffer)
  - Create UV-transform cbuffer: g_remap_cb

Each frame, on first eye-clear:
  1. Read HMD pose from OpenVR (tracking space).
     - In a flight sim the cockpit is the player's reference, so HMD-in-
       tracking-space already represents head movement relative to the
       cockpit. No extra airframe transform needed.
  2. Extract pitch_rad and yaw_rad from the HMD rotation matrix.
  3. Compute UV transform:
       uv_scale  = 1.0 / zoom            // < 1 means zoom in
       offset_u  = yaw_rad   * pan_per_radian
       offset_v  = -pitch_rad * pan_per_radian
  4. Update g_remap_cb with (uv_scale, offset_u, offset_v).
  5. Save current pipeline state.
  6. Bind g_remap_rt as RTV (no DSV), bind original 15345 SRV as t0,
     g_remap_sampler as s0, g_remap_cb as b0, remap VS+PS, fullscreen quad.
     Draw 3 verts.
  7. Restore pipeline state.

On every PSSetShader (game-side):
  - if (new_PS == g_gauge_ps) g_gauge_pass = true
  - else                       g_gauge_pass = false

On every PSSetShaderResources (game-side):
  - if g_gauge_pass and (start_slot <= 1 < start_slot + count):
      - On first encounter only, cache the incoming slot-1 SRV as g_orig_srv
        (we need this pointer for step 6 above)
      - Substitute the slot-1 entry with g_remap_srv before passing to the
        original PSSetShaderResources

On every CreatePixelShader (game-side, device-level hook):
  - Read DXBC hash from bytecode bytes [4..20]
  - if hash matches 62ca2cc9 bd1711a5 15b4b612 50a601ab:
      - cache the returned ID3D11PixelShader* as g_gauge_ps
```

The first frame after injection cannot substitute (we have no remap content
yet) - the player sees the unchanged static fisheye for one frame, then the
substitute kicks in.

---

## UV Remap Math

The remap pixel shader (HLSL):

```hlsl
cbuffer cb : register(b0)
{
    float2 uv_offset;
    float2 uv_scale;   // < 1 zooms in (sees less of source); > 1 zooms out
};
Texture2D    src  : register(t0);
SamplerState samp : register(s0);

float4 main(float2 uv : TEXCOORD0) : SV_Target
{
    float2 uv_src = (uv - 0.5) * uv_scale + 0.5 + uv_offset;
    uv_src = saturate(uv_src);    // border clamp; mirror also viable
    return src.Sample(samp, uv_src);
}
```

Suggested initial constants:

| INI key | Default | Meaning |
| --- | --- | --- |
| `zoom` | 1.8 | How much smaller the visible slice is than the full fisheye |
| `pan_per_radian` | 0.18 | Texture units of pan per radian of HMD rotation |
| `clamp_or_mirror` | `clamp` | Border behaviour when the panned window hits the texture edge |
| `enabled` | 0 | Master enable (start disabled for safe ship) |

A pitch of 30 degrees (0.52 rad) at the default `pan_per_radian=0.18` shifts
the visible window ~9.5% of the texture vertically - perceptible but not
extreme. Tune to taste.

Sign convention: positive HMD pitch (head up) should pan the visible slice
DOWN in the source texture so the pilot sees more sky in the reflection.
Hence the `-pitch_rad` in step 3 of the algorithm. Yaw is direct.

---

## New D3D Hooks Required

The probe currently hooks `OMSetRenderTargets`, `ClearRenderTargetView`,
`VSSetConstantBuffers` (disabled), and `IVRCompositor::Submit`. This feature
adds three new VTable hooks:

1. **`ID3D11Device::CreatePixelShader`** (device-level)
   Identify the gauge PS at creation time via DXBC bytecode hash. The DXBC
   container stores its hash at byte offset 4 (16 bytes, MD5-style). Compare
   against the known constant.

2. **`ID3D11DeviceContext::PSSetShader`** (context-level)
   Latch a `g_gauge_pass` flag whenever the cached gauge PS is bound. Clear
   it on any other PS bind.

3. **`ID3D11DeviceContext::PSSetShaderResources`** (context-level)
   When `g_gauge_pass` is set, substitute the slot-1 SRV with our remap SRV.
   First-encounter side effect: cache the original SRV pointer so we can use
   it as the source for the remap pass.

All three are VTable hooks; the probe's existing `VTableHook` infrastructure
handles this pattern.

---

## Code Skeleton (key fragments)

```cpp
// --- One-time init ---
struct GaugeReflectionState {
    ID3D11Texture2D*           remap_tex     = nullptr;
    ID3D11RenderTargetView*    remap_rtv     = nullptr;
    ID3D11ShaderResourceView*  remap_srv     = nullptr;
    ID3D11SamplerState*        remap_samp    = nullptr;
    ID3D11Buffer*              remap_cb      = nullptr;
    ID3D11VertexShader*        remap_vs      = nullptr;
    ID3D11PixelShader*         remap_ps      = nullptr;
    ID3D11InputLayout*         remap_il      = nullptr; // can be null for SV_VertexID-only draw

    ID3D11PixelShader*         gauge_ps      = nullptr; // cached at CreatePixelShader hook
    ID3D11ShaderResourceView*  orig_srv      = nullptr; // cached on first hook fire
    bool                       gauge_pass    = false;
} g_gauge;

// --- DXBC hash compare ---
constexpr uint8_t kGaugePsHash[16] = {
    0x62,0xca,0x2c,0xc9, 0xbd,0x17,0x11,0xa5,
    0x15,0xb4,0xb6,0x12, 0x50,0xa6,0x01,0xab
};

// --- Hook: CreatePixelShader ---
HRESULT __stdcall hooked_create_pixel_shader(
    ID3D11Device* device,
    const void* bytecode, SIZE_T bytecode_len,
    ID3D11ClassLinkage* linkage,
    ID3D11PixelShader** out_ps)
{
    HRESULT hr = orig_create_pixel_shader(device, bytecode, bytecode_len, linkage, out_ps);
    if (SUCCEEDED(hr) && out_ps && *out_ps && bytecode_len >= 20) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(bytecode);
        if (memcmp(p, "DXBC", 4) == 0 && memcmp(p + 4, kGaugePsHash, 16) == 0) {
            g_gauge.gauge_ps = *out_ps;
            log_line("Gauge reflection PS identified: %p", (void*)*out_ps);
        }
    }
    return hr;
}

// --- Hook: PSSetShader ---
void __stdcall hooked_ps_set_shader(
    ID3D11DeviceContext* ctx,
    ID3D11PixelShader* ps,
    ID3D11ClassInstance* const* instances, UINT instance_count)
{
    g_gauge.gauge_pass = (ps != nullptr && ps == g_gauge.gauge_ps);
    orig_ps_set_shader(ctx, ps, instances, instance_count);
}

// --- Hook: PSSetShaderResources ---
void __stdcall hooked_ps_set_shader_resources(
    ID3D11DeviceContext* ctx,
    UINT start, UINT count,
    ID3D11ShaderResourceView* const* srvs)
{
    if (!g_gauge.gauge_pass || !srvs ||
        !(start <= 1 && (start + count) > 1) ||
        !g_gauge.remap_srv) {
        orig_ps_set_shader_resources(ctx, start, count, srvs);
        return;
    }
    // Cache original (once), substitute remap SRV
    UINT slot1_idx = 1 - start;
    if (!g_gauge.orig_srv && srvs[slot1_idx]) {
        g_gauge.orig_srv = srvs[slot1_idx];
        g_gauge.orig_srv->AddRef();
    }
    std::vector<ID3D11ShaderResourceView*> swapped(srvs, srvs + count);
    swapped[slot1_idx] = g_gauge.remap_srv;
    orig_ps_set_shader_resources(ctx, start, count, swapped.data());
}

// --- Per-frame remap render (called from existing ClearRTV hook on first eye clear) ---
void render_gauge_remap(ID3D11DeviceContext* ctx)
{
    if (!g_gauge.orig_srv || !g_gauge.remap_rtv) return;

    float pitch, yaw;
    extract_hmd_pitch_yaw(pitch, yaw);  // from existing MarkerPose / OpenVR

    struct RemapCB { float ofs[2]; float scale[2]; } cb{};
    cb.scale[0] = cb.scale[1] = 1.0f / g_config.gauge_reflection_zoom;
    cb.ofs[0]   =  yaw   * g_config.gauge_reflection_pan_per_radian;
    cb.ofs[1]   = -pitch * g_config.gauge_reflection_pan_per_radian;

    D3D11_MAPPED_SUBRESOURCE m{};
    ctx->Map(g_gauge.remap_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
    memcpy(m.pData, &cb, sizeof(cb));
    ctx->Unmap(g_gauge.remap_cb, 0);

    SavedPipelineState saved; save_state(ctx, saved);

    ctx->OMSetRenderTargets(1, &g_gauge.remap_rtv, nullptr);
    D3D11_VIEWPORT vp{ 0, 0, 256, 256, 0, 1 };
    ctx->RSSetViewports(1, &vp);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(g_gauge.remap_vs, nullptr, 0);
    ctx->PSSetShader(g_gauge.remap_ps, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &g_gauge.orig_srv);
    ctx->PSSetSamplers(0, 1, &g_gauge.remap_samp);
    ctx->PSSetConstantBuffers(0, 1, &g_gauge.remap_cb);
    ctx->Draw(3, 0);  // fullscreen triangle via SV_VertexID

    restore_state(ctx, saved);
}
```

The fullscreen triangle VS uses `SV_VertexID` to emit positions/UVs without
a vertex buffer:

```hlsl
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VsOut main(uint vid : SV_VertexID)
{
    VsOut o;
    o.uv  = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(o.uv * float2(2,-2) + float2(-1,1), 0, 1);
    return o;
}
```

---

## INI Additions

```ini
[gauge_reflection]
enabled=0
zoom=1.8
pan_per_radian=0.18
clamp_or_mirror=clamp
log_diagnostics=0
```

Off by default for safe ship. Hot-reloadable via the existing INI reload
path.

---

## Build And Inject

Yes, the existing `inject_probe.exe` handles this with no changes. The
injector is a generic `CreateRemoteThread + LoadLibraryA` loader; it loads
any DLL whose path you give it. `--unload` looks for any loaded
`ClodVrOverlayProbe*.dll` and calls its exported `ClodVrOverlayProbe_Unload`.

Constraints:
- Singleton mutex in `dllmain.cpp` prevents two `ClodVrOverlayProbe*` DLLs
  from being injected at once. Unload the current Plan A scene-lighting
  build first.
- The new DLL must be named `ClodVrOverlayProbe_*` (so `--unload` can find
  it) and must export `ClodVrOverlayProbe_Unload`.

Recommended test build flow:

1. **Branch the source.** Copy `src/dllmain.cpp` to e.g.
   `src/dllmain - gauge reflection test.cpp` based on a known-good baseline
   (one that does not have the in-flight Plan A lighting changes). Strip
   non-essential features so the test exercises only the new hooks and the
   substitute-texture pipeline. The hand mesh and existing hooks can stay
   in if convenient, but the goal is isolation.
2. **Change the CMakeLists.txt `OUTPUT_NAME`** to
   `ClodVrOverlayProbe_gauge_reflection`.
3. **Build:**
   ```powershell
   cmd /c "call ""C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat"" -arch=x64 -host_arch=x64 >nul && cmake --build build --config Release"
   ```
4. **Unload and inject:**
   ```powershell
   cd "F:\Games\Cliffs of Dover\MEV BASE + MEV 99 438_devtools\ClodVrOverlayProbe\build"
   .\inject_probe.exe --unload
   .\inject_probe.exe .\ClodVrOverlayProbe_gauge_reflection.dll
   ```
5. **Watch** `%TEMP%\ClodVrOverlayProbe.log` for the "Gauge reflection PS
   identified" line. If absent, the DXBC hash compare failed - either the
   shader has been recompiled with a different hash, or `CreatePixelShader`
   was called before the hook installed.

Once validated, merge into the main `dllmain.cpp` behind
`[gauge_reflection] enabled=0` and restore the OUTPUT_NAME.

---

## Build Checklist

- [ ] Branch `dllmain.cpp` to a dedicated test source.
- [ ] Add three new VTable hooks (`CreatePixelShader`,
      `PSSetShader`, `PSSetShaderResources`).
- [ ] Add `GaugeReflectionState` struct and one-time init in
      `ensure_overlay_resources` (or equivalent device-create path).
- [ ] Compile and embed the two remap shaders.
- [ ] Wire `render_gauge_remap` into the existing
      `hooked_clear_render_target_view` (first eye clear per frame).
- [ ] Add `[gauge_reflection]` INI section + hot-reload parse.
- [ ] Set CMakeLists.txt `OUTPUT_NAME` to
      `ClodVrOverlayProbe_gauge_reflection`.
- [ ] Build via the established VsDevCmd command.
- [ ] Unload Plan A DLL, inject test DLL.
- [ ] Confirm log line "Gauge reflection PS identified".
- [ ] Toggle `enabled=1` and observe in VR.

---

## Risks

1. **Alpha-channel preservation.** Our substitute RT must be
   R8G8B8A8_UNORM (or BC3) - the shader's `alphaTestGE` (`discard_nz` on
   `r0.w`) shapes the reflection. If alpha is wrong the reflection becomes
   either solid blocks or invisible. Verify by sampling the substitute and
   the original both have similar alpha distributions.

2. **First-frame bootstrap.** The cached original SRV pointer is unknown
   until the first PSSetShaderResources fires with the gauge PS bound. For
   one frame we have no remap content; the player sees the unchanged
   fisheye. Acceptable.

3. **Existing per-eye Phong specular.** The shader's specular highlight
   already uses `eyePos_virt`. If `eyePos_virt` is properly per-eye in VR,
   the specular dot will already shift slightly with head movement; you may
   see this become visible once the static fisheye stops dominating. If it
   does not, that is a separate question about how the MEV VR mod updates
   `eyePos_virt` - out of scope for this plan.

4. **Mono vs stereo.** The substitute is bound for both eyes
   (EID 1721 and 4808). For a true stereo reflection you would generate
   two slightly-different substitutes keyed on each eye's HMD-relative
   position and bind a different SRV per eye. For first pass: mono works -
   inter-eye separation (~6 cm) is small relative to perceived reflected
   distance.

5. **`PSSetShaderResources` fires very frequently.** Keep the hook body to
   pointer compares + at most one substitution; no logging inside.

6. **Shader hash stability.** The DXBC hash is content-stable across game
   runs and across reboots, but a game patch that recompiles the gauge
   shader would change the hash and silently break detection. Log the
   "PS identified" line on startup so a missing detection is obvious.

7. **`CreatePixelShader` timing.** The CreatePixelShader hook must be
   installed before the game compiles its shaders. The probe currently
   installs context VTable hooks via `OMSetRenderTargets`-style patching;
   device-level VTable hooks need a device pointer, which the probe gets
   from the first hooked context call. There may be a small window where
   the gauge PS is created before the hook is in place. Mitigation: on
   first call into our context hooks, immediately install the device-level
   `CreatePixelShader` hook, and additionally scan existing pixel shaders
   (`ID3D11Device::CreateDeferredContext`-era enumeration is not available;
   the practical path is to rely on the hook being installed during
   game-startup shader compilation, which the existing probe already
   catches in practice).

---

## Why Not The Other Paths

- **Replace PS 15343 entirely with a custom pixel shader.** The original
  shader does ~444 lines of work: atmospheric scattering, dual-cascade
  shadow PCF, EffShadow PCF (a separate technique), sun lighting, and
  alpha compositing. Reimplementing all of that to gain one UV transform
  would be enormous. Substituting the texture lets us keep all of it.

- **Modify a UV transform constant.** No such constant exists. The shader
  samples `$diffuseTexture` at `v1.xy`, a vertex attribute output from
  VS 15342. There is no `cb` knob that affects UV before the sample.
  Modifying the vertex shader is possible but adds another hook with no
  benefit over texture substitution.

- **Disable only (substitute slot 1 with a 1x1 transparent SRV).** Kills
  the reflection entirely. Useful as a fallback if the remapping causes
  problems. Not the final solution because some subtle reflection on
  gauge glass does sell "real glass" - eliminating it makes dials read as
  matte stickers.

---

## Evidence Provenance

| Finding | Source |
| --- | --- |
| Shader DXBC hash `62ca2cc9-...` | `mcp__renderdoc__disassemble_shader` stage=pixel @ EID 1721, hash line |
| Texture is the reflection content | `mcp__renderdoc__save_texture` ResourceId::15345 -> PNG inspection |
| Texture not shared with other draws | `mcp__renderdoc__find_draws` texture_id=ResourceId::15345 -> 2 matches (1721, 4808) |
| Shader not shared with other draws | `mcp__renderdoc__find_draws` shader_id=ResourceId::15343 -> 2 matches (1721, 4808) |
| Sky-region alpha ~0.145 | `mcp__renderdoc__read_texture_pixels` x=96,y=96,8x8 -> alpha column |
| Draw mesh shape | `mcp__renderdoc__get_draw_call_state` @ EID 1721: `DrawIndexed(1506)` TriangleStrip |
| 5-target G-buffer binding | same call, `render_targets` array |
| Vertex inputs POSITION/NORMAL/TEXCOORD0/1/2 | same call, `shaders.vertex.inputs` |
| PS samples diffuse at `v1.xy` | DXBC line 13 |
| Alpha test discard | DXBC lines 14-15 |
| View-dependent Phong using `eyePos_virt` | DXBC lines 391-401 |
| Atmospheric scattering | DXBC lines 19-196 |
| Dual-cascade shadow PCF | DXBC lines 217-285 |
| EffShadow PCF | DXBC lines 287-381 |
