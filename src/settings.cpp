#include "settings.hpp"

#include <Windows.h>
#include <reshade.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace qcn {
namespace {

std::mutex g_mutex;
Settings g_settings;
HMODULE g_module = nullptr;
constexpr const char* kSection = "QuantumCoreNext";

void ReadBool(const char* key, bool& v) { reshade::get_config_value(nullptr, kSection, key, v); }
void ReadInt(const char* key, int& v, int lo, int hi) {
  reshade::get_config_value(nullptr, kSection, key, v);
  v = std::clamp(v, lo, hi);
}
void ReadFloat(const char* key, float& v, float lo, float hi) {
  reshade::get_config_value(nullptr, kSection, key, v);
  if (!std::isfinite(v)) v = lo;
  v = std::clamp(v, lo, hi);
}

void WriteBool(const char* key, bool v) { reshade::set_config_value(nullptr, kSection, key, v); }
void WriteInt(const char* key, int v) { reshade::set_config_value(nullptr, kSection, key, v); }
void WriteFloat(const char* key, float v) { reshade::set_config_value(nullptr, kSection, key, v); }

void ClampSettings(Settings& s) {
  s.pass[0].enabled = true;
  s.pass[0].scale = 1.0f;
  for (int i = 0; i < 3; ++i) {
    if (i > 0) s.pass[i].scale = std::clamp(s.pass[i].scale, 0.67f, 1.00f);
    s.pass[i].network = std::clamp(s.pass[i].network, 1, 2);
    s.pass[i].style = std::clamp(s.pass[i].style, 0, 3);
    s.pass[i].local_tone = std::clamp(s.pass[i].local_tone, 0.0f, 2.0f);
    s.pass[i].light = std::clamp(s.pass[i].light, 0.0f, 1.5f);
    s.pass[i].detail = std::clamp(s.pass[i].detail, 0.0f, 1.0f);
  }
  s.intensity = std::clamp(s.intensity, 0.0f, 3.0f);
  s.local_structure = std::clamp(s.local_structure, 0.0f, 2.0f);
  s.skin_structure = std::clamp(s.skin_structure, 0.0f, 2.5f);
  s.skin_colours = std::clamp(s.skin_colours, 0.0f, 1.0f);
  s.skin_light = std::clamp(s.skin_light, 0.0f, 2.0f);
  s.skin_detail = std::clamp(s.skin_detail, 0.0f, 2.0f);
  s.skin_scatter = std::clamp(s.skin_scatter, 0.0f, 1.0f);
  s.skin_hue_lo = std::clamp(s.skin_hue_lo, -60.0f, 80.0f);
  s.skin_hue_hi = std::clamp(s.skin_hue_hi, s.skin_hue_lo + 4.0f, 100.0f);
  s.skin_sat_lo = std::clamp(s.skin_sat_lo, 0.0f, 0.90f);
  s.skin_sat_hi = std::clamp(s.skin_sat_hi, s.skin_sat_lo + 0.05f, 1.0f);
  s.keep_colours = std::clamp(s.keep_colours, 0.0f, 1.0f);
  s.sharpness = std::clamp(s.sharpness, 0.0f, 1.0f);
  s.brightness = std::clamp(s.brightness, -1.0f, 1.0f);
  s.contrast = std::clamp(s.contrast, -1.0f, 1.0f);
  s.saturation = std::clamp(s.saturation, -1.0f, 1.0f);
  s.warmth = std::clamp(s.warmth, -1.0f, 1.0f);
  s.compare_split = std::clamp(s.compare_split, 0.05f, 0.95f);
  s.active_preset = std::clamp(s.active_preset, -1, 64);
}

std::filesystem::path PresetsPath() {
  wchar_t buf[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameW(g_module, buf, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    return std::filesystem::path(buf).parent_path() / L"QuantumCoreNext-presets.ini";
  }
  return std::filesystem::path(L"QuantumCoreNext-presets.ini");
}

std::string TrimWhitespace(const std::string& raw) {
  const auto first = raw.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  const auto last = raw.find_last_not_of(" \t\r\n");
  return raw.substr(first, last - first + 1);
}

void SerializeKv(std::ostream& out, const Settings& s) {
  for (int i = 0; i < 3; ++i) {
    out << "Pass" << (i + 1) << ".Enabled=" << (s.pass[i].enabled ? 1 : 0) << "\n";
    out << "Pass" << (i + 1) << ".Scale=" << s.pass[i].scale << "\n";
    out << "Pass" << (i + 1) << ".Network=" << s.pass[i].network << "\n";
    out << "Pass" << (i + 1) << ".Style=" << s.pass[i].style << "\n";
    out << "Pass" << (i + 1) << ".LocalTone=" << s.pass[i].local_tone << "\n";
    out << "Pass" << (i + 1) << ".Light=" << s.pass[i].light << "\n";
    out << "Pass" << (i + 1) << ".Detail=" << s.pass[i].detail << "\n";
  }
  out << "Intensity=" << s.intensity << "\n";
  out << "LocalStructure=" << s.local_structure << "\n";
  out << "SkinStructureAuto=" << (s.skin_structure_auto ? 1 : 0) << "\n";
  out << "SkinStructure=" << s.skin_structure << "\n";
  out << "SkinColours=" << s.skin_colours << "\n";
  out << "SkinLight=" << s.skin_light << "\n";
  out << "SkinDetail=" << s.skin_detail << "\n";
  out << "SkinScatter=" << s.skin_scatter << "\n";
  out << "SkinCurvedOnly=" << (s.skin_curved_only ? 1 : 0) << "\n";
  out << "KeepColours=" << s.keep_colours << "\n";
  out << "Sharpness=" << s.sharpness << "\n";
  out << "Brightness=" << s.brightness << "\n";
  out << "Contrast=" << s.contrast << "\n";
  out << "Saturation=" << s.saturation << "\n";
  out << "Warmth=" << s.warmth << "\n";
}

void ApplyKv(Settings& s, const std::string& k, const std::string& v) {
  auto to_f = [&]() { return std::strtof(v.c_str(), nullptr); };
  auto to_i = [&]() { return std::atoi(v.c_str()); };
  for (int i = 0; i < 3; ++i) {
    const std::string pfx = "Pass" + std::to_string(i + 1) + ".";
    if (k == pfx + "Enabled") { s.pass[i].enabled = to_i() != 0; return; }
    if (k == pfx + "Scale") { s.pass[i].scale = to_f(); return; }
    if (k == pfx + "Network") { s.pass[i].network = to_i(); return; }
    if (k == pfx + "Style") { s.pass[i].style = to_i(); return; }
    if (k == pfx + "LocalTone") { s.pass[i].local_tone = to_f(); return; }
    if (k == pfx + "Light") { s.pass[i].light = to_f(); return; }
    if (k == pfx + "Detail") { s.pass[i].detail = to_f(); return; }
  }
  if (k == "Intensity") s.intensity = to_f();
  else if (k == "LocalStructure") s.local_structure = to_f();
  else if (k == "SkinStructureAuto") s.skin_structure_auto = to_i() != 0;
  else if (k == "SkinStructure") s.skin_structure = to_f();
  else if (k == "SkinColours") s.skin_colours = to_f();
  else if (k == "SkinLight") s.skin_light = to_f();
  else if (k == "SkinDetail") s.skin_detail = to_f();
  else if (k == "SkinScatter") s.skin_scatter = to_f();
  else if (k == "SkinCurvedOnly") s.skin_curved_only = to_i() != 0;
  else if (k == "KeepColours") s.keep_colours = to_f();
  else if (k == "Sharpness") s.sharpness = to_f();
  else if (k == "Brightness") s.brightness = to_f();
  else if (k == "Contrast") s.contrast = to_f();
  else if (k == "Saturation") s.saturation = to_f();
  else if (k == "Warmth") s.warmth = to_f();
}

struct UserPreset {
  std::string name;
  std::vector<std::pair<std::string, std::string>> kvs;
};

std::vector<UserPreset> LoadUserPresets() {
  std::vector<UserPreset> out;
  std::ifstream in(PresetsPath());
  if (!in) return out;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == ';' || line[0] == '#') continue;
    if (line.front() == '[' && line.back() == ']') {
      out.push_back({line.substr(1, line.size() - 2), {}});
      continue;
    }
    if (out.empty()) continue;
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    out.back().kvs.emplace_back(line.substr(0, eq), line.substr(eq + 1));
  }
  return out;
}

