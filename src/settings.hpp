#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace qcn {

struct PassConfig {
  bool enabled = true;
  float scale = 1.0f;       // 0.67..1.00 (Pass 1 always locked to 1.00)
  int network = 1;          // 1 = Network A (preset 1), 2 = Network B (preset 2)
  int style = 0;            // 0 = Default, 1 = Natural, 2 = Cinematic, 3 = Prism
  float local_tone = 0.00f; // 0..2 (per-pass)
  float light = 1.00f;      // 0..1.5 (Pass 2/3 lighting split)
  float detail = 1.00f;     // 0..1.0 (Pass 2/3 detail split)
};

struct Settings {
  bool enabled = true;
  bool auto_save = true;
  bool auto_protections = true;  // Dynamic rim guard, EdgeGuard, low-light denoise, near-black/highlight guards
  bool panel_open = true;        // Standalone Phantom Carbon Noir floating panel visibility

  std::array<PassConfig, 3> pass = {{
      {true, 1.00f, 1, 0, 0.00f, 1.00f, 1.00f},
      {false, 1.00f, 1, 0, 0.00f, 1.00f, 1.00f},
      {false, 1.00f, 1, 0, 0.00f, 1.00f, 1.00f},
  }};

  float intensity = 1.00f;        // 0..3 (0..1 native NR, >1 excess gain in ComposeFinish)
  float local_structure = 1.00f;  // 0..2

  // Skin controls (work-qc-r8 + OptiScaler Skin Scatter)
  bool skin_preview = false;
  bool skin_structure_auto = true;
  float skin_structure = 1.00f;   // 0..2.5 (used when skin_structure_auto is false)
  float skin_colours = 0.00f;     // 0..1 (linear R11 chroma preservation)
  float skin_light = 1.00f;       // 0..2
  float skin_detail = 1.00f;      // 0..2
  float skin_scatter = 0.00f;     // 0..1 (8-tap golden-angle SSS)
  bool skin_curved_only = true;   // Reject flat walls via depth curvature when depth is available
  bool skin_calibrated = false;
  float skin_hue_lo = -14.0f;
  float skin_hue_hi = 48.0f;
  float skin_sat_lo = 0.18f;
  float skin_sat_hi = 0.58f;

  // Colours & Finish (Live Flow)
  float keep_colours = 0.00f;     // 0..1
  float sharpness = 0.00f;        // 0..1 (10x10 LDS CAS)
  float brightness = 0.00f;       // -1..1
  float contrast = 0.00f;         // -1..1
  float saturation = 0.00f;       // -1..1
  float warmth = 0.00f;           // -1..1

  // Compare split
  bool compare_enabled = false;
  float compare_split = 0.50f;    // 0.05..0.95

  int active_preset = -1;         // -1 = none, 0..N-1 in ListPresets()
};

Settings GetSettings();
void SetSettings(const Settings& s);
void ResetSettingsToDefaults();
void SetAddonModule(void* hmodule);
void LoadSettings();
void SaveSettings();

// User-saved presets stored in QuantumCoreNext-presets.ini beside the addon DLL.
std::vector<std::string> ListPresets();
bool ApplyPreset(int index);
bool SaveNamedPreset(const std::string& name);
bool DeleteNamedPreset(const std::string& name);

}  // namespace qcn
