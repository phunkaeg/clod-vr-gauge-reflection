# Gauge Reflection — Implementation Progress Log

Status as of 2026-05-20.

Companion to `GAUGE_REFLECTION_PLAN.md` (the original architectural plan) and
`THINGS_TO_SOLVE.md` section 7. This doc captures the journey: what was tried,
why each approach broke, what was learned about D3D11 / Cliffs internals, and
where we currently are.

---

## TL;DR

**Status as of 2026-05-21: WORKING.** First end-to-end VR-reactive gauge
reflection confirmed visually in cockpit. HMD rotation AND position both
contribute to the visible window of the fisheye. Performance still needs
tuning (45 Hz throttle in place, optimization headroom available).

Goal: replace the static fisheye reflection painted on instrument gauges with
a per-frame UV-remapped version of itself driven by HMD pitch/yaw.

Original plan (`GAUGE_REFLECTION_PLAN.md`): hook `PSSetShaderResources`,
substitute the bound SRV with a substitute we re-render each frame.

What we discovered along the way:
1. D3D11 immediate context vtables are **per-instance heap memory**, so vtable
   hooks on the context don't reach the game's context.
2. The functions the vtable slots point at, however, are in shared `d3d11.dll`
   code — so **inline hooks** on those function addresses work for every
   context.
3. But the MSVC x64 prologues of `PSSetShader` and `PSSetShaderResources`
   contain stack-relative writes (`mov [rsp+X], reg`) that make naive
   12-byte inline patching corrupt the function: any extra return-address our
   hook adds to RSP shifts those stack-relative accesses by 8 bytes.

Resolution: pivot from "substitute the SRV at bind time" to "rewrite the
underlying texture content per frame via `UpdateSubresource`". This avoids
hooking the unsafe functions entirely. The current build is in this state,
awaiting the next round of diagnostics to confirm the gauge texture is
identified at creation time.

---

## Why this is harder than it sounds

The Spitfire gauge reflection looks wrong in VR because it's a **single baked
fisheye image** (`ResourceId::15345`, 256x256 BC3_UNORM_SRGB) alpha-blended
over every dial face by a single dedicated draw call per eye
(EIDs 1721, 4808 in `Launcher64_2026.05.18_06.10.48_frame5545.rdc`). The
image shows the entire canopy and cockpit interior as if reflected off a
strongly-curved sphere; it doesn't shift with head movement because it isn't
a runtime reflection — it's just a texture.

To make it head-responsive, we need to dynamically modify either:
- **What gets sampled** (substitute the SRV) — requires hooking
  `PSSetShaderResources` to swap the bound view
- **What the SRV resolves to** (modify the texture content) — requires
  identifying the texture and updating it per frame

Both paths require detecting the gauge geometry, both depend on intercepting
D3D11 calls, and both have to do so without crashing a 14-year-old
multithreaded game engine running through a third-party VR mod.

---

## Attempt log

### 1. Inline hook on `PSSetShader` + `PSSetShaderResources` (first build)

Plan: Inline 12-byte patch on the three context methods plus a vtable hook
for `CreatePixelShader` on the device.

```
- CreatePixelShader      (device VTable slot 15) — vtable hook
- PSSetShader            (context VTable slot 9) — inline hook
- PSSetShaderResources   (context VTable slot 8) — inline hook
- ClearRenderTargetView  (context VTable slot 50) — inline hook
```

**Result: immediate crash on injection.**

The 12-byte inline hook pattern (`mov rax, hook; jmp rax` overwriting the
first 12 bytes of the function) requires the prologue's first 12 bytes to be
a whole number of complete instructions. Two of the new hook targets had
prologues that didn't satisfy this. We didn't yet know which.

### 2. All-VTable hooks

Pivot: convert all four hooks to vtable hooks (atomic 8-byte pointer swap,
no code patching, no prologue dependency).

**Result: no crash, but `substitutions=0` and `remap_renders=0`.**

The log surfaced the key finding:

```
CreatePixelShader      slot=00007FFBEE33F5C8   <- module memory (d3d11.dll)
PSSetShader            slot=000001DAD578BC08   <- HEAP memory
PSSetShaderResources   slot=000001DAD578BC00   <- HEAP memory
ClearRenderTargetView  slot=000001DAD578BD50   <- HEAP memory
```