bool WriteUserPresets(const std::vector<UserPreset>& users) {
  std::ofstream out(PresetsPath(), std::ios::trunc);
  if (!out) return false;
  for (const auto& up : users) {
    out << "[" << up.name << "]\n";
    for (const auto& [k, v] : up.kvs) out << k << "=" << v << "\n";
    out << "\n";
  }
  return static_cast<bool>(out);
}

}  // namespace

void SetAddonModule(void* hmodule) {
  std::scoped_lock lock(g_mutex);
  g_module = reinterpret_cast<HMODULE>(hmodule);
}

Settings GetSettings() {
  std::scoped_lock lock(g_mutex);
  return g_settings;
}

void SetSettings(const Settings& s) {
  std::scoped_lock lock(g_mutex);
  g_settings = s;
  ClampSettings(g_settings);
}

void ResetSettingsToDefaults() {
  std::scoped_lock lock(g_mutex);
  const bool panel = g_settings.panel_open;
  const bool auto_sv = g_settings.auto_save;
  g_settings = Settings{};
  g_settings.panel_open = panel;
  g_settings.auto_save = auto_sv;
}

void LoadSettings() {
  Settings s;
  ReadBool("Enabled", s.enabled);
  ReadBool("AutoSave", s.auto_save);
  ReadBool("AutoProtections", s.auto_protections);
  ReadBool("PanelOpen", s.panel_open);
  // Intentionally ignore stale v0.2.0 global "Style" and "Passes" keys so per-pass Model never double-stacks.
  for (int i = 0; i < 3; ++i) {
    char key[48] = {};
    if (i > 0) {
      std::snprintf(key, sizeof(key), "Pass%d.Enabled", i + 1);
      ReadBool(key, s.pass[i].enabled);
      std::snprintf(key, sizeof(key), "Pass%d.Scale", i + 1);
      ReadFloat(key, s.pass[i].scale, 0.67f, 1.00f);
    }
    std::snprintf(key, sizeof(key), "Pass%d.Network", i + 1);
    ReadInt(key, s.pass[i].network, 1, 2);
    std::snprintf(key, sizeof(key), "Pass%d.Style", i + 1);
    ReadInt(key, s.pass[i].style, 0, 3);
    std::snprintf(key, sizeof(key), "Pass%d.LocalTone", i + 1);
    ReadFloat(key, s.pass[i].local_tone, 0.0f, 2.0f);
    std::snprintf(key, sizeof(key), "Pass%d.Light", i + 1);
    ReadFloat(key, s.pass[i].light, 0.0f, 1.5f);
    std::snprintf(key, sizeof(key), "Pass%d.Detail", i + 1);
    ReadFloat(key, s.pass[i].detail, 0.0f, 1.0f);
  }
  ReadFloat("Intensity", s.intensity, 0.0f, 3.0f);
  ReadFloat("LocalStructure", s.local_structure, 0.0f, 2.0f);
  ReadBool("SkinPreview", s.skin_preview);
  ReadBool("SkinStructureAuto", s.skin_structure_auto);
  ReadFloat("SkinStructure", s.skin_structure, 0.0f, 2.5f);
  ReadFloat("SkinColours", s.skin_colours, 0.0f, 1.0f);
  ReadFloat("SkinLight", s.skin_light, 0.0f, 2.0f);
  ReadFloat("SkinDetail", s.skin_detail, 0.0f, 2.0f);
  ReadFloat("SkinScatter", s.skin_scatter, 0.0f, 1.0f);
  ReadBool("SkinCurvedOnly", s.skin_curved_only);
  ReadBool("SkinCalibrated", s.skin_calibrated);
  ReadFloat("SkinHueLo", s.skin_hue_lo, -60.0f, 80.0f);
  ReadFloat("SkinHueHi", s.skin_hue_hi, -56.0f, 100.0f);
  ReadFloat("SkinSatLo", s.skin_sat_lo, 0.0f, 0.90f);
  ReadFloat("SkinSatHi", s.skin_sat_hi, 0.05f, 1.0f);
  ReadFloat("KeepColours", s.keep_colours, 0.0f, 1.0f);
  ReadFloat("Sharpness", s.sharpness, 0.0f, 1.0f);
  ReadFloat("Brightness", s.brightness, -1.0f, 1.0f);
  ReadFloat("Contrast", s.contrast, -1.0f, 1.0f);
  ReadFloat("Saturation", s.saturation, -1.0f, 1.0f);
  ReadFloat("Warmth", s.warmth, -1.0f, 1.0f);
  ReadBool("CompareEnabled", s.compare_enabled);
  ReadFloat("CompareSplit", s.compare_split, 0.05f, 0.95f);
  ReadInt("ActivePreset", s.active_preset, -1, 64);
  SetSettings(s);
}

