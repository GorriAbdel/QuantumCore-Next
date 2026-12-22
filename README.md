# QuantumCore-Next

Clean-room ReShade C++20 D3D12 Neural Rendering addon built from scratch on:
- **Raw DLSS guide contract** (`sl_dlss_nr` / `OptiScaler` `NR-MOTION-METADATA.md` — no custom MV resampling)
- **Zero-hazard Before-FG** (`DLSSG.HUDLess` SRV / `DLSSG.Backbuffer` `CopyResource` + `GENERIC_READ` single-eval target + `VerifySameUnderlying` device identity)
- **OptiScaler Superior 3x3 Joint-Bilateral Residual** (`sigma_rgb = 0.015`, `sigma_xy = 3.0`, bilinear fallback) + **Pass Damping**
- **Live Flow verbatim shaders** (radius-16/step-2 separable cross-bilateral `RimBlur`, 2-ring motion-border `RimFix`, edge-guided `Compose`, hue-preserving `Keep Colours`, CAS + constant-luma `Finish`)
- **D3D12 WARP test suite** + CPU mathematical invariant suite (zero legacy bytecode pins)