**The device vtable is in shared module memory.** A vtable swap on the
device's `CreatePixelShader` slot affects every device created from the
process.

**The context vtable is in heap memory, per-instance.** When we created our
temp device to look up its context's vtable, we patched OUR temp context's
slots. The game's context has its own separate vtable that we never touched.

This was an important architecture lesson: D3D11 contexts (at least
immediate contexts under modern Windows runtimes) are wrapped in a
per-instance dispatcher whose vtable lives in the heap. The functions the
vtable slots point at are still the shared d3d11.dll implementations — only
the indirection layer is per-instance.

### 3. Mixed vtable + inline hooks (CreatePS vtable, three context-method inlines)

Pivot: since the vtable swap doesn't reach the game's context, fall back to
inline-hooking the d3d11.dll functions directly. The game's per-instance
vtable still dispatches to those shared functions, so an inline patch on
the function bytes will catch every call from every context.

Also added a race-safe install pattern: `install_inline_hook` now takes a
`void** real_out` parameter and writes the trampoline pointer **before** the
patch goes in, so any thread entering our hook between "patch armed" and
"`real_*` assigned" still has a valid forward target.

Also added a texture-signature fallback in `PSSetShaderResources` so the
substitution can fire even if `CreatePixelShader` was called before injection
(detect by SRV's underlying texture being 256x256 BC3_UNORM_SRGB).

**Result: crash again, before any hook fired.**

Log got to "Initialisation complete. Awaiting first gauge PS creation." then
crashed. The crash window is the moment after install — i.e. the very first
time the game called one of our newly-inline-patched functions.

### 4. Drop `PSSetShader` hook (rely on texture-signature fallback only)

`PSSetShader` is called the most aggressively of the three (every material
swap). If its prologue isn't 12-byte safe, it would be the first to crash.
Removed it; we can still detect the gauge SRV by texture signature without
tracking the bound shader.

**Result: still crashes.**

So `PSSetShaderResources` is also unsafe to inline-patch with 12 bytes.

### 5. Diagnostic-only prologue dump

Pivot: install only the proven-safe hooks (`CreatePixelShader` vtable,
`ClearRenderTargetView` inline). Skip the unsafe patches. Read the first
48 bytes at each candidate function address and log them.

**Result: no crash. Got the bytes.**

```
PSSetShaderResources  @00007FFBEE2BF5D0:
  [00..0F] 45 85 C0 0F 84 12 01 00 00 48 89 5C 24 18 89 54
  [10..1F] 24 10 55 56 57 41 54 41 55 41 56 41 57 48 83 EC
  [20..2F] 60 4D 8B E9 45 8B F8 48 8D B9 28 FF FF FF 48 8D

PSSetShader            @00007FFBEE2BD0E0:
  [00..0F] 48 89 5C 24 08 57 48 83 EC 20 49 8B F8 4C 8B D2
  [10..1F] 48 8D 99 28 FF FF FF 45 33 DB 45 85 C9 0F 95 C1
  [20..2F] 48 85 D2 74 0F 4C 8B DA 83 BA A8 00 00 00 00 0F

ClearRenderTargetView  @00007FFBEE2B69F0:    (SAFE in baseline)
  [00..0F] 48 85 D2 0F 84 1C 01 00 00 55 53 56 57 41 54 41
  [10..1F] 56 41 57 48 8D 6C 24 D9 48 81 EC 90 00 00 00 48
  [20..2F] 8B 05 EA B5 0D 00 48 33 C4 48 89 45 17 4D 8B F8

OMSetRenderTargets     @00007FFBEE2BB950:    (SAFE in baseline)
  [00..0F] 40 53 55 56 57 41 54 41 55 41 56 41 57 48 81 EC
  [10..1F] D8 00 00 00 48 8B 05 95 66 0D 00 48 33 C4 48 89
  [20..2F] 84 24 C0 00 00 00 4D 8B F1 4C 89 8C 24 80 00 00
```

### 6. Prologue decode

Decoded byte-by-byte:

**`PSSetShaderResources`** (unsafe — two reasons):
```
byte  0-2:  45 85 C0           test r8d, r8d                  (3 bytes)
byte  3-8:  0F 84 12 01 00 00  jz   rel32  +0x112             (6 bytes)  RIP-relative
byte  9-13: 48 89 5C 24 18     mov  [rsp+0x18], rbx           (5 bytes)  STACK WRITE
byte 14-17: 89 54 24 10        mov  [rsp+0x10], edx           (4 bytes)  STACK WRITE
byte 18:    55                 push rbp
byte 19:    56                 push rsi
byte 20:    57                 push rdi
byte 21-22: 41 54              push r12
byte 23-24: 41 55              push r13
byte 25-26: 41 56              push r14
byte 27-28: 41 57              push r15
byte 29-32: 48 83 EC 60        sub  rsp, 0x60                 (4 bytes)  STACK ALLOC
```

Byte 12 lands in the middle of `mov [rsp+0x18], rbx`. Naive 12-byte patch
cuts the function in half.

The deeper problem: even if we patched at a clean instruction boundary, the
`mov [rsp+0x18], rbx` and `mov [rsp+0x10], edx` writes use **absolute**
offsets into the caller's shadow space. Our hook adds an extra return
address via the `call trampoline` instruction, shifting RSP by 8. When the
function later reads back the saved `rbx` via the same offset, it gets the
wrong value.

**`PSSetShader`** (unsafe — stack write on byte 0):
```
byte  0-4:  48 89 5C 24 08     mov  [rsp+8], rbx              (5 bytes)  STACK WRITE
byte  5:    57                 push rdi
byte  6-9:  48 83 EC 20        sub  rsp, 0x20                 (4 bytes)
byte 10-12: 49 8B F8           mov  rdi, r8                   (3 bytes)
```

Same issue, immediately at byte 0.

**`ClearRenderTargetView`** (safe — only because of luck):
```
byte  0-2:  48 85 D2           test rdx, rdx                  (3 bytes)
byte  3-8:  0F 84 1C 01 00 00  jz   rel32  +0x11C             (6 bytes)
byte  9:    55                 push rbp
byte 10:    53                 push rbx
byte 11:    56                 push rsi
byte 12:    57                 push rdi   <- clean boundary at byte 12!
```

Byte 12 lands exactly on the start of `push rdi`. The prologue is pure
pushes after the early-return JZ — no stack-relative writes. The JZ's
displacement IS broken in our trampoline, but `rtv == nullptr` is rare in
practice so the bug never fires. The baseline DLL has gotten away with
this for the lifetime of the project.

**`OMSetRenderTargets`** (safe):
```
byte  0-1:  40 53              push rbx                       (2 bytes)
byte  2:    55                 push rbp
byte  3:    56                 push rsi
byte  4:    57                 push rdi
byte  5-6:  41 54              push r12
byte  7-8:  41 55              push r13
byte  9-10: 41 56              push r14
byte 11-12: 41 57              push r15   <- clean boundary at byte 12
```

Pure pushes, no stack-relative writes, JZ-free.

### 7. Pivot to Option A: `UpdateSubresource`

With `PSSetShaderResources` ruled out as an inline-hookable function
(without bringing in MinHook or writing a naked-asm hook), we changed
strategy: instead of substituting the SRV binding, modify the underlying
texture's content per frame.

New architecture:
1. Hook `CreateTexture2D` (device VTable slot 5 — shared module memory,
   safe to vtable-hook).
2. When a 256x256 BC3_UNORM_SRGB texture is created with initial data, run
   an alpha-endpoint signature check (the captured fisheye has alpha ~0.145
   = 0x25 across most of the image). If it matches, decode the BC3 initial
   data to RGBA8 and stash as the remap source.
3. From inside `ClearRenderTargetView` (proven safe), every frame:
   - Query HMD pitch/yaw.
   - Apply UV transform (zoom + pan) to source RGBA → produce 256x256 RGBA.
   - Encode to BC3_UNORM_SRGB (~200-line min/max block encoder).
   - `ctx->UpdateSubresource(gauge_texture, ...)` from the game's render
     thread — safe, no thread-safety concerns.

Embedded a minimal BC3 codec (~200 lines) for decode of initial data and
per-frame encode of the remapped content.

**Result: hooks installed cleanly, no crash. But `updates=0`.**

The log showed `Gauge fisheye texture captured` then thousands of
`Eye-sized clear (triggered update)` lines, but no visual change. Diagnosis:
**`D3D11_USAGE_IMMUTABLE`** — static asset textures are usually created
immutable, and `UpdateSubresource` silently rejects immutable resources.

### 8. Promote IMMUTABLE → DEFAULT at creation time

Easy fix: in our `CreateTexture2D` hook, if the incoming desc has the gauge
signature AND `Usage == IMMUTABLE`, make a local copy of the desc and change
`Usage` to `DEFAULT` (`CPUAccessFlags = 0`). The game still gets back a
usable texture handle initialized from `pInitialData`. The game uses it
identically. `UpdateSubresource` now works because the texture is mutable.

**Result (this round): `updates=0`, no "Gauge fisheye texture captured"
line at all.**

Either the gauge texture wasn't created in this session (cached from before
injection? different aircraft?), or our hook isn't being called, or the
signature check is rejecting the actual gauge.