void SaveSettings() {
  const Settings s = GetSettings();
  WriteBool("Enabled", s.enabled);
  WriteBool("AutoSave", s.auto_save);
  WriteBool("AutoProtections", s.auto_protections);
  WriteBool("PanelOpen", s.panel_open);
  for (int i = 0; i < 3; ++i) {
    char key[48] = {};
    if (i > 0) {
      std::snprintf(key, sizeof(key), "Pass%d.Enabled", i + 1);
      WriteBool(key, s.pass[i].enabled);
      std::snprintf(key, sizeof(key), "Pass%d.Scale", i + 1);
      WriteFloat(key, s.pass[i].scale);
    }
    std::snprintf(key, sizeof(key), "Pass%d.Network", i + 1);
    WriteInt(key, s.pass[i].network);
    std::snprintf(key, sizeof(key), "Pass%d.Style", i + 1);
    WriteInt(key, s.pass[i].style);
    std::snprintf(key, sizeof(key), "Pass%d.LocalTone", i + 1);
    WriteFloat(key, s.pass[i].local_tone);
    std::snprintf(key, sizeof(key), "Pass%d.Light", i + 1);
    WriteFloat(key, s.pass[i].light);
    std::snprintf(key, sizeof(key), "Pass%d.Detail", i + 1);
    WriteFloat(key, s.pass[i].detail);
  }
  WriteFloat("Intensity", s.intensity);
  WriteFloat("LocalStructure", s.local_structure);
  WriteBool("SkinPreview", s.skin_preview);
  WriteBool("SkinStructureAuto", s.skin_structure_auto);
  WriteFloat("SkinStructure", s.skin_structure);
  WriteFloat("SkinColours", s.skin_colours);
  WriteFloat("SkinLight", s.skin_light);
  WriteFloat("SkinDetail", s.skin_detail);
  WriteFloat("SkinScatter", s.skin_scatter);
  WriteBool("SkinCurvedOnly", s.skin_curved_only);
  WriteBool("SkinCalibrated", s.skin_calibrated);
  WriteFloat("SkinHueLo", s.skin_hue_lo);
  WriteFloat("SkinHueHi", s.skin_hue_hi);
  WriteFloat("SkinSatLo", s.skin_sat_lo);
  WriteFloat("SkinSatHi", s.skin_sat_hi);
  WriteFloat("KeepColours", s.keep_colours);
  WriteFloat("Sharpness", s.sharpness);
  WriteFloat("Brightness", s.brightness);
  WriteFloat("Contrast", s.contrast);
  WriteFloat("Saturation", s.saturation);
  WriteFloat("Warmth", s.warmth);
  WriteBool("CompareEnabled", s.compare_enabled);
  WriteFloat("CompareSplit", s.compare_split);
  WriteInt("ActivePreset", s.active_preset);
}

