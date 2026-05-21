# CloD VR Gauge Reflection PoC

A proof-of-concept that makes the baked instrument-glass reflections in
**IL-2 Sturmovik: Cliffs of Dover** (Team Fusion / MEV) respond to head
movement in VR.

On a flat monitor the reflection painted on a dial face was authored for a
roughly fixed eyepoint, so a static image looks fine. In VR the head moves
freely and the reflection is visibly "painted on" — it should slide across the
glass as you lean and look around. This PoC makes it do that, by identifying the
gauge's reflection texture at runtime and rewriting its content every frame with
a UV-remapped (panned/zoomed) copy driven by live HMD pose.

It is a **research / handoff prototype**, intended to demonstrate the effect and
point Team Fusion at a tiny native shader-level fix. See
[`TEAM_FUSION_GAUGE_REFLECTION_HANDOFF.md`](TEAM_FUSION_GAUGE_REFLECTION_HANDOFF.md)
for the implementation-relevant writeup aimed at engine programmers.

> **Note:** this works by injecting a DLL into the game process for the duration
> of a session. It does not modify any game files. It is a developer/modding tool
> for a game you own, built in coordination with the Team Fusion modding team.

## How it works (short version)

- Hook `ID3D11Device::CreateTexture2D` (device vtable — shared module memory,
  safe to hook) to track every 256×256 `BC3_UNORM_SRGB` texture the game creates.
- The game uploads texture content via staging copies (no `pInitialData`), so the
  gauge fisheye is identified later, at runtime, by a staging-readback +
  alpha-range signature check from inside the `ClearRenderTargetView` hook.
- Once found, decode its BC3 mip 0 to RGBA as the remap source.
- Every frame (throttled), compute a UV pan/zoom from HMD pitch/yaw + head
  position, bilinear-remap the source, re-encode to BC3, and `UpdateSubresource`
  the gauge texture in place. The game's own shader samples the modified texture,
  so atmospherics/lighting stay intact.

Full reverse-engineering journey and D3D11 findings are in
[`GAUGE_REFLECTION_PROGRESS.md`](GAUGE_REFLECTION_PROGRESS.md); the original
architectural plan is in [`GAUGE_REFLECTION_PLAN.md`](GAUGE_REFLECTION_PLAN.md).

## Build

Requires a Visual Studio 2022 developer environment and CMake.

```powershell
cmake -S . -B build
cmake --build build --config Release
```

`build_test.bat` is a convenience wrapper that sets up the VS dev shell and
builds Release. Output:

- `build/ClodVrOverlayProbe_gauge_reflection_test.dll` — the probe
- `build/inject_probe.exe` — the injector

`third_party/openvr/openvr.h` is Valve's OpenVR SDK header (carries its own
license), vendored for the HMD pose query.

## Run

Launch Cliffs of Dover to the main menu, then:

```powershell
cd build
.\inject_probe.exe --unload                                  # clear any prior inject
.\inject_probe.exe .\ClodVrOverlayProbe_gauge_reflection_test.dll
```

`inject_probe.exe` finds `Launcher64.exe` by process name (pass a PID as a final
argument if multiple are running). `--unload` removes the DLL and restores the
gauge texture to its original baked image. The log is written to
`%TEMP%\ClodVrOverlayProbe.log`, flushed per line.

Place `ClodVrOverlayProbe.ini` next to the injector (or in the working
directory the DLL resolves to). All `[gauge_reflection]` values hot-reload while
injected — no re-inject needed to retune.

## Tuning (`[gauge_reflection]`)

| Key | Default | Meaning |
|---|---|---|
| `enabled` | 1 | Master switch for the effect |
| `zoom` | 6 | Higher = tighter window of the fisheye shown |
| `pan_per_radian` | 0.15 | Reflection travel per radian of head rotation |
| `pos_sensitivity` | 0.2 | Reflection travel per metre of head movement |
| `pose_smoothing` | 0.6 | 0 = raw, higher = smoother but laggier |
| `rot_invert_u/v` | 1 | Flip rotation→UV sign (real reflections invert) |
| `pos_invert_u/v` | 1 | Flip position→UV sign |
| `update_rate_hz` | 30 | Texture re-encode cadence cap (perf) |
| `ignore_signature` | 1 | Capture first 256×256 BC3_SRGB without alpha check |

These are per-cockpit in nature: each aircraft has its own baked fisheye, so the
correct signs and travel differ between aircraft. See the handoff doc.

## Status

Working PoC — confirmed in the Spitfire cockpit responding to both HMD rotation
and position. The per-frame BC3 re-encode is the only real cost and is throttled;
a native engine fix (a UV transform in the gauge pixel shader fed by one `float4`
of per-frame constant data) would be far cheaper and is the recommended path.

## Repository layout

```
src/dllmain - gauge reflection test.cpp   the probe (hooks, BC3 codec, UV remap)
src/inject_probe.cpp                       the injector
CMakeLists.txt / build_test.bat            build
ClodVrOverlayProbe.ini                     runtime config (hot-reload)
analysis/dial_diffuse_15345.png            the original baked fisheye (reference)
third_party/openvr/openvr.h                Valve OpenVR SDK header
*.md                                       handoff + reverse-engineering notes
```

## License

Released under the [MIT License](LICENSE) — free to use, modify, and
redistribute. `third_party/openvr/openvr.h` is Valve's OpenVR SDK header and is
covered by its own (BSD-3-Clause) license as noted in the file.