### 9. Comprehensive diagnostic build

Added:
- Counter for every `CreateTexture2D` call.
- Verbose logging of the first 20 calls and every 256x256 call regardless
  of format.
- For every 256x256 BC3_UNORM_SRGB candidate, dump the actual alpha
  endpoint bytes at the 5 probe positions the signature check examines.
- INI flag `ignore_signature=1` to bypass the alpha-range check.
- INI flag `verbose_create_log=1` (default on) for the per-call logging.
- Periodic running counts on every 600th eye-clear: total CreateTex2D
  calls, 256x256 calls, 256x256-BC3 calls, captured-yet status.

### 10. Log analysis — the game doesn't pass `pInitialData`

The diagnostic build ran. Final counts: total CreateTexture2D = 9739,
256x256 = 604, 256x256 BC3_UNORM_SRGB = 234. **Captured: 0.**

The log showed that EVERY single CreateTexture2D call has `init=no`. The
game uses the standard D3D11 "upload via staging" pattern:

```
1.  CreateTexture2D(desc{Usage=DEFAULT, MipLevels=9, BindFlags=SHADER_RESOURCE}, init=nullptr)
       -> the long-lived texture (this is what we need to find and update)
2.  CreateTexture2D(desc{Usage=STAGING, CPUAccessFlags=WRITE, MipLevels=1}, init=nullptr)
       -> a transient upload staging at mip 0 resolution
3.  Map(staging) / write content / Unmap(staging)
4.  CopySubresourceRegion(default_tex, mip=0, 0,0,0, staging, 0, nullptr)
5.  Repeat 2-4 for mip 1, mip 2, ... at half-size each
```

