#include "ui.hpp"

#include <imgui.h>
#include <reshade.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "graph.hpp"
#include "hooks.hpp"
#include "settings.hpp"
#include "version.hpp"

namespace qcn::ui {
namespace {

// Palette — Phantom Carbon Noir lacquer + shiny metallic silver chrome (zero neon green).
constexpr ImU32 kColGlassTop     = IM_COL32(26, 28, 33, 214);
constexpr ImU32 kColGlassBot     = IM_COL32(5, 6, 8, 232);
constexpr ImU32 kColCardTop      = IM_COL32(20, 22, 27, 204);
constexpr ImU32 kColCardBot      = IM_COL32(6, 7, 10, 224);
constexpr ImU32 kColWellTop      = IM_COL32(3, 4, 6, 218);
constexpr ImU32 kColWellBot      = IM_COL32(10, 12, 16, 200);
constexpr ImU32 kColSilverHi     = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kColLabel        = IM_COL32(200, 208, 220, 255);
constexpr ImU32 kColSub          = IM_COL32(154, 164, 178, 255);
constexpr ImU32 kColDim          = IM_COL32(110, 118, 130, 255);
constexpr ImU32 kColHairlineTop  = IM_COL32(255, 255, 255, 68);
constexpr ImU32 kColHairlineSub  = IM_COL32(255, 255, 255, 24);
constexpr ImU32 kColShadowRim    = IM_COL32(0, 0, 0, 225);

bool g_guards_open = false;
double g_save_toast_until = 0.0;
bool g_show_save_popup = false;
char g_preset_name[64] = "Custom SDR";

// Sticky commit-on-release state for NGX-resize Scale sliders (prevents mid-drag feature thrash).
float g_drag_scale[3] = {1.0f, 0.90f, 0.85f};
bool g_dragging_scale[3] = {false, false, false};

void Tip(const char* text) {
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
    ImGui::SetTooltip("%s", text);
  }
}

void ApplyVerticalChrome(ImDrawList* dl, int vtx_begin, int vtx_end, float y_top, float y_bot, bool disabled) {
  const float span = std::max(y_bot - y_top, 1.0f);
  for (int i = vtx_begin; i < vtx_end; ++i) {
    ImDrawVert& v = dl->VtxBuffer[i];
    const float t = std::clamp((v.pos.y - y_top) / span, 0.0f, 1.0f);
    ImU32 col;
    if (disabled) {
      col = IM_COL32(128, 134, 144, 170);
    } else if (t < 0.45f) {
      const float k = t / 0.45f;
      const int r = static_cast<int>(255.f + (170.f - 255.f) * k);
      const int g = static_cast<int>(255.f + (178.f - 255.f) * k);
      const int b = static_cast<int>(255.f + (192.f - 255.f) * k);
      col = IM_COL32(r, g, b, 255);
    } else {
      const float k = (t - 0.45f) / 0.55f;
      const int r = static_cast<int>(170.f + (236.f - 170.f) * k);
      const int g = static_cast<int>(178.f + (242.f - 178.f) * k);
      const int b = static_cast<int>(192.f + (250.f - 192.f) * k);
      col = IM_COL32(r, g, b, 255);
    }
    v.col = col;
  }
}

void SilverTextAt(ImDrawList* dl, const ImVec2& pos, const char* text, float scale = 1.0f, bool disabled = false) {
  ImFont* font = ImGui::GetFont();
  const float fsz = ImGui::GetFontSize() * scale;
  const ImVec2 sz = font->CalcTextSizeA(fsz, FLT_MAX, 0.0f, text);
  dl->AddText(font, fsz, ImVec2(pos.x, pos.y + 1.0f), IM_COL32(0, 0, 0, 215), text);
  const int v0 = dl->VtxBuffer.Size;
  dl->AddText(font, fsz, pos, kColSilverHi, text);
  const int v1 = dl->VtxBuffer.Size;
  ApplyVerticalChrome(dl, v0, v1, pos.y, pos.y + sz.y, disabled);
}

void SilverText(const char* text, float scale = 1.0f, bool disabled = false) {
  ImFont* font = ImGui::GetFont();
  const float fsz = ImGui::GetFontSize() * scale;
  const ImVec2 sz = font->CalcTextSizeA(fsz, FLT_MAX, 0.0f, text);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  SilverTextAt(ImGui::GetWindowDrawList(), p, text, scale, disabled);
  ImGui::Dummy(sz);
}

void DrawPearlLed(ImDrawList* dl, const ImVec2& center, float radius, bool on) {
  if (on) {
    dl->AddCircleFilled(center, radius * 1.9f, IM_COL32(230, 238, 250, 42));
    dl->AddCircleFilled(center, radius, IM_COL32(204, 212, 224, 255));
    dl->AddCircleFilled(ImVec2(center.x - radius * 0.25f, center.y - radius * 0.25f),
                        radius * 0.48f, IM_COL32(255, 255, 255, 255));
  } else {
    dl->AddCircleFilled(center, radius, IM_COL32(44, 48, 56, 255));
    dl->AddCircle(center, radius, IM_COL32(0, 0, 0, 210), 12, 1.0f);
  }
}

void DrawCarbonShell(ImDrawList* dl, const ImVec2& a, const ImVec2& b, float rounding) {
  dl->AddRectFilledMultiColor(a, b, kColGlassTop, kColGlassTop, kColGlassBot, kColGlassBot);
  dl->PushClipRect(a, b, true);
  // Subtle diagonal carbon-noir twill weave lines.
  const float h = b.y - a.y;
  for (float x = a.x - h; x < b.x + h; x += 8.0f) {
    dl->AddLine(ImVec2(x, a.y), ImVec2(x + h, b.y), IM_COL32(255, 255, 255, 5), 1.0f);
  }
  for (float x = a.x; x < b.x + h; x += 8.0f) {
    dl->AddLine(ImVec2(x, a.y), ImVec2(x - h, b.y), IM_COL32(0, 0, 0, 46), 1.0f);
  }
  // Top clear-coat specular reflection sheen.
  const ImVec2 sheen_b(b.x, a.y + std::min(68.0f, h * 0.22f));
  dl->AddRectFilledMultiColor(a, sheen_b,
                              IM_COL32(255, 255, 255, 24), IM_COL32(255, 255, 255, 24),
                              IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 0));
  dl->PopClipRect();
  dl->AddRect(a, b, IM_COL32(255, 255, 255, 34), rounding, 0, 1.0f);
  dl->AddLine(ImVec2(a.x + rounding, a.y + 0.5f), ImVec2(b.x - rounding, a.y + 0.5f),
              kColHairlineTop, 1.0f);
}

