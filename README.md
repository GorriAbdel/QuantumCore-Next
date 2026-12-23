# QuantumCore-Next

Clean-room ReShade C++20 D3D12 Neural Rendering add-on (`v0.4.0`):
- **Direct SDR pipeline** (zero SDR `COMPRESS` — crisp daylight highlights without speckles)
- **Raw DLSS guide contract** (`sl_dlss_nr` / `OptiScaler` `NR-MOTION-METADATA.md`)
- **Zero-hazard Before-FG with Smooth Dual-UAV HUD Preservation** (proportional lerp via per-format `UAV_TYPED_LOAD`)
- **OptiScaler Superior 3x3 Joint-Bilateral `HostResolve`** with per-pass `Lighting` / `Detail` split
- **Optional `SkinPost` kernel** (calibrated warm-skin mask, depth curvature rejection, `Skin Light/Detail`, R11 linear `Skin Colours`, 8-tap golden-angle `Skin Scatter`, `Preview Mask`)
- **Live Flow shaders** (quarter-res `RimBlur`, `4px/10px` dynamic moving-border guard, 5-tap `EdgeGuard`, low-light shadow denoise, `Near-Black`/highlight guards, single tone-scaled `Prism`, `10x10` LDS CAS, `Grade`, `Compare Split`)
- **Standalone floating Phantom Carbon Noir UI** (single page, rounded lip-gloss obsidian lacquer with metallic silver lettering, content-driven auto-sizing, commit-on-release Pass 2/3 Scale sliders with Shift fine-drag and right-click reset, single-initial model selector `D`/`N`/`C`/`P` with tooltips)
- **User-only preset storage** (`QuantumCoreNext-presets.ini` beside the addon DLL — save, apply, and delete user-saved presets; zero built-in presets or hardcoded slider defaults)
- **7-test D3D12 WARP + CPU math invariant suite**