This invalidates two of our `CreateTexture2D` hook checks:

| Check | Was | Reality |
| --- | --- | --- |
| `init && init->pSysMem` | required | always false in this game |
| `desc->MipLevels == 1` | required | DEFAULT textures have full mip chains (9 levels for 256x256) |

It also means we **cannot detect the gauge texture by inspecting `pInitialData`
at create time** — the content is uploaded later from a separate staging
texture. We need a different identification path.

Side findings from the log:
- Zero IMMUTABLE textures. The IMMUTABLE->DEFAULT promotion path we added
  is a no-op in this game.
- Many texture formats coexist at 256x256: `fmt=78` (BC3_UNORM_SRGB),
  `fmt=77` (BC3_UNORM), `fmt=72` (BC1_UNORM_SRGB), `fmt=71` (BC1_UNORM),
  `fmt=29` (R8G8B8A8_UNORM_SRGB), `fmt=28` (R8G8B8A8_UNORM). The gauge is
  one of the 234 fmt=78 textures.

### 11. Next: relaxed criteria + staging-readback identification

To find the gauge among 234 BC3_UNORM_SRGB candidates without `pInitialData`
to compare against, the approach is:

1. **Relax capture criteria.** Accept 256x256 BC3_UNORM_SRGB DEFAULT
   textures regardless of mip count or initial data. Track all such
   candidates (AddRef + store in a vector).
