#include "settings.hpp"

#include <reshade.hpp>

#include <algorithm>
#include <cstdio>
#include <mutex>

namespace qcn {
namespace {

std::mutex g_mutex;
Settings g_settings;
constexpr const char* kSection = "QuantumCoreNext";

void ReadBool(const char* key, bool& v) { reshade::get_config_value(nullptr, kSection, key, v); }
void ReadInt(const char* key, int& v, int lo, int hi) {
  reshade::get_config_value(nullptr, kSection, key, v);
  v = std::clamp(v, lo, hi);
}
void ReadFloat(const char* key, float& v, float lo, float hi) {
  reshade::get_config_value(nullptr, kSection, key, v);
  v = std::clamp(v, lo, hi);
}

void WriteBool(const char* key, bool v) { reshade::set_config_value(nullptr, kSection, key, v); }
void WriteInt(const char* key, int v) { reshade::set_config_value(nullptr, kSection, key, v); }
void WriteFloat(const char* key, float v) { reshade::set_config_value(nullptr, kSection, key, v); }

}  // namespace

Settings GetSettings() {
  std::scoped_lock lock(g_mutex);
  return g_settings;
}

void SetSettings(const Settings& s) {
  std::scoped_lock lock(g_mutex);
  g_settings = s;
  g_settings.passes = std::clamp(g_settings.passes, 1, 3);
  g_settings.pass[0].scale = 1.0f;
}

void LoadSettings() {
  Settings s;
  ReadBool("Enabled", s.enabled);
  ReadBool("UseGameGuides", s.use_game_guides);
  ReadBool("BeforeFG", s.before_fg);
  ReadInt("Passes", s.passes, 1, 3);
  for (int i = 0; i < 3; ++i) {
    char key[48] = {};
    std::snprintf(key, sizeof(key), "Pass%d.Scale", i + 1);
    ReadFloat(key, s.pass[i].scale, 0.50f, 1.00f);
    std::snprintf(key, sizeof(key), "Pass%d.Network", i + 1);
    ReadInt(key, s.pass[i].network, 1, 2);
    std::snprintf(key, sizeof(key), "Pass%d.Style", i + 1);
    ReadInt(key, s.pass[i].style, 0, 2);
    std::snprintf(key, sizeof(key), "Pass%d.Damp", i + 1);
    ReadFloat(key, s.pass[i].damp, 0.0f, 1.5f);
  }
  s.pass[0].scale = 1.0f;
  ReadFloat("Intensity", s.intensity, 0.0f, 3.0f);
  ReadFloat("LocalTone", s.local_tone, 0.0f, 2.0f);
  ReadFloat("LocalStructure", s.local_structure, 0.0f, 2.0f);
  ReadFloat("SkinStructure", s.skin_structure, 0.0f, 2.0f);
  ReadFloat("RimGuard", s.rim_guard, 0.0f, 1.0f);
  ReadFloat("EdgeGuard", s.edge_guard, 0.0f, 1.0f);
  ReadFloat("LowLight", s.low_light, 0.0f, 1.0f);
  ReadFloat("KeepColours", s.keep_colours, 0.0f, 1.0f);
  ReadFloat("Sharpness", s.sharpness, 0.0f, 1.0f);
  ReadFloat("Brightness", s.brightness, -1.0f, 1.0f);
  ReadFloat("Contrast", s.contrast, -1.0f, 1.0f);
  ReadFloat("Saturation", s.saturation, -1.0f, 1.0f);
  ReadFloat("Warmth", s.warmth, -1.0f, 1.0f);
  SetSettings(s);
}

void SaveSettings() {
  const Settings s = GetSettings();
  WriteBool("Enabled", s.enabled);
  WriteBool("UseGameGuides", s.use_game_guides);
  WriteBool("BeforeFG", s.before_fg);
  WriteInt("Passes", s.passes);
  for (int i = 0; i < 3; ++i) {
    char key[48] = {};
    std::snprintf(key, sizeof(key), "Pass%d.Scale", i + 1);
    WriteFloat(key, s.pass[i].scale);
    std::snprintf(key, sizeof(key), "Pass%d.Network", i + 1);
    WriteInt(key, s.pass[i].network);
    std::snprintf(key, sizeof(key), "Pass%d.Style", i + 1);
    WriteInt(key, s.pass[i].style);
    std::snprintf(key, sizeof(key), "Pass%d.Damp", i + 1);
    WriteFloat(key, s.pass[i].damp);
  }
  WriteFloat("Intensity", s.intensity);
  WriteFloat("LocalTone", s.local_tone);
  WriteFloat("LocalStructure", s.local_structure);
  WriteFloat("SkinStructure", s.skin_structure);
  WriteFloat("RimGuard", s.rim_guard);
  WriteFloat("EdgeGuard", s.edge_guard);
  WriteFloat("LowLight", s.low_light);
  WriteFloat("KeepColours", s.keep_colours);
  WriteFloat("Sharpness", s.sharpness);
  WriteFloat("Brightness", s.brightness);
  WriteFloat("Contrast", s.contrast);
  WriteFloat("Saturation", s.saturation);
  WriteFloat("Warmth", s.warmth);
}

}  // namespace qcn
