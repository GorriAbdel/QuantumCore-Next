#pragma once
#include <array>
#include <cstdint>

namespace qcn {

struct PassConfig {
  float scale = 1.0f;   // 0.50..1.00 (Pass 1 is always forced to 1.00)
  int network = 1;      // 1 = Network A (preset 1), 2 = Network B (preset 2)
  int style = 0;        // 0 = Default, 1 = Natural, 2 = Cinematic
  float damp = 1.0f;    // Pass damping applied in HostResolve (defaults: 1.00 / 0.88 / 0.80)
};

struct Settings {
  bool enabled = true;
  bool use_game_guides = true;
  bool before_fg = true;

  int passes = 3;   // 1..3
  std::array<PassConfig, 3> pass = {{
      {1.00f, 1, 0, 1.00f},
      {0.90f, 1, 0, 0.88f},
      {0.85f, 1, 0, 0.80f},
  }};

  float intensity = 1.00f;        // 0..3 (0..1 native NR, >1 excess gain in Compose)
  float local_tone = 0.50f;       // 0..2
  float local_structure = 1.00f;  // 0..2
  float skin_structure = 0.85f;   // 0..2

  float rim_guard = 0.15f;        // 0..1 (raised up to 2x at real moving borders > 0.75px..4px)
  float edge_guard = 0.85f;       // 0..1 (Compose 2x2/3x3 luma-similarity weight)
  float low_light = 0.25f;        // 0..1 (low-light 3x3 edge-aware denoise below 4%..30% luma)
  float keep_colours = 0.00f;     // 0..1 (hue-preserving luma transfer)
  float sharpness = 0.00f;        // 0..1 (CAS with headroom scaling)

  float brightness = 0.00f;       // -1..1
  float contrast = 0.00f;         // -1..1
  float saturation = 0.00f;       // -1..1
  float warmth = 0.00f;           // -1..1
};

Settings GetSettings();
void SetSettings(const Settings& s);
void LoadSettings();
void SaveSettings();

}  // namespace qcn