2. **Defer identification to runtime.** The texture's content doesn't
   exist at create time; it's filled in by subsequent CopySubresource
   calls. We need to wait until at least mip 0 is populated.
3. **Staging-readback per candidate.** Each `ClearRenderTargetView` fire,
   take one candidate that hasn't been confirmed yet:
   - Create a temporary `USAGE_STAGING` + `CPU_ACCESS_READ` texture matching
     the candidate's mip 0.
   - `CopySubresourceRegion(staging, 0, candidate, mip=0)`.
   - `Map` the staging for READ.
   - Inspect alpha endpoints at probe positions — same signature we'd have
     done on `pInitialData`.
   - `Unmap`, release staging.
   - If signature matches: decode the full BC3 to RGBA8 as our remap source,
     cache the candidate's pointer as the gauge target, release all other
     candidates, start per-frame updates.
   - If not: keep the candidate in the list for re-checking later (its
     content might not have uploaded yet on this pass).
4. **Cap and cycle.** Limit the candidate list to e.g. 100 entries to bound
   memory. Cycle through them across frames rather than all at once.

Cost: one staging copy + Map + signature scan per `ClearRenderTargetView`
fire (~3 per game frame). Each candidate gets checked once per ~30 frames if
we have ~100 candidates — well within budget.

### 12. Remaining unknowns

- **Mip levels.** If the gauge texture has a full mip chain and the GPU
  ever samples below mip 0 for the dial, our content (only updated at
  mip 0) would not be seen. Probably fine for tightly-zoomed dials; if it
  becomes a problem, extend `UpdateSubresource` to all mips by progressive
  downsampling.
- **Multiple matching textures.** If two 256x256 BC3_UNORM_SRGB textures
  happen to have alpha patterns in the `0x10-0x60` range (e.g. another
  faded UI sprite), we'd lock onto the wrong one. Mitigation: the
  signature check could be tightened by also examining a few specific
  RGB values, or by checking that the texture is bound by a specific
  shader. The current single-pass-signature approach is the simplest first
  attempt.
- **MEV mod hooks.** It's possible MEV intercepts `CreateTexture2D` itself
  (it certainly intercepts the rendering pipeline). If MEV's interception
  creates a wrapper texture, our hooked call sees the wrapper, not the
  underlying texture. In practice the log shows real-looking d3d11.dll
  addresses everywhere, suggesting no major interposition layer.

---

## What we know about CloD / MEV's D3D11 layer

These are nontrivial findings that may matter for TFS or for future
prototype work.

### Device vtable: shared module memory

`ID3D11Device` instances share a single vtable in `d3d11.dll`. Confirmed by
the `CreatePixelShader` hook reaching the game's device when installed via
our temp device. **Vtable hooks on device methods reach all devices.**

### Context vtable: per-instance heap memory

`ID3D11DeviceContext` immediate contexts each have their own vtable
allocated on the heap. Confirmed by the slot addresses in the
"all-vtable-hooks" attempt being in the `0x000001DA...` range (heap)
versus the device vtable in `0x00007FFBEE...` (module).

But the function pointers stored in those per-instance vtables all point at
shared functions inside `d3d11.dll`. So **inline hooks on the function
bytes** reach every context — they're the right tool for context-method
hooks.

This is likely a wrapper layer added by the D3D11 runtime (or by an
intercepting SDK like Nsight / debug layer / MEV mod). Vtable-hooking the
context is not effective; inline-hooking the underlying function is.

### Function prologues are not all 12-byte safe

The baseline DLL inline-hooks `OMSetRenderTargets`, `ClearRenderTargetView`,
and (disabled) `VSSetConstantBuffers`. The first two work because their
first 12 bytes happen to be `test + jz + 6 pushes` (`ClearRTV`) or pure
pushes (`OMSetRT`) — no stack-relative writes, byte 12 lands on an
instruction boundary by luck.

For functions whose prologues DO have stack-relative writes (`PSSetShader`,
`PSSetShaderResources`), naive 12-byte inline patching is broken in two
ways:
- Mid-instruction patching corrupts the function code itself.
- Even if we patched at an instruction boundary, the trampoline's `call`
  shifts RSP by 8, so the function's stack-relative reads/writes target
  the wrong absolute addresses.

