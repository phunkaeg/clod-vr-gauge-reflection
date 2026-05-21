# Team Fusion — VR-Reactive Gauge Reflection Handoff

Last updated: 2026-05-21 (working PoC confirmed in cockpit)

This is the implementation-relevant handoff from the gauge-reflection PoC. Like
the hand-tracking handoff, it deliberately skips the DLL injection plumbing and
focuses on what transfers cleanly to a native engine fix.

The short version: **the gauge reflection is a baked static texture, and the
native fix is ~5 lines of HLSL in the gauge shader plus one `float4` of per-frame
constant data.** The PoC proves it works by rewriting that texture every frame
from the outside — which is the invasive way to do what the engine could do
trivially from the inside.

---

## The problem in one paragraph

The reflection painted on instrument-glass faces (the curved "fisheye" image of
the canopy and cockpit interior you see on a dial when light catches it) is a
**single baked 256×256 image**, alpha-blended over the dial by one dedicated draw
per eye. Because it's a static texture and not a runtime reflection, it does not
move when the pilot moves their head. On a flat 2D monitor that's acceptable —
the reflection was authored for a roughly fixed eyepoint. In VR, where the head
moves freely, the reflection is visibly "painted on" and breaks immersion: it
should slide across the glass as you lean and look around, and it doesn't.

---

## Proven PoC results

- The exact gauge reflection texture can be identified at runtime and its content
  rewritten every frame with a UV-remapped (panned/zoomed) copy of itself.
- Driving that UV remap from live HMD pitch/yaw **and** head position makes the
  reflection slide across the glass as the pilot moves — confirmed visually in
  the Spitfire cockpit.
- The remap is cheap enough to run live once throttled (see performance note).
- Direction, sensitivity, smoothing, and zoom are all tunable; the "feel" lands
  in a sensible place quickly.

This is proof the *visual* is right and worth shipping. The PoC mechanism (CPU
re-encode of a BC-compressed texture every frame) is **not** how you'd want to
ship it — the native path below is far cheaper and cleaner.

---

## What the reflection actually is (RenderDoc-confirmed)

From capture `Launcher64_2026.05.18_06.10.48_frame5545.rdc`:

```text
Texture:        ResourceId::15345, 256×256, BC3_UNORM_SRGB (DXGI fmt 78), full mip chain
Bound as:       $diffuseTexture (PS SRV slot 1)
Pixel shader:   DXBC hash 62ca2cc9-bd1711a5-15b4b612-50a601ab
Draw:           DrawIndexed(1506), TriangleStrip
Draw count:     exactly 2 per frame (one per eye), at EID 1721 and EID 4808
Writes to:      the 5-target deferred G-buffer (so the reflection goes through
                the normal deferred-lit cockpit path, not a forward overlay)
```

The image content is a strongly-curved-sphere ("fisheye") projection of the whole
cockpit interior + canopy, with a fairly uniform low alpha (~0.145, i.e. ~0x25 in
the BC3 8-bit alpha) so it reads as a faint glassy overlay on the dial face.

---

## The native fix (recommended)

In the `.cg`/HLSL source that compiles to PS `62ca2cc9-bd1711a5-15b4b612-50a601ab`,
the reflection is sampled from `$diffuseTexture` at the dial's surface UV. The fix
is to offset/scale that UV by an HMD-derived term before the sample:

```hlsl
// New cbuffer data, populated per frame by the engine from HMD pose:
//   _GaugeUvScale  : float2  (zoom; 1.0 = current look, >1 = tighter window)
//   _GaugeUvOffset : float2  (pan; derived from HMD pitch/yaw + head position)

float2 uv_reflect = (v_dialUV - 0.5) * _GaugeUvScale
                  + 0.5
                  + _GaugeUvOffset;

float4 reflection = $diffuseTexture.Sample(samp, uv_reflect);  // was: Sample(samp, v_dialUV)
```

That's the whole shader change. Add one `float4` to an existing cbuffer (`xy` =
offset, `zw` = scale, or split as you prefer) and write it once per frame.

### Deriving `_GaugeUvOffset` from HMD pose

This is the math the PoC uses (see `remap_rgba()` in
`src/dllmain - gauge reflection test.cpp`). Per eye/frame:

```text
yaw, pitch       = HMD orientation (radians), relative to the seated-neutral facing
dx, dy           = HMD translation (metres) from the seated-neutral head position

offset.u = sign_ru * (yaw   * pan_per_radian) + sign_pu * (dx * pos_sensitivity)
offset.v = sign_rv * (-pitch * pan_per_radian) + sign_pv * (-dy * pos_sensitivity)
```

Notes that mattered in practice:

- **Direction is inverted for a real reflection.** Looking right should slide the
  reflected image left (like a real mirror/glass), so the rotation and position
  signs are negated relative to a naive "follow the head" mapping. The PoC exposes
  per-axis sign flips because the correct sign depends on dial orientation /
  texture handedness; expect to confirm it per cockpit. Defaults in the PoC INI
  are all-inverted.