std::vector<std::string> ListPresets() {
  std::vector<std::string> names;
  for (const auto& up : LoadUserPresets()) {
    names.push_back(up.name);
  }
  return names;
}

bool ApplyPreset(int index) {
  if (index < 0) return false;
  const auto users = LoadUserPresets();
  const size_t ui = static_cast<size_t>(index);
  if (ui >= users.size()) return false;

  Settings cur = GetSettings();
  Settings next = cur;
  for (const auto& [k, v] : users[ui].kvs) ApplyKv(next, k, v);
  next.enabled = cur.enabled;
  next.auto_save = cur.auto_save;
  next.panel_open = cur.panel_open;
  next.compare_enabled = cur.compare_enabled;
  next.compare_split = cur.compare_split;
  next.skin_calibrated = cur.skin_calibrated;
  next.skin_hue_lo = cur.skin_hue_lo;
  next.skin_hue_hi = cur.skin_hue_hi;
  next.skin_sat_lo = cur.skin_sat_lo;
  next.skin_sat_hi = cur.skin_sat_hi;
  next.active_preset = index;
  SetSettings(next);
  SaveSettings();
  return true;
}

bool SaveNamedPreset(const std::string& name) {
  const std::string clean = TrimWhitespace(name);
  if (clean.empty() || clean.find('[') != std::string::npos || clean.find(']') != std::string::npos) {
    return false;
  }
  const Settings cur = GetSettings();
  auto users = LoadUserPresets();
  std::ostringstream kv_stream;
  SerializeKv(kv_stream, cur);
  UserPreset fresh;
  fresh.name = clean;
  std::istringstream iss(kv_stream.str());
  std::string line;
  while (std::getline(iss, line)) {
    const auto eq = line.find('=');
    if (eq != std::string::npos) fresh.kvs.emplace_back(line.substr(0, eq), line.substr(eq + 1));
  }
  int saved_index = -1;
  for (size_t i = 0; i < users.size(); ++i) {
    if (users[i].name == clean) {
      users[i] = std::move(fresh);
      saved_index = static_cast<int>(i);
      break;
    }
  }
  if (saved_index < 0) {
    saved_index = static_cast<int>(users.size());
    users.push_back(std::move(fresh));
  }
  if (!WriteUserPresets(users)) return false;
  {
    std::scoped_lock lock(g_mutex);
    g_settings.active_preset = std::clamp(saved_index, -1, 64);
  }
  SaveSettings();
  return true;
}

bool DeleteNamedPreset(const std::string& name) {
  const std::string clean = TrimWhitespace(name);
  if (clean.empty()) return false;
  auto users = LoadUserPresets();
  int erased_idx = -1;
  for (size_t i = 0; i < users.size(); ++i) {
    if (users[i].name == clean) {
      erased_idx = static_cast<int>(i);
      users.erase(users.begin() + static_cast<std::ptrdiff_t>(i));
      break;
    }
  }
  if (erased_idx < 0) return false;
  if (!WriteUserPresets(users)) return false;
  bool need_save = false;
  {
    std::scoped_lock lock(g_mutex);
    if (g_settings.active_preset == erased_idx) {
      g_settings.active_preset = -1;
      need_save = true;
    } else if (g_settings.active_preset > erased_idx) {
      g_settings.active_preset -= 1;
      need_save = true;
    }
  }
  if (need_save) SaveSettings();
  return true;
}

}  // namespace qcn