void DrawLacquerCardBg(ImDrawList* dl, const ImVec2& a, const ImVec2& b, float rounding) {
  dl->AddRectFilled(ImVec2(a.x, a.y + 2.0f), ImVec2(b.x, b.y + 2.0f), IM_COL32(0, 0, 0, 110), rounding);
  dl->AddRectFilledMultiColor(a, b, kColCardTop, kColCardTop, kColCardBot, kColCardBot);
  const float mid_y = a.y + (b.y - a.y) * 0.44f;
  dl->AddRectFilledMultiColor(a, ImVec2(b.x, mid_y),
                              IM_COL32(255, 255, 255, 16), IM_COL32(255, 255, 255, 16),
                              IM_COL32(255, 255, 255, 2), IM_COL32(255, 255, 255, 2));
  dl->AddRect(a, b, IM_COL32(255, 255, 255, 22), rounding, 0, 1.0f);
  dl->AddLine(ImVec2(a.x + rounding, a.y + 0.5f), ImVec2(b.x - rounding, a.y + 0.5f),
              IM_COL32(255, 255, 255, 56), 1.0f);
  dl->AddLine(ImVec2(a.x + rounding, b.y - 0.5f), ImVec2(b.x - rounding, b.y - 0.5f),
              kColShadowRim, 1.0f);
}

void DrawWellBg(ImDrawList* dl, const ImVec2& a, const ImVec2& b, float rounding, bool active) {
  dl->AddRectFilledMultiColor(a, b, kColWellTop, kColWellTop, kColWellBot, kColWellBot);
  dl->AddRect(a, b, active ? IM_COL32(255, 255, 255, 26) : IM_COL32(255, 255, 255, 12), rounding, 0, 1.0f);
  dl->AddLine(ImVec2(a.x + rounding, a.y + 0.5f), ImVec2(b.x - rounding, a.y + 0.5f),
              active ? IM_COL32(215, 222, 234, 48) : kColShadowRim, 1.0f);
  dl->AddLine(ImVec2(a.x + rounding, b.y - 0.5f), ImVec2(b.x - rounding, b.y - 0.5f),
              IM_COL32(255, 255, 255, 22), 1.0f);
}

bool PhantomToggle(const char* id, bool* v, float scale = 1.0f) {
  const float w = 36.0f * scale;
  const float h = 19.0f * scale;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::InvisibleButton(id, ImVec2(w, h));
  const bool clicked = ImGui::IsItemClicked();
  if (clicked) *v = !*v;
  const bool hovered = ImGui::IsItemHovered();
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p2(p.x + w, p.y + h);
  const float r = h * 0.5f;
  dl->AddRectFilled(p, p2, *v ? IM_COL32(58, 63, 72, 245) : IM_COL32(10, 12, 16, 245), r);
  dl->AddRect(p, p2, hovered ? IM_COL32(255, 255, 255, 120) : (*v ? IM_COL32(255, 255, 255, 86) : IM_COL32(255, 255, 255, 34)), r, 0, 1.0f);
  const float knob_r = r - 2.5f * scale;
  const float cx = *v ? (p2.x - r) : (p.x + r);
  const float cy = p.y + r;
  dl->AddCircleFilled(ImVec2(cx, cy + 1.0f), knob_r, IM_COL32(0, 0, 0, 160));
  dl->AddCircleFilled(ImVec2(cx, cy), knob_r, *v ? IM_COL32(218, 224, 234, 255) : IM_COL32(62, 68, 78, 255));
  dl->AddCircleFilled(ImVec2(cx - knob_r * 0.28f, cy - knob_r * 0.28f), knob_r * 0.44f,
                      *v ? IM_COL32(255, 255, 255, 255) : IM_COL32(146, 154, 168, 255));
  return clicked;
}

