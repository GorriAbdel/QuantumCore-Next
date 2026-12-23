#pragma once
#include <array>
#include <cstdint>

namespace qcn {

struct PassConfig {
  float scale = 1.0f;   // 0.50..1.00 (Pass 1 is always locked to 1.00)
  int network = 1;      // 1 = Network A (preset 1), 2 = Network B (preset 2)
  int style = -1;       // -1 = Same as global (Pass 2..3), 0 = Default, 1 = Natural, 2 = Cinematic, 3 = Prism
};

struct Settings {
  bool enabled = true;
  bool auto_protections = true;   // Auto highlight COMPRESS, 2-5px moving-border rim guard, low-light shadow denoise

  int passes = 3;   // 1..3
  std::array<PassConfig, 3> pass = {{
      {1.00f, 1, 0},
      {0.90f, 1, -1},
      {0.85f, 1, -1},
  }};

  int style = 0;                  // Global style: 0 = Default, 1 = Natural, 2 = Cinematic, 3 = Prism
  float intensity = 1.00f;        // 0..3 (0..1 native NR, >1 excess gain in Compose)
  float local_tone = 0.50f;       // 0..2 (sent to all active passes)
  float local_structure = 1.00f;  // 0..2
  float skin_structure = 0.85f;   // 0..2.5

  float keep_colours = 0.00f;     // 0..1 (hue-preserving luma transfer)
  float sharpness = 0.00f;        // 0..1 (10x10 LDS CAS with headroom scaling)
  float compare = 0.00f;          // 0..1 (0 = off, >0 vertical split divider)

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