A proper fix requires a length disassembler + near-trampoline + 5-byte
rel32 jump + naked-asm hook with JMP-not-CALL semantics. That's what
MinHook does. About 2000 lines if vendored.

### Some textures are immutable

`UpdateSubresource` is silently a no-op on `D3D11_USAGE_IMMUTABLE` textures.
Static cockpit assets are typically immutable. Working around it by
promoting `IMMUTABLE` to `DEFAULT` in our `CreateTexture2D` hook is
transparent to the game.

### Frame structure (from RenderDoc captures)

```
ClearRenderTargetView(eye color RT)          <- our update hook fires here
ClearRenderTargetView(depth, intermediate)
...
G-buffer pass (cockpit geometry incl. gauge draw at EID 1721 / 4808)
Deferred lighting (full-screen, reads G-buffer, writes ResourceId::272)
Forward transparent pass (glass, gunsight reticle)
IVRCompositor::Submit                        <- VR mod submit
```

Multiple eye-sized clears happen per frame (the `Eye-sized clear` counter
hits ~3 per frame at 90 FPS). Our texture update fires on every one of
them; the cost is amortized over what's effectively a per-frame operation.

---

## Where Option A could still fail

1. **Game uses `CreateTexture2D1`** (`ID3D11Device3` slot ~41) instead of
   `CreateTexture2D`. Our slot-5 hook would miss it. The diagnostic build
   will tell us — if the call counter stays at 0, this is the issue. Mitigation:
   add a hook on slot 41 as well.

2. **Gauge texture is created before injection and never re-created.** If
   CloD pre-loads cockpit assets once at game startup and reuses them
   across missions, injecting after that point loses the chance. The
   procedure of injecting from the main menu before mission load is
   designed to work around this. If it still fails, we need to find the
   texture via a different path:
   - Hook `CreateShaderResourceView` (also device vtable slot 7, safe).
     When a 256x256 BC3_UNORM_SRGB SRV is created, get its underlying
     texture via `GetResource`, do a staging-texture readback to extract
     the initial content, and cache the texture pointer.
   - The texture would still need to be made mutable for
     `UpdateSubresource` to work — but we can't re-create it after the
     fact. Instead we'd need to: create our own DEFAULT-usage replacement
     texture with the same content, hook `PSSetShaderResources` (still
     unsafe) or use some other path... at which point the substitution
     model returns and we'd need MinHook anyway.

3. **Signature check is too strict.** Different aircraft may have slightly
   different fisheye images with alpha endpoints outside the `0x10-0x60`
   range. The `ignore_signature=1` INI flag is the escape hatch.

4. **First-frame visual flash.** Between texture identification and the
   first `UpdateSubresource` firing, the gauge briefly shows its original
   static fisheye. Probably one frame; imperceptible.

5. **BC3 encoder quality.** The min/max endpoint encoder is simple. The
   re-encoded image may have slight quantization artifacts compared to the
   original. For a 14% alpha overlay on a complex dial face, this should
   be invisible. If not, a better encoder (e.g., real `stb_dxt` instead
   of the embedded minimal version) is a drop-in upgrade.

---

## Notes for the TFS native implementation

If this lands as a native feature in CloD, the cleanest design is:

1. **At cockpit shader creation time** (in the engine's material system),
   ensure the dial reflection shader has a `cbuffer` slot for a UV
   transform matrix.
2. **Per frame, before the gauge draw**, write the UV transform to that
   cbuffer with values derived from `eyePos_virt - dial_center`. The
   reflection then samples a window of the fisheye that shifts as the
   pilot moves. No texture-content modification needed.
3. **Or** drop the baked fisheye entirely and replace it with a
   tiny live environment cubemap rendered from the dial position once or
   twice a second. More expensive but physically correct.

The probe is doing the same thing the engine could do natively - just via a
much more invasive mechanism because it can't touch the shader source.

### Confirmation from TFS shader workflow notes (from Ole, 2026-05-21)

Information shared by Ole (TFS programmer) about how MEV shader development
works independently corroborates our reverse-engineering. Key takeaways:

- **Shader source location**: `MEV/TfsDevelop_1stMine/parts/core/shaders/`.
  `.cg` and `.h` files, treated as HLSL.
- **Same file holds VS + PS**, separated by `#ifdef PIXEL_SHADER` /
  `#ifdef VERTEX_SHADER` switches at compile time.
- **`bDefferedRender` flag** in cbGlobal exists in actual shader source
  (visible in `NewSky_earth.cg`) and switches between the 5-RT G-buffer
  branch and the forward branch. This is the same hybrid-renderer
  architecture we deduced from RenderDoc.
- **Output struct** in the deferred branch is `PixelOut3` with named
  fields `Albedo_Water`, `Normal_River`, `Spec_Pow`, `Depth` - the same
  5-target layout we observed.
- **`_LightDir`, `_DirToSun`, atmospheric scattering** match the source
  verbatim - our `cbGlobal` decoding from `SCENE_LIGHTING_PLAN.md` is
  accurate.
- **Shader hot-reload exists** in MEV v85+ via an in-game dev menu.
  Native shader changes can be tested without rebuilding the game.
- **Debug builds available**: launching with `-debugshaders` writes the
  fully-expanded shader source (with all includes resolved) to
  `cache/shaders_debug_src/`. This is how a DXBC hash can be mapped to a
  source file.
- **Hard constraints** from Ole: do NOT modify `ClipmapsCommon.h`,
  `Common.h`, or `constants.h` while doing in-game reloads - the
  recompile-everything pass crashes the game. Use windowed (not
  fullscreen) mode for shader dev.

### The native fix would be tiny

A native HLSL fix in the gauge reflection shader is essentially:

```hlsl
// In the .cg file that compiles to PS hash 62ca2cc9-bd1711a5-15b4b612-50a601ab,
// just before the existing sample of $diffuseTexture at v1.xy:
float2 uv_remap = (v1.xy - 0.5) * cbGlobal._GaugeUvScale
                + 0.5
                + cbGlobal._GaugeUvOffset;   // populated per-frame from HMD pose
float4 reflection = $diffuseTexture.Sample(samp, uv_remap);
```

Plus two new `float2` slots in `cbGlobal` (or one `float4`), populated by
the engine per frame from HMD position/orientation. ~5 lines of shader
plus ~5 lines of CPU-side constant update.

### Handoff package for TFS

To make the conversation with TFS as efficient as possible, the prototype
should ship alongside:

1. **The DXBC hash and call site**: PS `62ca2cc9-bd1711a5-15b4b612-50a601ab`,
   used by exactly two draws per frame (one per eye), `DrawIndexed(1506)`
   TriangleStrip writing to the 5-target G-buffer at slot 1
   `$diffuseTexture` = 256x256 BC3_UNORM_SRGB. From capture
   `Launcher64_2026.05.18_06.10.48_frame5545.rdc` at EID 1721 / 4808.
2. **The proposed native fix** (5-line HLSL above) plus the math for
   deriving `_GaugeUvOffset` from HMD pose (we have this in
   `remap_rgba()` in the test source).
3. **The working prototype DLL** as proof-of-concept: shows the visual
   improvement once running, lets TFS evaluate the feature before
   committing to ship it natively.
4. **The reverse-engineering documents**: `SCENE_LIGHTING_PLAN.md`,
   `GAUGE_REFLECTION_PLAN.md`, and this file. Saves Ole hours of
   re-deriving findings we already have.

The high-value question for Ole, given the dev workflow info, is:

> Run a `-debugshaders` build, look in `cache/shaders_debug_src/`, find
> the file whose compiled DXBC hash matches `62ca2cc9-bd1711a5-15b4b612-50a601ab`.
> That's the gauge reflection shader. We'd like to propose a 5-line
> HMD-aware UV transform there.

---

## Files involved

| File | Role |
| --- | --- |
| `src/dllmain - gauge reflection test.cpp` | Current standalone test source. Hooks `CreateTexture2D` (vtable) and `ClearRenderTargetView` (inline). Includes minimal BC3 codec and UV-remap function. |
| `build/ClodVrOverlayProbe_gauge_reflection_test.dll` | Build output. Inject via `inject_probe.exe` after launching the game to main menu. |
| `ClodVrOverlayProbe.ini` `[gauge_reflection]` | Runtime config: `enabled`, `zoom`, `pan_per_radian`, `log_diagnostics`, `ignore_signature`, `verbose_create_log`. |
| `analysis/dial_diffuse_15345.png` | The original fisheye texture exported from RenderDoc — visual reference. |
| `RenderDocCaptures/Launcher64_2026.05.18_06.10.48_frame5545.rdc` | Source capture. Reflection draws at EID 1721 (one eye) and 4808 (other). |

---

## Quick reference: hook safety matrix

| Hook target | Vtable slot | Inline-hook safe? | Notes |
| --- | --- | --- | --- |
| `ID3D11Device::CreatePixelShader` | dev[15] | n/a | Vtable hook works — device vtable shared in module memory. |
| `ID3D11Device::CreateTexture2D` | dev[5] | n/a | Same. Currently used. |
| `ID3D11Device::CreateShaderResourceView` | dev[7] | n/a | Same. Fallback path for late-injection detection. |
| `ID3D11DeviceContext::OMSetRenderTargets` | ctx[33] | YES (baseline) | Pure pushes, byte 12 clean. |
| `ID3D11DeviceContext::ClearRenderTargetView` | ctx[50] | YES (baseline) | `test+jz+5 pushes`, byte 12 clean, JZ rarely taken in practice. |
| `ID3D11DeviceContext::PSSetShader` | ctx[9] | NO | Stack write `mov [rsp+8], rbx` at byte 0. |
| `ID3D11DeviceContext::PSSetShaderResources` | ctx[8] | NO | Stack writes at bytes 9 and 14; byte 12 mid-instruction. |
| `ID3D11DeviceContext::VSSetConstantBuffers` | ctx[7] | UNKNOWN | Disabled in baseline; possibly the same family of issues. |

---

## Timeline

| Date | Event |
| --- | --- |
| 2026-05-19 | `GAUGE_REFLECTION_PLAN.md` written. Original substitute-SRV plan. |
| 2026-05-20 | Initial test build with all four inline+vtable hooks. Crashed on injection. |
| 2026-05-20 | All-vtable build: no crash, but no effect (per-instance context vtable). |
| 2026-05-20 | Mixed vtable+inline build: crashed. PSSetShader prologue unsafe. |
| 2026-05-20 | Dropped PSSetShader hook: still crashed. PSSetShaderResources prologue unsafe. |
| 2026-05-20 | Diagnostic prologue dump: identified the actual byte sequences. |
| 2026-05-20 | Option A pivot to `UpdateSubresource`. Texture captured but no visual change → diagnosed as `D3D11_USAGE_IMMUTABLE`. |
| 2026-05-20 | Promote IMMUTABLE → DEFAULT at CreateTexture2D. Current run did not capture the texture at all. |
| 2026-05-20 | Comprehensive diagnostic build added. |
| 2026-05-21 | Log analysis: game uses staging-copy upload pattern (no `pInitialData`). All `MipLevels=9`. 234 256x256 BC3_UNORM_SRGB candidates exist but none were captured. |
| 2026-05-21 | Next iteration designed: relax create-time criteria, defer identification via staging-readback in `ClearRenderTargetView`. |
| 2026-05-21 | Staging-readback identification implemented and tested. Gauge texture captured successfully via alpha-range signature. Visual response to head rotation confirmed. Performance issue: ~3 updates per frame, ~90 ms CPU. |
| 2026-05-21 | Performance throttle (`update_rate_hz`, default 45) and HMD positional offset (`pos_sensitivity`, default 0.5) added. Position delta measured from initial pose at injection. |
| 2026-05-21 | TFS shader workflow notes received from Ole, confirming hybrid-renderer architecture and `bDefferedRender` switch. Identified native shader-level fix as ~5 LOC. Updated this doc with handoff package contents. |
| 2026-05-21 | **MILESTONE: end-to-end VR reflection working in cockpit.** First successful visual: gauge fisheye now responds to both HMD rotation and HMD position. Performance still needs tuning but the feature is real. |