bool PhantomButton(const char* id, const char* label, const ImVec2& size = ImVec2(0, 0), bool disabled = false) {
  const ImVec2 pad(12.0f, 5.0f);
  const ImVec2 txt_sz = ImGui::CalcTextSize(label);
  const ImVec2 sz(size.x > 0.f ? size.x : txt_sz.x + pad.x * 2.0f,
                  size.y > 0.f ? size.y : txt_sz.y + pad.y * 2.0f);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::BeginDisabled(disabled);
  ImGui::InvisibleButton(id, sz);
  const bool pressed = ImGui::IsItemClicked() && !disabled;
  const bool hovered = ImGui::IsItemHovered() && !disabled;
  const bool active = ImGui::IsItemActive() && !disabled;
  ImGui::EndDisabled();

  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p2(p.x + sz.x, p.y + sz.y);
  const float r = sz.y * 0.5f;
  dl->AddRectFilled(ImVec2(p.x, p.y + 1.5f), ImVec2(p2.x, p2.y + 1.5f), IM_COL32(0, 0, 0, 145), r);
  const ImU32 top = active ? IM_COL32(22, 24, 29, 255) : (hovered ? IM_COL32(46, 50, 58, 255) : IM_COL32(28, 31, 37, 255));
  const ImU32 bot = active ? IM_COL32(8, 9, 12, 255) : (hovered ? IM_COL32(16, 18, 22, 255) : IM_COL32(9, 10, 13, 255));
  dl->AddRectFilledMultiColor(p, p2, top, top, bot, bot);
  dl->AddRect(p, p2, hovered ? IM_COL32(255, 255, 255, 118) : IM_COL32(255, 255, 255, disabled ? 16 : 42), r, 0, 1.0f);
  dl->AddLine(ImVec2(p.x + r, p.y + 0.5f), ImVec2(p2.x - r, p.y + 0.5f),
              IM_COL32(255, 255, 255, disabled ? 18 : 74), 1.0f);
  const ImVec2 tp(p.x + (sz.x - txt_sz.x) * 0.5f, p.y + (sz.y - txt_sz.y) * 0.5f + (active ? 0.5f : 0.0f));
  SilverTextAt(dl, tp, label, 1.0f, disabled);
  return pressed;
}

bool SegmentedPills(const char* id, int* value, const char* const* labels, int count, bool disabled = false) {
  ImGui::PushID(id);
  const float avail = ImGui::GetContentRegionAvail().x;
  const float h = ImGui::GetTextLineHeight() + 8.0f;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const ImVec2 p2(p.x + avail, p.y + h);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const float r = h * 0.5f;
  dl->AddRectFilled(p, p2, IM_COL32(2, 3, 5, 228), r);
  dl->AddRect(p, p2, IM_COL32(255, 255, 255, 22), r, 0, 1.0f);

  const float inner_pad = 2.0f;
  const float cell_w = (avail - inner_pad * 2.0f) / static_cast<float>(count);
  bool changed = false;

  ImGui::BeginDisabled(disabled);
  for (int i = 0; i < count; ++i) {
    ImGui::PushID(i);
    const ImVec2 ca(p.x + inner_pad + cell_w * static_cast<float>(i), p.y + inner_pad);
    const ImVec2 cb(ca.x + cell_w, p2.y - inner_pad);
    ImGui::SetCursorScreenPos(ca);
    ImGui::InvisibleButton("seg", ImVec2(cell_w, cb.y - ca.y));
    const bool hovered = ImGui::IsItemHovered() && !disabled;
    if (ImGui::IsItemClicked() && !disabled && *value != i) {
      *value = i;
      changed = true;
    }
    const bool active = (*value == i);
    const float cr = (cb.y - ca.y) * 0.5f;
    if (active) {
      dl->AddRectFilledMultiColor(ca, cb,
                                  IM_COL32(72, 78, 88, 255), IM_COL32(72, 78, 88, 255),
                                  IM_COL32(24, 27, 33, 255), IM_COL32(24, 27, 33, 255));
      dl->AddRect(ca, cb, IM_COL32(255, 255, 255, disabled ? 34 : 96), cr, 0, 1.0f);
    } else if (hovered) {
      dl->AddRectFilled(ca, cb, IM_COL32(255, 255, 255, 16), cr);
    }
    const ImVec2 tsz = ImGui::CalcTextSize(labels[i]);
    const ImVec2 tp(ca.x + (cell_w - tsz.x) * 0.5f, ca.y + (cb.y - ca.y - tsz.y) * 0.5f);
    if (active) {
      SilverTextAt(dl, tp, labels[i], 1.0f, disabled);
    } else {
      dl->AddText(tp, disabled ? kColDim : (hovered ? IM_COL32(236, 240, 246, 255) : kColSub), labels[i]);
    }
    ImGui::PopID();
  }
  ImGui::EndDisabled();
  ImGui::SetCursorScreenPos(ImVec2(p.x, p2.y + 4.0f));
  ImGui::Dummy(ImVec2(0, 0));
  ImGui::PopID();
  return changed;
}