- **Smoothing is needed.** Raw HMD pose fed straight into the UV jitters from
  tracking micro-noise. A cheap exponential moving average on yaw/pitch/dx/dy
  (PoC default ~0.6) removes it. In a native per-frame path running at full
  framerate this is less critical than in our throttled PoC, but still worth a
  light filter.
- **Neutral reference.** The PoC captures the first valid HMD pose as the "seated
  neutral" zero. Natively you'd want the same head-anchor the cockpit already uses
  for the seated eyepoint, so the reflection is centred when the pilot is in the
  default position.
- **Physically-correct upgrade (optional).** The UV-pan is an approximation of a
  flat-glass reflection. A more correct model computes the reflected view vector
  off the dial's surface normal at `(eyePos - dialCenter)` and indexes the fisheye
  by that vector. For curved instrument glass the simple UV-pan already reads
  well; the reflection is subtle enough that the approximation holds up.

---

## Why this is per-aircraft

**Each aircraft has its own baked fisheye**, because each is a render of that
specific cockpit's canopy and interior geometry. There is no shared reflection
image. That has two consequences for a native implementation:

1. **The shader code is universal, the asset is not.** The 5-line UV-transform fix
   lives in one shared gauge shader and works for every aircraft unchanged. But it
   only *looks right* if it's transforming the correct per-aircraft fisheye, and if
   the pan calibration suits that cockpit's geometry.

2. **Calibration is per-aircraft (and possibly per-gauge).** `pan_per_radian`,
   `pos_sensitivity`, the zoom, and the per-axis sign flips depend on:
   - how the fisheye was authored (its centre, its field of view, its handedness),
   - the dial's physical orientation and size in that cockpit,
   - how far the reflection should believably travel for a given head movement.

   A Spitfire value won't be correct for a Bf 109 or a Blenheim. The cleanest
   native design is to drive these from the **per-aircraft cockpit definition**
   (the same data that already places dials and defines the fisheye asset), so each
   aircraft author can tune the reflection's travel without touching shader code.

In other words: ship the shader fix once; expose 3–4 tuning scalars per aircraft
(pan-per-radian, pos-sensitivity, zoom, axis signs) in the cockpit data, and let
whoever authors the fisheye set them. The PoC's INI knobs map 1:1 to those
scalars.

---

## Finding the shader source file

Per Ole's dev-workflow notes (2026-05-21):

> Launch with `-debugshaders`. The fully-expanded shader source (all includes
> resolved) is written to `cache/shaders_debug_src/`. Find the file whose compiled
> DXBC hash matches `62ca2cc9-bd1711a5-15b4b612-50a601ab` — that's the gauge
> reflection pixel shader, and the `$diffuseTexture.Sample(...)` call inside it is
> the line to wrap with the UV transform above.

Shader hot-reload (MEV v85+, in-game dev menu) means the 5-line change can be
tested live without a full rebuild. Hard constraint from Ole: do **not** edit
`ClipmapsCommon.h`, `Common.h`, or `constants.h` during in-game reloads — that
triggers a recompile-everything pass that crashes the game. The gauge `.cg` and a
new cbuffer member elsewhere should be safe. Use windowed mode for shader dev.

---

## Performance note (PoC only — not relevant to the native fix)

The PoC pays a heavy cost the native path completely avoids: it can't change what
the shader samples, so it rewrites the *texture content* every frame, which means
a CPU bilinear remap + BC3 re-encode of a 256×256 image, ~3× per frame. That had
to be throttled (default 30–45 Hz) to stay playable. **The native fix has none of
this cost** — it samples the unmodified texture at a shifted UV, which is free.
This is the single biggest reason to do it natively rather than ship the PoC.

---

## Suggested native milestones

1. **Plumb the constant.** Add `_GaugeUvOffset`/`_GaugeUvScale` (one `float4`) to
   the cbuffer the gauge PS already reads, written once per frame.
2. **Wrap the sample.** Apply the UV transform in the gauge PS (`-debugshaders` to
   locate it; hot-reload to iterate).
3. **Drive from HMD pose.** Compute the offset from per-eye HMD orientation +
   head-position delta from the seated neutral, with a light smoothing filter and
   the reflection-correct (inverted) signs.
4. **Per-aircraft calibration.** Surface pan-per-radian, pos-sensitivity, zoom,
   and axis signs in the per-aircraft cockpit data so fisheye authors can tune
   travel without shader edits.
5. **Validate per cockpit.** Confirm signs and travel feel right in each aircraft
   — they will differ.

---

## Files / references

| File | Role |
| --- | --- |
| `src/dllmain - gauge reflection test.cpp` | PoC source. `remap_rgba()` is the reference UV-from-pose math. |
| `build/ClodVrOverlayProbe_gauge_reflection_test.dll` | Working PoC, for live demonstration. |
| `GAUGE_REFLECTION_PROGRESS.md` | Full reverse-engineering journey and D3D11 findings. |
| `analysis/dial_diffuse_15345.png` | The original baked fisheye, exported from RenderDoc — visual reference. |
| `RenderDocCaptures/Launcher64_2026.05.18_06.10.48_frame5545.rdc` | Source capture. Reflection draws at EID 1721 / 4808. |