bool NoirSlider(const char* id, const char* label, float* value, float lo, float hi,
                const char* fmt, bool bipolar = false, bool disabled = false, bool commit_on_release = false,
                float* commit_out = nullptr, bool* active_out = nullptr) {
  ImGui::PushID(id);
  const float avail = std::max(ImGui::GetContentRegionAvail().x, 60.0f);
  const ImVec2 top = ImGui::GetCursorScreenPos();
  ImDrawList* dl = ImGui::GetWindowDrawList();

  char vbuf[48] = {};
  std::snprintf(vbuf, sizeof(vbuf), fmt, *value);
  const ImVec2 vsz = ImGui::CalcTextSize(vbuf);
  const float lh = ImGui::GetTextLineHeight();

  if (label && label[0] != '\0') {
    dl->AddText(ImVec2(top.x, top.y), disabled ? kColDim : kColLabel, label);
    SilverTextAt(dl, ImVec2(top.x + avail - vsz.x, top.y), vbuf, 1.0f, disabled);
  }
  const float track_y = top.y + (label && label[0] != '\0' ? lh + 5.0f : 6.0f);
  const float hit_h = 16.0f;
  const float track_h = 6.0f;
  const ImVec2 hit_p(top.x, track_y - 5.0f);
  ImGui::SetCursorScreenPos(hit_p);
  ImGui::BeginDisabled(disabled);
  ImGui::InvisibleButton("sl", ImVec2(avail, hit_h));
  const bool hovered = ImGui::IsItemHovered() && !disabled;
  const bool active = ImGui::IsItemActive() && !disabled;
  if (active_out) *active_out = active;
  bool changed = false;
  if (active) {
    const float mx = ImGui::GetIO().MousePos.x;
    const float t = std::clamp((mx - top.x) / avail, 0.0f, 1.0f);
    const float nv = lo + t * (hi - lo);
    if (std::fabs(nv - *value) > 1e-5f) {
      *value = nv;
      changed = !commit_on_release;
    }
  }
  bool released = false;
  if (commit_on_release && ImGui::IsItemDeactivatedAfterEdit()) {
    if (commit_out) *commit_out = *value;
    released = true;
    changed = true;
  }
  ImGui::EndDisabled();

  const float t = std::clamp((*value - lo) / std::max(hi - lo, 1e-5f), 0.0f, 1.0f);
  const float tr = track_h * 0.5f;
  const ImVec2 ta(top.x, track_y);
  const ImVec2 tb(top.x + avail, track_y + track_h);
  dl->AddRectFilled(ta, tb, IM_COL32(2, 3, 5, 236), tr);
  dl->AddRect(ta, tb, IM_COL32(255, 255, 255, 22), tr, 0, 1.0f);

  const float fill_a = bipolar ? std::min(0.5f, t) : 0.0f;
  const float fill_b = bipolar ? std::max(0.5f, t) : t;
  if (fill_b - fill_a > 0.002f) {
    const ImVec2 fa(top.x + fill_a * avail, track_y);
    const ImVec2 fb(top.x + fill_b * avail, track_y + track_h);
    const ImU32 c0 = disabled ? IM_COL32(120, 128, 140, 80) : IM_COL32(72, 80, 92, 255);
    const ImU32 c1 = disabled ? IM_COL32(150, 158, 170, 96) : IM_COL32(220, 228, 238, 255);
    dl->AddRectFilledMultiColor(fa, fb, c0, c1, c1, c0);
  }

  const float kx = top.x + t * avail;
  const float ky = track_y + tr;
  const float kr = (hovered || active) ? 7.5f : 6.5f;
  dl->AddCircleFilled(ImVec2(kx, ky + 1.5f), kr, IM_COL32(0, 0, 0, 190));
  dl->AddCircleFilled(ImVec2(kx, ky), kr, disabled ? IM_COL32(42, 46, 52, 255) : IM_COL32(28, 32, 38, 255));
  dl->AddCircle(ImVec2(kx, ky), kr,
                hovered || active ? IM_COL32(255, 255, 255, 200) : IM_COL32(255, 255, 255, disabled ? 40 : 112),
                16, 1.0f);
  dl->AddCircleFilled(ImVec2(kx - kr * 0.28f, ky - kr * 0.28f), kr * 0.42f,
                      disabled ? IM_COL32(130, 136, 146, 120) : IM_COL32(246, 250, 255, 235));

  ImGui::SetCursorScreenPos(ImVec2(top.x, hit_p.y + hit_h + 3.0f));
  ImGui::Dummy(ImVec2(0, 0));
  ImGui::PopID();
  return changed || released;
}

bool BeginWell(const char* id, float height, bool active, float pad = 10.0f) {
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
  ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
  const bool vis = ImGui::BeginChild(id, ImVec2(0, height), false,
                                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
  const ImVec2 a = ImGui::GetWindowPos();
  const ImVec2 sz = ImGui::GetWindowSize();
  DrawWellBg(ImGui::GetWindowDrawList(), a, ImVec2(a.x + sz.x, a.y + sz.y), 10.0f, active);
  return vis;
}

void EndWell() {
  ImGui::EndChild();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar();
}

bool BeginCard(const char* id, float height, float pad = 12.0f) {
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
  ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
  const bool vis = ImGui::BeginChild(id, ImVec2(0, height), false,
                                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
  const ImVec2 a = ImGui::GetWindowPos();
  const ImVec2 sz = ImGui::GetWindowSize();
  DrawLacquerCardBg(ImGui::GetWindowDrawList(), a, ImVec2(a.x + sz.x, a.y + sz.y), 14.0f);
  return vis;
}

void EndCard() {
  ImGui::EndChild();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar();
}

}  // namespace

void DrawSettingsTab(reshade::api::effect_runtime*) {
  Settings s = GetSettings();
  const auto st = graph::GetStatus();
  const std::string route = hooks::ActiveRoute();
  ImGui::Text("QuantumCore-Next %s", QCN_VERSION_LABEL);
  ImGui::TextDisabled("%s | %ux%u | %s", route.c_str(), st.width, st.height,
                      s.enabled ? "Active" : "Bypassed");
  if (ImGui::Button(s.panel_open ? "Hide QuantumCore-Next Panel" : "Show QuantumCore-Next Panel")) {
    s.panel_open = !s.panel_open;
    SetSettings(s);
    if (s.auto_save) SaveSettings();
  }
}

void DrawFloatingPanel(reshade::api::effect_runtime*) {
  Settings s = GetSettings();
  if (!s.panel_open) return;

  const auto st = graph::GetStatus();
  const std::string route = hooks::ActiveRoute();
  bool cal_active = false;
  float cal_progress = 0.0f;
  graph::GetCalibrationState(cal_active, cal_progress);

  bool changed = false;

  const float lh = ImGui::GetTextLineHeight();
  const float ui_s = std::clamp(lh / 14.0f, 0.95f, 2.4f);

  // Enforce locked wide asymmetric layout across all resizes & DPI/FontScale (min 680*s so side-by-side never collapses).
  const float pass1_h = lh * 8.2f + 56.0f * ui_s;
  const float shared_h = lh * 5.2f + 44.0f * ui_s;
  const float passes_well_h = std::max(pass1_h + shared_h + 6.0f, lh * 13.6f + 104.0f * ui_s);
  const float mid_card_h = lh * 14.5f + 112.0f * ui_s;
  const float top_card_h = lh * 2.2f + 34.0f * ui_s;
  const float drawer_h = g_guards_open ? (lh * 2.6f + 42.0f * ui_s) : 0.0f;
  const float bot_card_h = lh * 1.3f + 26.0f * ui_s + drawer_h;
  const float total_h = top_card_h + (passes_well_h + lh + 32.0f * ui_s) + mid_card_h + bot_card_h + 56.0f * ui_s;

  ImGui::SetNextWindowSize(ImVec2(900.0f * std::min(ui_s, 1.45f), total_h), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSizeConstraints(ImVec2(680.0f * std::min(ui_s, 1.35f), total_h), ImVec2(2400.0f, 1800.0f));

  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 18.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 14.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 7.0f));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 0));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(18, 20, 25, 240));
  ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(34, 38, 46, 250));
  ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(46, 52, 62, 255));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(10, 12, 16, 248));
  ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(48, 54, 64, 230));
  ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(66, 74, 88, 240));
  ImGui::PushStyleColor(ImGuiCol_CheckMark, IM_COL32(238, 244, 252, 255));
  ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(255, 255, 255, 36));
  ImGui::PushStyleColor(ImGuiCol_Text, kColLabel);

  bool open = s.panel_open;
  constexpr ImGuiWindowFlags kWinFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

  if (ImGui::Begin("##QcnPhantomPanel", &open, kWinFlags)) {
    const ImVec2 win_pos = ImGui::GetWindowPos();
    const ImVec2 win_sz = ImGui::GetWindowSize();
    DrawCarbonShell(ImGui::GetWindowDrawList(), win_pos, ImVec2(win_pos.x + win_sz.x, win_pos.y + win_sz.y), 18.0f);

    // ---- TOP BAR ----
    if (BeginCard("QcnTopBar", top_card_h, 10.0f)) {
      changed |= PhantomToggle("##power", &s.enabled, 1.0f);
      ImGui::SameLine(0.0f, 8.0f);
      {
        const ImVec2 lp = ImGui::GetCursorScreenPos();
        DrawPearlLed(ImGui::GetWindowDrawList(), ImVec2(lp.x + 5.0f, lp.y + lh * 0.5f + 1.0f), 4.0f, s.enabled && st.active);
        ImGui::Dummy(ImVec2(14.0f, lh));
      }
      ImGui::SameLine(0.0f, 6.0f);
      SilverText("QUANTUM CORE NEXT", 1.06f, !s.enabled);
      ImGui::SameLine(0.0f, 8.0f);
      ImGui::TextDisabled("%s", s.enabled ? "ON" : "OFF");

      // Right-aligned Preset combo + Save + Auto checkbox + close button.
      const auto presets = ListPresets();
      s.active_preset = std::clamp(s.active_preset, 0, static_cast<int>(presets.size()) - 1);
      const float right_group_w = 340.0f;
      const float cur_x = ImGui::GetCursorPosX();
      const float target_x = std::max(cur_x + 12.0f, ImGui::GetWindowWidth() - right_group_w - 10.0f);
      ImGui::SameLine();
      ImGui::SetCursorPosX(target_x);
      ImGui::SetNextItemWidth(160.0f);
      if (ImGui::BeginCombo("##presets", presets[static_cast<size_t>(s.active_preset)].c_str())) {
        for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
          const bool sel = (s.active_preset == i);
          if (ImGui::Selectable(presets[static_cast<size_t>(i)].c_str(), sel)) {
            ApplyPreset(i);
            s = GetSettings();
          }
          if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
      }
      ImGui::SameLine(0.0f, 6.0f);
      if (PhantomButton("##savebtn", "Save", ImVec2(56.0f, lh + 8.0f))) {
        SaveSettings();
        g_show_save_popup = true;
        g_save_toast_until = ImGui::GetTime() + 1.5;
      }
      Tip("Saves current settings (right-click or use Save As popup to store a named preset).");
      ImGui::SameLine(0.0f, 8.0f);
      changed |= ImGui::Checkbox("Auto", &s.auto_save);
      ImGui::SameLine(0.0f, 6.0f);
      if (PhantomButton("##close", "X", ImVec2(26.0f, lh + 8.0f))) {
        open = false;
      }

      // Telemetry strip.
      ImGui::GetWindowDrawList()->AddLine(
          ImVec2(ImGui::GetWindowPos().x + 10.0f, ImGui::GetCursorScreenPos().y + 1.0f),
          ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - 10.0f, ImGui::GetCursorScreenPos().y + 1.0f),
          kColHairlineSub, 1.0f);
      ImGui::Dummy(ImVec2(0.0f, 4.0f));
      const char* guides_lbl = st.has_guides ? (st.has_depth ? "MV+DEPTH" : "MV") : "NONE";
      const char* hud_lbl = st.hud_preserved ? (st.hud_smooth ? "SMOOTH" : "CRISP") : "N/A";
      ImGui::TextColored(ImColor(kColSub), "ROUTE %s   |   RES %ux%u   |   GUIDES %s   |   HUD %s",
                         route.c_str(), st.width, st.height, guides_lbl, hud_lbl);
      if (ImGui::GetTime() < g_save_toast_until) {
        ImGui::SameLine(ImGui::GetWindowWidth() - 72.0f);
        SilverText("SAVED");
      }
    }
    EndCard();

    if (g_show_save_popup) {
      ImGui::OpenPopup("Save Named Preset");
      g_show_save_popup = false;
    }
    if (ImGui::BeginPopupModal("Save Named Preset", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
      ImGui::InputText("Name", g_preset_name, sizeof(g_preset_name));
      if (ImGui::Button("Save Preset", ImVec2(110, 0))) {
        SaveNamedPreset(g_preset_name);
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
      if (ImGui::Button("Close", ImVec2(80, 0))) ImGui::CloseCurrentPopup();
      ImGui::EndPopup();
    }

    // ---- PASSES CARD (Asymmetric 0.90 | 1.05 | 1.05 locked side-by-side) ----
    static const char* kNets[] = {"A", "B"};
    static const char* kModels[] = {"Def", "Nat", "Cin", "Prs"};
    if (BeginCard("QcnPassesCard", passes_well_h + lh + 32.0f * ui_s, 12.0f)) {
      SilverText("PASSES", 0.95f);
      int n_on = 1 + (s.pass[1].enabled ? 1 : 0) + (s.pass[2].enabled ? 1 : 0);
      char sum[96] = {};
      if (s.pass[1].enabled && s.pass[2].enabled) {
        std::snprintf(sum, sizeof(sum), "%dx  ·  1.00x / %.2fx / %.2fx", n_on, s.pass[1].scale, s.pass[2].scale);
      } else if (s.pass[1].enabled) {
        std::snprintf(sum, sizeof(sum), "%dx  ·  1.00x / %.2fx", n_on, s.pass[1].scale);
      } else if (s.pass[2].enabled) {
        std::snprintf(sum, sizeof(sum), "%dx  ·  1.00x / %.2fx", n_on, s.pass[2].scale);
      } else {
        std::snprintf(sum, sizeof(sum), "1x  ·  1.00x");
      }
      const ImVec2 ssz = ImGui::CalcTextSize(sum);
      ImGui::SameLine(ImGui::GetWindowWidth() - ssz.x - 14.0f);
      SilverText(sum, 0.92f);
      ImGui::Dummy(ImVec2(0.0f, 2.0f));

      if (ImGui::BeginTable("QcnPassesTbl", 3, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Col1", ImGuiTableColumnFlags_WidthStretch, 0.90f);
        ImGui::TableSetupColumn("Col2", ImGuiTableColumnFlags_WidthStretch, 1.05f);
        ImGui::TableSetupColumn("Col3", ImGuiTableColumnFlags_WidthStretch, 1.05f);
        ImGui::TableNextRow();

        // Column 1: stacked PASS 1 (top) + SHARED (bottom), zero dead space, NO Scale/Base res!
        ImGui::TableSetColumnIndex(0);
        if (BeginWell("QcnPass1Well", pass1_h, true, 9.0f)) {
          const ImVec2 lp = ImGui::GetCursorScreenPos();
          DrawPearlLed(ImGui::GetWindowDrawList(), ImVec2(lp.x + 4.5f, lp.y + lh * 0.5f), 3.6f, true);
          ImGui::Dummy(ImVec2(12.0f, lh));
          ImGui::SameLine(0.0f, 5.0f);
          SilverText("PASS 1", 0.92f);
          ImGui::Dummy(ImVec2(0.0f, 2.0f));
          int net0 = s.pass[0].network - 1;
          ImGui::TextColored(ImColor(kColLabel), "Network");
          if (SegmentedPills("p1net", &net0, kNets, 2)) { s.pass[0].network = net0 + 1; changed = true; }
          ImGui::TextColored(ImColor(kColLabel), "Model");
          changed |= SegmentedPills("p1mod", &s.pass[0].style, kModels, 4);
          Tip("Def = Default, Nat = Natural, Cin = Cinematic, Prs = Prism (applied once in linear light).");
          changed |= NoirSlider("p1tone", "Local Tone", &s.pass[0].local_tone, 0.0f, 2.0f, "%.2f");
        }
        EndWell();
        ImGui::Dummy(ImVec2(0.0f, 4.0f));
        if (BeginWell("QcnSharedWell", passes_well_h - pass1_h - 6.0f, true, 9.0f)) {
          SilverText("SHARED", 0.92f);
          ImGui::SameLine(ImGui::GetWindowWidth() - 28.0f);
          ImGui::TextColored(ImColor(kColSub), "All");
          ImGui::Dummy(ImVec2(0.0f, 2.0f));
          changed |= NoirSlider("sh_int", "Intensity", &s.intensity, 0.0f, 3.0f, "%.2f");
          Tip("0..1 native DLSS NR intensity; above 1.0 amplifies NR delta in ComposeFinish.");
          changed |= NoirSlider("sh_str", "Local Structure", &s.local_structure, 0.0f, 2.0f, "%.2f");
        }
        EndWell();

        // Columns 2 & 3: PASS 2 & PASS 3 (toggleable)
        for (int p = 1; p < 3; ++p) {
          ImGui::TableSetColumnIndex(p);
          ImGui::PushID(p);
          const bool en = s.pass[p].enabled;
          char wid[24] = {};
          std::snprintf(wid, sizeof(wid), "QcnPass%dWell", p + 1);
          if (BeginWell(wid, passes_well_h, en, 9.0f)) {
            const ImVec2 lp = ImGui::GetCursorScreenPos();
            DrawPearlLed(ImGui::GetWindowDrawList(), ImVec2(lp.x + 4.5f, lp.y + lh * 0.5f), 3.6f, en);
            ImGui::Dummy(ImVec2(12.0f, lh));
            ImGui::SameLine(0.0f, 5.0f);
            char title[16] = {};
            std::snprintf(title, sizeof(title), "PASS %d", p + 1);
            SilverText(title, 0.92f, !en);
            ImGui::SameLine(ImGui::GetWindowWidth() - 40.0f);
            changed |= PhantomToggle("##ptog", &s.pass[p].enabled, 0.84f);
            ImGui::Dummy(ImVec2(0.0f, 2.0f));

            if (!g_dragging_scale[p]) g_drag_scale[p] = s.pass[p].scale;
            const bool sc_chg = NoirSlider("psc", "Scale", &g_drag_scale[p], 0.67f, 1.00f, "%.2fx",
                                           false, !en, true, &s.pass[p].scale, &g_dragging_scale[p]);
            if (sc_chg) changed = true;
            Tip("Commits on release so NGX features do not churn while dragging.");

            int net = s.pass[p].network - 1;
            ImGui::TextColored(ImColor(en ? kColLabel : kColDim), "Network");
            if (SegmentedPills("pnet", &net, kNets, 2, !en)) { s.pass[p].network = net + 1; changed = true; }
            ImGui::TextColored(ImColor(en ? kColLabel : kColDim), "Model");
            changed |= SegmentedPills("pmod", &s.pass[p].style, kModels, 4, !en);

            changed |= NoirSlider("ptone", "Local Tone", &s.pass[p].local_tone, 0.0f, 2.0f, "%.2f", false, !en);
            changed |= NoirSlider("plgt", "Lighting", &s.pass[p].light, 0.0f, 1.5f, "%.2f", false, !en);
            changed |= NoirSlider("pdet", "Detail", &s.pass[p].detail, 0.0f, 1.0f, "%.2f", false, !en);
          }
          EndWell();
          ImGui::PopID();
        }
        ImGui::EndTable();
      }
    }
    EndCard();

    // ---- MIDDLE ROW (Asymmetric 1.08 | 0.92 locked side-by-side: SKIN | COLOURS) ----
    if (ImGui::BeginTable("QcnMidTbl", 2, ImGuiTableFlags_SizingStretchProp)) {
      ImGui::TableSetupColumn("SkinCol", ImGuiTableColumnFlags_WidthStretch, 1.08f);
      ImGui::TableSetupColumn("ColCol", ImGuiTableColumnFlags_WidthStretch, 0.92f);
      ImGui::TableNextRow();

      // LEFT: SKIN
      ImGui::TableSetColumnIndex(0);
      if (BeginCard("QcnSkinCard", mid_card_h, 12.0f)) {
        SilverText("SKIN", 0.95f);
        ImGui::SameLine(ImGui::GetWindowWidth() - 122.0f);
        changed |= ImGui::Checkbox("Preview Mask", &s.skin_preview);
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        if (BeginWell("QcnSkinWell", mid_card_h - lh - 34.0f, true, 10.0f)) {
          changed |= ImGui::Checkbox("Skin Structure Auto", &s.skin_structure_auto);
          if (s.skin_structure_auto) {
            float auto_val = s.local_structure;
            NoirSlider("sk_st_a", "Skin Structure", &auto_val, 0.0f, 2.5f, "Auto (%.2f)", false, true);
          } else {
            changed |= NoirSlider("sk_st", "Skin Structure", &s.skin_structure, 0.0f, 2.5f, "%.2f");
          }
          float sc_pct = s.skin_colours * 100.0f;
          if (NoirSlider("sk_col", "Skin Colours", &sc_pct, 0.0f, 100.0f, "%.0f%%")) {
            s.skin_colours = sc_pct * 0.01f;
            changed = true;
          }
          if (ImGui::BeginTable("SkinLD", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            changed |= NoirSlider("sk_lgt", "Skin Light", &s.skin_light, 0.0f, 2.0f, "%.2f");
            ImGui::TableSetColumnIndex(1);
            changed |= NoirSlider("sk_det", "Skin Detail", &s.skin_detail, 0.0f, 2.0f, "%.2f");
            ImGui::EndTable();
          }
          float scat_pct = s.skin_scatter * 100.0f;
          if (NoirSlider("sk_sct", "Skin Scatter", &scat_pct, 0.0f, 100.0f, scat_pct < 0.5f ? "Off" : "%.0f%%")) {
            s.skin_scatter = scat_pct * 0.01f;
            changed = true;
          }
          Tip("OptiScaler-inspired 8-tap golden-angle subsurface scatter (wider Red than Blue, pores kept).");
          ImGui::Dummy(ImVec2(0.0f, 2.0f));
          if (cal_active) {
            char cbuf[48] = {};
            std::snprintf(cbuf, sizeof(cbuf), "Calibrating %.0f%%", cal_progress * 100.0f);
            ImGui::ProgressBar(cal_progress, ImVec2(-1.0f, 22.0f), cbuf);
          } else if (s.skin_calibrated) {
            const float half = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
            if (PhantomButton("##recal", "Recalibrate", ImVec2(half, lh + 8.0f))) graph::StartSkinCalibration();
            ImGui::SameLine(0.0f, 8.0f);
            if (PhantomButton("##rstcal", "Reset Cal", ImVec2(half, lh + 8.0f))) {
              graph::ResetSkinCalibration();
              s = GetSettings();
            }
          } else {
            if (PhantomButton("##cal", "Calibrate Skin", ImVec2(ImGui::GetContentRegionAvail().x, lh + 8.0f))) {
              graph::StartSkinCalibration();
            }
          }
          changed |= ImGui::Checkbox("Curved surfaces only", &s.skin_curved_only);
          Tip("Uses game depth curvature to reject flat walls/floors from the skin mask.");
        }
        EndWell();
      }
      EndCard();

      // RIGHT: COLOURS
      ImGui::TableSetColumnIndex(1);
      if (BeginCard("QcnColCard", mid_card_h, 12.0f)) {
        SilverText("COLOURS", 0.95f);
        ImGui::SameLine(ImGui::GetWindowWidth() - 78.0f);
        ImGui::TextColored(ImColor(kColSub), "Live Flow");
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        if (BeginWell("QcnColWell", mid_card_h - lh - 34.0f, true, 10.0f)) {
          float kc_pct = s.keep_colours * 100.0f;
          if (NoirSlider("co_kc", "Keep Colours", &kc_pct, 0.0f, 100.0f, "%.0f%%")) {
            s.keep_colours = kc_pct * 0.01f;
            changed = true;
          }
          changed |= NoirSlider("co_sh", "Sharpness", &s.sharpness, 0.0f, 1.0f, "%.2f");
          ImGui::Dummy(ImVec2(0.0f, 4.0f));
          ImGui::GetWindowDrawList()->AddLine(
              ImVec2(ImGui::GetCursorScreenPos().x, ImGui::GetCursorScreenPos().y),
              ImVec2(ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x, ImGui::GetCursorScreenPos().y),
              kColHairlineSub, 1.0f);
          ImGui::Dummy(ImVec2(0.0f, 6.0f));
          changed |= NoirSlider("co_br", "Brightness", &s.brightness, -1.0f, 1.0f, "%+.2f", true);
          changed |= NoirSlider("co_ct", "Contrast", &s.contrast, -1.0f, 1.0f, "%+.2f", true);
          changed |= NoirSlider("co_sa", "Saturation", &s.saturation, -1.0f, 1.0f, "%+.2f", true);
          changed |= NoirSlider("co_wm", "Warmth", &s.warmth, -1.0f, 1.0f, "%+.2f", true);
        }
        EndWell();
      }
      EndCard();
      ImGui::EndTable();
    }

    // ---- BOTTOM STRIP ----
    if (BeginCard("QcnBottomCard", bot_card_h, 10.0f)) {
      changed |= ImGui::Checkbox("Compare", &s.compare_enabled);
      ImGui::SameLine(0.0f, 8.0f);
      ImGui::BeginChild("QcnCmpSlot", ImVec2(170.0f, lh + 10.0f), false,
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
      float cmp_pct = s.compare_split * 100.0f;
      if (NoirSlider("cmp", "", &cmp_pct, 5.0f, 95.0f, "%.0f%%", false, !s.compare_enabled)) {
        s.compare_split = cmp_pct * 0.01f;
        changed = true;
      }
      ImGui::EndChild();
      ImGui::SameLine(0.0f, 6.0f);
      char cmp_lbl[16] = {};
      if (s.compare_enabled) std::snprintf(cmp_lbl, sizeof(cmp_lbl), "%.0f%%", s.compare_split * 100.0f);
      else std::snprintf(cmp_lbl, sizeof(cmp_lbl), "Off");
      SilverText(cmp_lbl, 0.92f, !s.compare_enabled);

      const float right_w = 212.0f;
      ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 12.0f, ImGui::GetWindowWidth() - right_w - 10.0f));
      if (PhantomButton("##guards", g_guards_open ? "Auto Guards (8) ^" : "Auto Guards (8) v", ImVec2(138.0f, lh + 8.0f))) {
        g_guards_open = !g_guards_open;
      }
      ImGui::SameLine(0.0f, 8.0f);
      if (PhantomButton("##reset", "Reset", ImVec2(64.0f, lh + 8.0f))) {
        ResetSettingsToDefaults();
        graph::ResetSkinCalibration();
        s = GetSettings();
        changed = true;
      }

      if (g_guards_open) {
        ImGui::Dummy(ImVec2(0.0f, 4.0f));
        if (ImGui::BeginTable("QcnGuardsTbl", 4, ImGuiTableFlags_SizingStretchSame)) {
          static const char* kTitles[8] = {
              "Direct SDR", "Raw Guides", "Edge Lock", "Rim Guard",
              "Low-Light", "Near-Black", "Highlights", "Smooth HUD"};
          static const char* kDescs[8] = {
              "No SDR COMPRESS", "MV + Depth + Jitter", "Live Flow luma gate", "4px/10px moving edge",
              "Shadow-only denoise", "Auto crush guard", "Auto emitter guard", "Proportional lerp"};
          for (int i = 0; i < 8; ++i) {
            if (i % 4 == 0) ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(i % 4);
            char gid[16] = {};
            std::snprintf(gid, sizeof(gid), "g%d", i);
            if (BeginWell(gid, lh * 2.2f + 12.0f * ui_s, true, 6.0f)) {
              SilverText(kTitles[i], 0.85f);
              ImGui::TextColored(ImColor(kColSub), "%s", kDescs[i]);
            }
            EndWell();
          }
          ImGui::EndTable();
        }
      }
    }
    EndCard();
  }
  ImGui::End();

  ImGui::PopStyleColor(10);
  ImGui::PopStyleVar(6);

  if (open != s.panel_open) {
    s.panel_open = open;
    changed = true;
  }
  if (changed) {
    SetSettings(s);
    if (s.auto_save) SaveSettings();
  }
}

}  // namespace qcn::ui
