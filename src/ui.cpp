#include "ui.hpp"

#include <imgui.h>
#include <reshade.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

#include "graph.hpp"
#include "hooks.hpp"
#include "settings.hpp"
#include "version.hpp"

namespace qcn::ui {
namespace {

// Palette — Phantom Carbon Noir obsidian lacquer + brushed metallic silver chrome (zero neon green).
constexpr ImU32 kColShade       = IM_COL32(0, 0, 0, 255);
constexpr ImU32 kColGloss       = IM_COL32(238, 244, 255, 255);
constexpr ImU32 kColShellTop    = IM_COL32(24, 26, 32, 232);
constexpr ImU32 kColShellBot    = IM_COL32(6, 7, 10, 242);
constexpr ImU32 kColCardTop     = IM_COL32(26, 29, 36, 224);
constexpr ImU32 kColCardBot     = IM_COL32(10, 11, 15, 238);
constexpr ImU32 kColWellTop     = IM_COL32(4, 5, 8, 228);
constexpr ImU32 kColWellBot     = IM_COL32(11, 13, 18, 214);
constexpr ImU32 kColSilverHi    = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kColLabel       = IM_COL32(206, 214, 226, 255);
constexpr ImU32 kColSub         = IM_COL32(150, 160, 176, 255);
constexpr ImU32 kColDim         = IM_COL32(106, 114, 128, 255);
constexpr ImU32 kColHairlineSub = IM_COL32(255, 255, 255, 22);

// Neutral right-click reset constants matching Settings{} defaults.
constexpr float kResetZero = 0.00f;
constexpr float kResetOne  = 1.00f;
constexpr float kResetCmp  = 50.0f;

// UI session state.
bool g_guards_open = false;
double g_save_toast_until = 0.0;
bool g_show_save_popup = false;
char g_preset_name[64] = "";

// Sticky commit-on-release state for NGX-resize Scale sliders (prevents mid-drag feature thrash).
float g_drag_scale[3] = {1.00f, 1.00f, 1.00f};
bool g_dragging_scale[3] = {false, false, false};

// Measured previous-frame natural content heights so side-by-side cards align flush with zero dead void.
float g_pass1_h = 0.0f;
float g_passes_row_h = 0.0f;
float g_mid_row_h = 0.0f;

// Active surface stack for rounded card/well drawing behind auto-sized child windows.
struct SurfaceFrame {
  ImDrawList* parent_dl = nullptr;
  float pad = 0.0f;
  float min_h = 0.0f;
  float rounding = 10.0f;
  float ui_s = 1.0f;
  bool is_well = false;
  bool active = true;
};
std::vector<SurfaceFrame> g_surfaces;

constexpr ImGuiWindowFlags kChildWinFlags =
    ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground;

ImU32 Alpha(ImU32 c, float a) {
  const float base_a = static_cast<float>((c >> IM_COL32_A_SHIFT) & 0xFFu);
  const ImU32 out_a = static_cast<ImU32>(std::clamp(a, 0.0f, 1.0f) * base_a + 0.5f);
  return (c & ~IM_COL32_A_MASK) | (out_a << IM_COL32_A_SHIFT);
}

ImU32 LerpColor(ImU32 c0, ImU32 c1, float t) {
  const float k = std::clamp(t, 0.0f, 1.0f);
  const auto lerp_ch = [&](int shift) -> ImU32 {
    const float v0 = static_cast<float>((c0 >> shift) & 0xFFu);
    const float v1 = static_cast<float>((c1 >> shift) & 0xFFu);
    return static_cast<ImU32>(v0 + (v1 - v0) * k + 0.5f) << shift;
  };
  return lerp_ch(IM_COL32_R_SHIFT) | lerp_ch(IM_COL32_G_SHIFT) |
         lerp_ch(IM_COL32_B_SHIFT) | lerp_ch(IM_COL32_A_SHIFT);
}

// Lip-gloss sheen strength from top (0) to bottom (1), with crisp mid-band reflection split.
float LipGloss(float t) {
  if (t < 0.48f) return 0.30f + (0.10f - 0.30f) * (t / 0.48f);
  if (t < 0.52f) return 0.10f + (0.03f - 0.10f) * ((t - 0.48f) / 0.04f);
  return 0.03f + (0.13f - 0.03f) * ((t - 0.52f) / 0.48f);
}

// Vertical alpha gradient inside a rounded rectangle (or circle: r = half size) drawn as horizontal vertex strips
// that strictly follow the rounded outline — one draw call, zero clip rectangles, zero protruding corners.
template <class F>
void StripFill(ImDrawList* dl, ImVec2 a, ImVec2 b, float r, float y0, float y1, int strips,
               ImU32 colour, F&& alpha, std::initializer_list<float> breaks = {}) {
  y0 = std::max(y0, a.y);
  y1 = std::min(y1, b.y);
  if (y1 <= y0 || strips < 1 || b.x <= a.x) return;
  r = std::min(r, std::min(b.x - a.x, b.y - a.y) * 0.5f);

  float ys[48] = {};
  int n = 0;
  for (int i = 0; i <= strips && n < 40; ++i) {
    ys[n++] = y0 + (y1 - y0) * static_cast<float>(i) / static_cast<float>(strips);
  }
  const float corners[4] = {a.y + r * 0.3f, a.y + r * 0.7f, b.y - r * 0.7f, b.y - r * 0.3f};
  for (float c : corners) {
    if (c > y0 && c < y1 && n < 46) ys[n++] = c;
  }
  for (float c : breaks) {
    if (c > y0 && c < y1 && n < 48) ys[n++] = c;
  }
  std::sort(ys, ys + n);

  const auto inset = [&](float y) -> float {
    const float dy = (y < a.y + r) ? (a.y + r - y) : ((y > b.y - r) ? (y - (b.y - r)) : 0.0f);
    return (dy > 0.0f) ? (r - std::sqrt(std::max(r * r - dy * dy, 0.0f))) : 0.0f;
  };

  const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
  const ImU32 rgb = colour & ~IM_COL32_A_MASK;
  dl->PrimReserve((n - 1) * 6, (n - 1) * 4);
  for (int i = 0; i + 1 < n; ++i) {
    const float ya = ys[i];
    const float yb = ys[i + 1];
    const float ia = inset(ya);
    const float ib = inset(yb);
    const ImU32 ca = rgb | (static_cast<ImU32>(std::clamp(alpha(ya), 0.0f, 1.0f) * 255.0f + 0.5f) << IM_COL32_A_SHIFT);
    const ImU32 cb = rgb | (static_cast<ImU32>(std::clamp(alpha(yb), 0.0f, 1.0f) * 255.0f + 0.5f) << IM_COL32_A_SHIFT);
    const ImDrawIdx base = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
    dl->PrimWriteVtx(ImVec2(a.x + ia, ya), uv, ca);
    dl->PrimWriteVtx(ImVec2(b.x - ia, ya), uv, ca);
    dl->PrimWriteVtx(ImVec2(b.x - ib, yb), uv, cb);
    dl->PrimWriteVtx(ImVec2(a.x + ib, yb), uv, cb);
    dl->PrimWriteIdx(base);
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 1));
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 2));
    dl->PrimWriteIdx(base);
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 2));
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 3));
  }
}

// Vertical full RGBA gradient inside a rounded rectangle via horizontal vertex strips (zero sharp corners).
void StripFillVGrad(ImDrawList* dl, ImVec2 a, ImVec2 b, float r, ImU32 col_top, ImU32 col_bot, int strips = 10) {
  if (b.y <= a.y || b.x <= a.x || strips < 1) return;
  r = std::min(r, std::min(b.x - a.x, b.y - a.y) * 0.5f);

  float ys[32] = {};
  int n = 0;
  for (int i = 0; i <= strips && n < 26; ++i) {
    ys[n++] = a.y + (b.y - a.y) * static_cast<float>(i) / static_cast<float>(strips);
  }
  const float corners[4] = {a.y + r * 0.3f, a.y + r * 0.7f, b.y - r * 0.7f, b.y - r * 0.3f};
  for (float c : corners) {
    if (c > a.y && c < b.y && n < 32) ys[n++] = c;
  }
  std::sort(ys, ys + n);

  const auto inset = [&](float y) -> float {
    const float dy = (y < a.y + r) ? (a.y + r - y) : ((y > b.y - r) ? (y - (b.y - r)) : 0.0f);
    return (dy > 0.0f) ? (r - std::sqrt(std::max(r * r - dy * dy, 0.0f))) : 0.0f;
  };

  const float span = std::max(b.y - a.y, 1.0f);
  const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
  dl->PrimReserve((n - 1) * 6, (n - 1) * 4);
  for (int i = 0; i + 1 < n; ++i) {
    const float ya = ys[i];
    const float yb = ys[i + 1];
    const float ia = inset(ya);
    const float ib = inset(yb);
    const ImU32 ca = LerpColor(col_top, col_bot, (ya - a.y) / span);
    const ImU32 cb = LerpColor(col_top, col_bot, (yb - a.y) / span);
    const ImDrawIdx base = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
    dl->PrimWriteVtx(ImVec2(a.x + ia, ya), uv, ca);
    dl->PrimWriteVtx(ImVec2(b.x - ia, ya), uv, ca);
    dl->PrimWriteVtx(ImVec2(b.x - ib, yb), uv, cb);
    dl->PrimWriteVtx(ImVec2(a.x + ib, yb), uv, cb);
    dl->PrimWriteIdx(base);
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 1));
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 2));
    dl->PrimWriteIdx(base);
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 2));
    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 3));
  }
}

void HairlineTopBevel(ImDrawList* dl, ImVec2 a, ImVec2 b, float r, float ui_s, float alpha_strength) {
  const float inset = std::max(r * 0.85f, 4.0f * ui_s);
  const float y = a.y + 1.0f * ui_s;
  const float w = (b.x - a.x) - 2.0f * inset;
  if (w > 4.0f * ui_s) {
    const ImU32 hot = Alpha(kColGloss, alpha_strength);
    const ImU32 cold = Alpha(kColGloss, 0.0f);
    const float mid = a.x + inset + w * 0.5f;
    dl->AddRectFilledMultiColor(ImVec2(a.x + inset, y), ImVec2(mid, y + 1.0f), cold, hot, hot, cold);
    dl->AddRectFilledMultiColor(ImVec2(mid, y), ImVec2(b.x - inset, y + 1.0f), hot, cold, cold, hot);
  }
}

void HairlineDivider(ImDrawList* dl, float x0, float x1, float y) {
  const float mid = (x0 + x1) * 0.5f;
  dl->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(mid, y + 1.0f),
                              Alpha(kColShade, 0.0f), Alpha(kColShade, 0.72f),
                              Alpha(kColShade, 0.72f), Alpha(kColShade, 0.0f));
  dl->AddRectFilledMultiColor(ImVec2(mid, y), ImVec2(x1, y + 1.0f),
                              Alpha(kColShade, 0.72f), Alpha(kColShade, 0.0f),
                              Alpha(kColShade, 0.0f), Alpha(kColShade, 0.72f));
  dl->AddRectFilledMultiColor(ImVec2(x0, y + 1.0f), ImVec2(mid, y + 2.0f),
                              Alpha(kColGloss, 0.0f), Alpha(kColGloss, 0.14f),
                              Alpha(kColGloss, 0.14f), Alpha(kColGloss, 0.0f));
  dl->AddRectFilledMultiColor(ImVec2(mid, y + 1.0f), ImVec2(x1, y + 2.0f),
                              Alpha(kColGloss, 0.14f), Alpha(kColGloss, 0.0f),
                              Alpha(kColGloss, 0.0f), Alpha(kColGloss, 0.14f));
}

void GlossOverlay(ImDrawList* dl, ImVec2 a, ImVec2 b, float r, float ui_s, float strength = 1.0f) {
  const float h = b.y - a.y;
  const float band = (h > 44.0f * ui_s) ? (30.0f * ui_s) : h;
  StripFill(dl, a, b, r, a.y, a.y + band, 12, kColGloss,
            [&](float y) { return LipGloss((y - a.y) / std::max(band, 1.0f)) * 0.50f * strength; },
            {a.y + band * 0.48f, a.y + band * 0.52f});
  const float glow = std::min(h * 0.28f, 7.0f * ui_s);
  if (glow > 0.5f) {
    StripFill(dl, a, b, r, b.y - glow, b.y, 3, kColGloss,
              [&](float y) { return 0.035f * (y - (b.y - glow)) / glow * strength; });
  }
  HairlineTopBevel(dl, a, b, r, ui_s, 0.44f * strength);
  dl->AddRect(a, b, Alpha(kColGloss, 0.09f * strength), r, 0, 1.0f);
}

void DrawDropShadow(ImDrawList* dl, ImVec2 a, ImVec2 b, float r, float depth) {
  constexpr int kLayers = 4;
  for (int i = kLayers; i >= 1; --i) {
    const float k = static_cast<float>(i) / static_cast<float>(kLayers);
    const float grow = depth * k;
    dl->AddRectFilled(
        ImVec2(a.x + depth * 0.45f - grow * 0.5f, a.y + depth * 0.55f - grow * 0.5f),
        ImVec2(b.x + depth * 0.45f + grow * 0.5f, b.y + depth * 0.55f + grow * 0.5f),
        Alpha(kColShade, 0.36f * (1.0f - k) + 0.08f), r + grow * 0.6f);
  }
}

void DrawCarbonShell(ImDrawList* dl, ImVec2 a, ImVec2 b, float rounding, float ui_s) {
  StripFillVGrad(dl, a, b, rounding, kColShellTop, kColShellBot, 14);
  GlossOverlay(dl, a, b, rounding, ui_s, 0.92f);
  dl->AddRect(a, b, Alpha(kColGloss, 0.16f), rounding, 0, 1.0f);
}

void DrawLacquerCardBg(ImDrawList* dl, ImVec2 a, ImVec2 b, float rounding, float ui_s) {
  DrawDropShadow(dl, a, b, rounding, 4.5f * ui_s);
  StripFillVGrad(dl, a, b, rounding, kColCardTop, kColCardBot, 12);
  GlossOverlay(dl, a, b, rounding, ui_s, 0.85f);
  dl->AddRect(a, b, Alpha(kColGloss, 0.11f), rounding, 0, 1.0f);
}

void DrawWellBg(ImDrawList* dl, ImVec2 a, ImVec2 b, float rounding, float ui_s, bool active) {
  const float h = b.y - a.y;
  StripFillVGrad(dl, a, b, rounding, kColWellTop, kColWellBot, 8);
  const float sh = std::min(h * 0.40f, 6.0f * ui_s);
  if (sh > 0.5f) {
    StripFill(dl, a, b, rounding, a.y, a.y + sh, 4, kColShade,
              [&](float y) { return 0.52f * (1.0f - (y - a.y) / sh); });
  }
  // Light catching the lower rounded lip (one path, zero clip rectangle).
  const float rr = std::min(rounding, std::min(b.x - a.x, h) * 0.5f);
  const float mid = std::max(a.y + h * 0.5f, b.y - rr);
  const float hw = 0.5f;
  dl->PathLineTo(ImVec2(b.x - hw, mid));
  if (rr - hw >= 0.5f) {
    dl->PathArcTo(ImVec2(b.x - rr, b.y - rr), rr - hw, 0.0f, 1.5707963f);
    dl->PathArcTo(ImVec2(a.x + rr, b.y - rr), rr - hw, 1.5707963f, 3.1415927f);
  } else {
    dl->PathLineTo(ImVec2(b.x - hw, b.y - hw));
    dl->PathLineTo(ImVec2(a.x + hw, b.y - hw));
  }
  dl->PathLineTo(ImVec2(a.x + hw, mid));
  dl->PathStroke(Alpha(kColGloss, active ? 0.16f : 0.08f), 0, 1.0f);
  dl->AddRect(a, b, Alpha(kColGloss, active ? 0.12f : 0.06f), rounding, 0, 1.0f);
}

void DrawGlossKnob(ImDrawList* dl, ImVec2 c, float r, ImU32 fill, float dim = 1.0f, bool hovered = false) {
  dl->AddCircleFilled(ImVec2(c.x, c.y + 1.5f), r + 1.2f, Alpha(kColShade, 0.72f * dim));
  dl->AddCircleFilled(c, r, Alpha(fill, dim));
  StripFill(dl, ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), r, c.y - r, c.y + r, 8, kColGloss,
            [&](float y) { return LipGloss((y - (c.y - r)) / std::max(2.0f * r, 1.0f)) * 0.65f * dim; },
            {c.y - r * 0.04f, c.y + r * 0.04f});
  dl->AddCircleFilled(ImVec2(c.x - r * 0.18f, c.y - r * 0.42f), r * 0.30f, Alpha(kColGloss, 0.55f * dim));
  dl->AddCircle(c, r, Alpha(kColGloss, hovered ? 0.78f : (0.34f * dim)), 18, 1.0f);
}

void DrawPearlLed(ImDrawList* dl, ImVec2 center, float radius, bool on) {
  if (on) {
    dl->AddCircleFilled(center, radius * 1.95f, IM_COL32(230, 238, 252, 40));
    dl->AddCircleFilled(center, radius, IM_COL32(204, 212, 224, 255));
    dl->AddCircleFilled(ImVec2(center.x - radius * 0.26f, center.y - radius * 0.26f),
                        radius * 0.46f, IM_COL32(255, 255, 255, 255));
  } else {
    dl->AddCircleFilled(center, radius, IM_COL32(42, 46, 54, 255));
    dl->AddCircle(center, radius, IM_COL32(0, 0, 0, 210), 12, 1.0f);
  }
}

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
      col = IM_COL32(124, 130, 142, 168);
    } else if (t < 0.45f) {
      const float k = t / 0.45f;
      col = LerpColor(IM_COL32(255, 255, 255, 255), IM_COL32(174, 182, 196, 255), k);
    } else {
      const float k = (t - 0.45f) / 0.55f;
      col = LerpColor(IM_COL32(174, 182, 196, 255), IM_COL32(240, 246, 254, 255), k);
    }
    v.col = col;
  }
}

// Note: uses ImGui::CalcTextSize * scale (NEVER ImFont::CalcTextSizeA — not exported by ReShade's ImGui table).
ImVec2 ScaledTextSize(const char* text, float scale = 1.0f) {
  const ImVec2 base = ImGui::CalcTextSize(text);
  return ImVec2(base.x * scale, base.y * scale);
}

void SilverTextAt(ImDrawList* dl, ImVec2 pos, const char* text, float scale = 1.0f, bool disabled = false) {
  ImFont* font = ImGui::GetFont();
  const float fsz = ImGui::GetFontSize() * scale;
  const ImVec2 sz = ScaledTextSize(text, scale);
  dl->AddText(font, fsz, ImVec2(pos.x, pos.y + 1.0f), IM_COL32(0, 0, 0, 215), text);
  const int v0 = dl->VtxBuffer.Size;
  dl->AddText(font, fsz, pos, kColSilverHi, text);
  const int v1 = dl->VtxBuffer.Size;
  ApplyVerticalChrome(dl, v0, v1, pos.y, pos.y + sz.y, disabled);
}

void SilverText(const char* text, float scale = 1.0f, bool disabled = false) {
  const ImVec2 sz = ScaledTextSize(text, scale);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  SilverTextAt(ImGui::GetWindowDrawList(), p, text, scale, disabled);
  ImGui::Dummy(sz);
}

// Right-align helper relative to current row edge (zero deprecated ImGui APIs, zero magic pixel offsets).
void PlaceRight(float row_right_x, float item_w, float min_gap) {
  const float cur_x = ImGui::GetCursorPosX();
  const float target_x = std::max(cur_x + min_gap, row_right_x - item_w);
  ImGui::SetCursorPosX(target_x);
}

bool PhantomToggle(const char* id, bool* v, float ui_s, float scale = 1.0f, bool disabled = false) {
  const float w = 34.0f * ui_s * scale;
  const float h = 18.0f * ui_s * scale;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImGui::BeginDisabled(disabled);
  ImGui::InvisibleButton(id, ImVec2(w, h));
  const bool clicked = ImGui::IsItemClicked() && !disabled;
  const bool hovered = ImGui::IsItemHovered() && !disabled;
  ImGui::EndDisabled();
  if (clicked) *v = !*v;

  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p2(p.x + w, p.y + h);
  const float r = h * 0.5f;
  const ImU32 track_top = *v ? IM_COL32(62, 68, 78, 245) : IM_COL32(6, 7, 10, 242);
  const ImU32 track_bot = *v ? IM_COL32(28, 31, 38, 248) : IM_COL32(16, 18, 24, 240);
  StripFillVGrad(dl, p, p2, r, track_top, track_bot, 6);
  dl->AddRect(p, p2,
              Alpha(kColGloss, hovered ? 0.52f : (*v ? 0.34f : 0.14f)),
              r, 0, 1.0f);

  const float knob_r = r - 2.3f * ui_s * scale;
  const float cx = *v ? (p2.x - r) : (p.x + r);
  const float cy = p.y + r;
  DrawGlossKnob(dl, ImVec2(cx, cy), knob_r,
                *v ? IM_COL32(214, 222, 234, 255) : IM_COL32(58, 64, 74, 255),
                disabled ? 0.5f : 1.0f, hovered);
  return clicked;
}

bool PhantomCheck(const char* id, const char* label, bool* v, float ui_s, bool disabled = false,
                  float row_h = 0.0f) {
  const float box = std::round(15.0f * ui_s);
  const float gap = 6.0f * ui_s;
  const ImVec2 tsz = (label && label[0] != '\0') ? ImGui::CalcTextSize(label) : ImVec2(0.0f, 0.0f);
  const float total_w = box + (tsz.x > 0.0f ? (gap + tsz.x) : 0.0f);
  const float total_h = (row_h > 0.0f) ? row_h : std::max(box, tsz.y + 4.0f * ui_s);
  const ImVec2 p = ImGui::GetCursorScreenPos();

  ImGui::BeginDisabled(disabled);
  ImGui::InvisibleButton(id, ImVec2(total_w, total_h));
  const bool clicked = ImGui::IsItemClicked() && !disabled;
  const bool hovered = ImGui::IsItemHovered() && !disabled;
  ImGui::EndDisabled();
  if (clicked) *v = !*v;

  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 ba(p.x, p.y + (total_h - box) * 0.5f);
  const ImVec2 bb(ba.x + box, ba.y + box);
  const float br = 4.5f * ui_s;

  if (*v) {
    StripFillVGrad(dl, ba, bb, br, IM_COL32(66, 72, 84, 248), IM_COL32(26, 29, 36, 248), 6);
    GlossOverlay(dl, ba, bb, br, ui_s, 0.55f);
    dl->AddRect(ba, bb, Alpha(kColGloss, hovered ? 0.65f : 0.42f), br, 0, 1.0f);
    const ImVec2 c0(ba.x + box * 0.24f, ba.y + box * 0.54f);
    const ImVec2 c1(ba.x + box * 0.44f, ba.y + box * 0.74f);
    const ImVec2 c2(ba.x + box * 0.78f, ba.y + box * 0.28f);
    dl->AddLine(ImVec2(c0.x, c0.y + 1.0f), ImVec2(c1.x, c1.y + 1.0f), Alpha(kColShade, 0.85f), 2.0f * ui_s);
    dl->AddLine(ImVec2(c1.x, c1.y + 1.0f), ImVec2(c2.x, c2.y + 1.0f), Alpha(kColShade, 0.85f), 2.0f * ui_s);
    dl->AddLine(c0, c1, disabled ? kColDim : kColSilverHi, 1.8f * ui_s);
    dl->AddLine(c1, c2, disabled ? kColDim : kColSilverHi, 1.8f * ui_s);
  } else {
    StripFillVGrad(dl, ba, bb, br, IM_COL32(4, 5, 8, 240), IM_COL32(14, 16, 21, 236), 5);
    dl->AddRect(ba, bb, Alpha(kColGloss, hovered ? 0.42f : 0.16f), br, 0, 1.0f);
  }

  if (tsz.x > 0.0f) {
    const ImVec2 tp(bb.x + gap, p.y + (total_h - tsz.y) * 0.5f);
    dl->AddText(ImVec2(tp.x, tp.y + 1.0f), Alpha(kColShade, 0.75f), label);
    dl->AddText(tp, disabled ? kColDim : (hovered ? kColSilverHi : kColLabel), label);
  }
  return clicked;
}

ImVec2 CalcPhantomButtonSize(const char* label, float ui_s, float min_w = 0.0f, float h_override = 0.0f) {
  const ImVec2 tsz = ImGui::CalcTextSize(label);
  const float pad_x = 12.0f * ui_s;
  const float pad_y = 5.0f * ui_s;
  return ImVec2(std::max(min_w, tsz.x + pad_x * 2.0f),
                h_override > 0.0f ? h_override : (tsz.y + pad_y * 2.0f));
}

bool PhantomButton(const char* id, const char* label, float ui_s, ImVec2 size = ImVec2(0.0f, 0.0f),
                   bool disabled = false) {
  const ImVec2 tsz = ImGui::CalcTextSize(label);
  const ImVec2 auto_sz = CalcPhantomButtonSize(label, ui_s);
  const ImVec2 sz(size.x > 0.0f ? size.x : auto_sz.x,
                  size.y > 0.0f ? size.y : auto_sz.y);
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
  DrawDropShadow(dl, p, p2, r, 2.5f * ui_s);
  const ImU32 top = active ? IM_COL32(20, 22, 28, 252)
                           : (hovered ? IM_COL32(52, 57, 68, 252) : IM_COL32(32, 35, 43, 248));
  const ImU32 bot = active ? IM_COL32(8, 9, 12, 252)
                           : (hovered ? IM_COL32(18, 21, 26, 252) : IM_COL32(10, 12, 16, 248));
  StripFillVGrad(dl, p, p2, r, top, bot, 8);
  GlossOverlay(dl, p, p2, r, ui_s, disabled ? 0.30f : (hovered ? 1.0f : 0.72f));
  dl->AddRect(p, p2,
              Alpha(kColGloss, disabled ? 0.08f : (hovered ? 0.48f : 0.22f)),
              r, 0, 1.0f);

  const ImVec2 tp(p.x + (sz.x - tsz.x) * 0.5f,
                  p.y + (sz.y - tsz.y) * 0.5f + (active ? 0.5f * ui_s : 0.0f));
  SilverTextAt(dl, tp, label, 1.0f, disabled);
  return pressed;
}

bool SegmentedPills(const char* id, int* value, const char* const* labels, int count, float ui_s,
                    bool disabled = false, const char* const* tooltips = nullptr) {
  ImGui::PushID(id);
  const float avail = std::max(ImGui::GetContentRegionAvail().x, 48.0f * ui_s);
  const float h = ImGui::GetTextLineHeight() + 8.0f * ui_s;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const ImVec2 p2(p.x + avail, p.y + h);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const float r = h * 0.5f;
  DrawWellBg(dl, p, p2, r, ui_s, !disabled);

  const float inner_pad = 2.0f * ui_s;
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
    const bool tip_hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort);
    if (ImGui::IsItemClicked() && !disabled && *value != i) {
      *value = i;
      changed = true;
    }
    if (tip_hovered && tooltips && tooltips[i] && tooltips[i][0] != '\0') {
      ImGui::SetTooltip("%s", tooltips[i]);
    }
    const bool active = (*value == i);
    const float cr = (cb.y - ca.y) * 0.5f;
    if (active) {
      StripFillVGrad(dl, ca, cb, cr,
                     IM_COL32(76, 83, 96, 252), IM_COL32(24, 27, 34, 252), 7);
      GlossOverlay(dl, ca, cb, cr, ui_s, disabled ? 0.35f : 0.78f);
      dl->AddRect(ca, cb, Alpha(kColGloss, disabled ? 0.16f : 0.42f), cr, 0, 1.0f);
    } else if (hovered) {
      dl->AddRectFilled(ca, cb, Alpha(kColGloss, 0.08f), cr);
    }
    const ImVec2 tsz = ImGui::CalcTextSize(labels[i]);
    const ImVec2 tp(ca.x + (cell_w - tsz.x) * 0.5f, ca.y + (cb.y - ca.y - tsz.y) * 0.5f);
    if (active) {
      SilverTextAt(dl, tp, labels[i], 1.0f, disabled);
    } else {
      dl->AddText(tp, disabled ? kColDim : (hovered ? kColSilverHi : kColSub), labels[i]);
    }
    ImGui::PopID();
  }
  ImGui::EndDisabled();

  ImGui::SetCursorScreenPos(ImVec2(p.x, p2.y + 4.0f * ui_s));
  ImGui::Dummy(ImVec2(0.0f, 0.0f));
  ImGui::PopID();
  return changed;
}

bool NoirSlider(const char* id, const char* label, float* value, float lo, float hi,
                const char* fmt, float ui_s, bool bipolar = false, bool disabled = false,
                bool commit_on_release = false, float* commit_out = nullptr, bool* active_out = nullptr,
                const float* reset_val = nullptr, float width_override = 0.0f, float row_h_override = 0.0f,
                const char* tooltip = nullptr) {
  ImGui::PushID(id);
  const float avail = (width_override > 0.0f)
                          ? width_override
                          : std::max(ImGui::GetContentRegionAvail().x, 56.0f * ui_s);
  const ImVec2 top = ImGui::GetCursorScreenPos();
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const float lh = ImGui::GetTextLineHeight();
  const bool has_label = (label != nullptr && label[0] != '\0');
  const float range = std::max(hi - lo, 1e-5f);
  const float step = (range > 10.0f) ? 1.0f : 0.01f;
  const auto snap = [&](float v) -> float {
    return std::clamp(std::round(v / step) * step, lo, hi);
  };

  if (has_label) {
    char vbuf[48] = {};
    std::snprintf(vbuf, sizeof(vbuf), fmt, *value);
    const ImVec2 vsz = ImGui::CalcTextSize(vbuf);
    dl->AddText(ImVec2(top.x, top.y), disabled ? kColDim : kColLabel, label);
    SilverTextAt(dl, ImVec2(top.x + avail - vsz.x, top.y), vbuf, 1.0f, disabled);
  }

  const float track_h = std::max(5.0f, 6.0f * ui_s);
  const float hit_h = (row_h_override > 0.0f) ? row_h_override : std::max(16.0f, 16.0f * ui_s);
  const float hit_y = has_label ? (top.y + lh + 2.0f * ui_s) : top.y;
  const float track_y = hit_y + (hit_h - track_h) * 0.5f;

  ImGui::SetCursorScreenPos(ImVec2(top.x, hit_y));
  ImGui::BeginDisabled(disabled);
  ImGui::InvisibleButton("sl", ImVec2(avail, hit_h));
  const bool hovered = ImGui::IsItemHovered() && !disabled;
  const bool activated = ImGui::IsItemActivated() && !disabled;
  const bool active = ImGui::IsItemActive() && !disabled;
  const bool deactivated = ImGui::IsItemDeactivated() && !disabled;
  if (tooltip && tooltip[0] != '\0' && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
    ImGui::SetTooltip("%s", tooltip);
  }

  ImGuiStorage* storage = ImGui::GetStateStorage();
  const ImGuiID key_prev_act = ImGui::GetID("##pa");
  const ImGuiID key_fine_val = ImGui::GetID("##fv");
  const ImGuiID key_prev_mx = ImGui::GetID("##pm");

  // Capture previous active state BEFORE updating *active_out (fixes InvisibleButton commit-on-release bug).
  const bool was_active = (active_out && *active_out) || storage->GetBool(key_prev_act, false);

  bool changed = false;
  bool committed = false;

  const bool right_reset = hovered && (reset_val != nullptr) &&
                           ImGui::IsMouseClicked(ImGuiMouseButton_Right);
  if (right_reset) {
    const float rv = snap(*reset_val);
    *value = rv;
    storage->SetFloat(key_fine_val, rv);
    if (commit_on_release) {
      if (commit_out) *commit_out = rv;
      committed = true;
    } else {
      changed = true;
    }
  } else if (activated || active) {
    const float mx = ImGui::GetIO().MousePos.x;
    if (activated) {
      if (ImGui::GetIO().KeyShift) {
        storage->SetFloat(key_fine_val, *value);
      } else {
        const float t_new = std::clamp((mx - top.x) / avail, 0.0f, 1.0f);
        const float raw_v = lo + t_new * range;
        const float nv = snap(raw_v);
        storage->SetFloat(key_fine_val, raw_v);
        if (std::fabs(nv - *value) > 1e-5f) {
          *value = nv;
          if (!commit_on_release) changed = true;
        }
      }
      storage->SetFloat(key_prev_mx, mx);
    } else if (ImGui::GetIO().KeyShift) {
      const float prev_mx = storage->GetFloat(key_prev_mx, mx);
      const float fine_v = storage->GetFloat(key_fine_val, *value);
      const float raw_v = std::clamp(fine_v + 0.1f * ((mx - prev_mx) / avail) * range, lo, hi);
      storage->SetFloat(key_fine_val, raw_v);
      storage->SetFloat(key_prev_mx, mx);
      const float nv = snap(raw_v);
      if (std::fabs(nv - *value) > 1e-5f) {
        *value = nv;
        if (!commit_on_release) changed = true;
      }
    } else {
      const float t_new = std::clamp((mx - top.x) / avail, 0.0f, 1.0f);
      const float raw_v = lo + t_new * range;
      storage->SetFloat(key_fine_val, raw_v);
      storage->SetFloat(key_prev_mx, mx);
      const float nv = snap(raw_v);
      if (std::fabs(nv - *value) > 1e-5f) {
        *value = nv;
        if (!commit_on_release) changed = true;
      }
    }
  }

  if (active_out) *active_out = active;
  storage->SetBool(key_prev_act, active);

  if (commit_on_release && !right_reset && (deactivated || (was_active && !active))) {
    const float cv = std::clamp(*value, lo, hi);
    *value = cv;
    if (commit_out) *commit_out = cv;
    committed = true;
  }
  ImGui::EndDisabled();

  // Rounded obsidian groove track + metallic rounded fill (zero sharp corners).
  const float t = std::clamp((*value - lo) / range, 0.0f, 1.0f);
  const float tr = track_h * 0.5f;
  const ImVec2 ta(top.x, track_y);
  const ImVec2 tb(top.x + avail, track_y + track_h);
  StripFillVGrad(dl, ta, tb, tr, IM_COL32(2, 3, 5, 240), IM_COL32(14, 16, 22, 232), 4);
  dl->AddRect(ta, tb, Alpha(kColGloss, 0.11f), tr, 0, 1.0f);

  if (bipolar) {
    const float cx = top.x + avail * 0.5f;
    dl->AddLine(ImVec2(cx, track_y - 1.5f * ui_s), ImVec2(cx, track_y + track_h + 1.5f * ui_s),
                Alpha(kColGloss, disabled ? 0.14f : 0.34f), 1.0f);
  }

  const float fill_a = bipolar ? std::min(0.5f, t) : 0.0f;
  const float fill_b = bipolar ? std::max(0.5f, t) : t;
  if (fill_b - fill_a > 0.002f) {
    const ImVec2 fa(top.x + fill_a * avail, track_y);
    const ImVec2 fb(top.x + fill_b * avail, track_y + track_h);
    const ImU32 f_top = disabled ? IM_COL32(118, 126, 138, 92) : IM_COL32(236, 242, 252, 248);
    const ImU32 f_bot = disabled ? IM_COL32(82, 88, 98, 84) : IM_COL32(112, 122, 138, 242);
    StripFillVGrad(dl, fa, fb, tr, f_top, f_bot, 4);
  }

  const float kx = top.x + t * avail;
  const float ky = track_y + tr;
  const float kr = ((hovered || active) ? 7.2f : 6.2f) * ui_s;
  DrawGlossKnob(dl, ImVec2(kx, ky), kr,
                disabled ? IM_COL32(52, 57, 66, 255) : IM_COL32(36, 40, 48, 255),
                disabled ? 0.55f : 1.0f, hovered || active);

  // In labeled mode advance cursor below the slider; in inline mode keep the InvisibleButton rect intact for SameLine().
  if (has_label) {
    ImGui::SetCursorScreenPos(ImVec2(top.x, hit_y + hit_h + 2.5f * ui_s));
    ImGui::Dummy(ImVec2(avail, 0.0f));
  }
  ImGui::PopID();
  return changed || committed;
}

void DrawPhantomProgress(float progress, const char* text, float ui_s) {
  const float avail = std::max(ImGui::GetContentRegionAvail().x, 40.0f * ui_s);
  const float h = ImGui::GetTextLineHeight() + 10.0f * ui_s;
  const ImVec2 a = ImGui::GetCursorScreenPos();
  const ImVec2 b(a.x + avail, a.y + h);
  const float r = h * 0.5f;
  ImDrawList* dl = ImGui::GetWindowDrawList();
  DrawWellBg(dl, a, b, r, ui_s, true);
  const float p = std::clamp(progress, 0.0f, 1.0f);
  if (p > 0.01f) {
    const float inset = 2.0f * ui_s;
    const ImVec2 fa(a.x + inset, a.y + inset);
    const ImVec2 fb(a.x + inset + (avail - inset * 2.0f) * p, b.y - inset);
    const float fr = (fb.y - fa.y) * 0.5f;
    StripFillVGrad(dl, fa, fb, fr, IM_COL32(198, 208, 224, 240), IM_COL32(84, 92, 106, 240), 6);
    GlossOverlay(dl, fa, fb, fr, ui_s, 0.72f);
  }
  const ImVec2 tsz = ImGui::CalcTextSize(text);
  SilverTextAt(dl, ImVec2(a.x + (avail - tsz.x) * 0.5f, a.y + (h - tsz.y) * 0.5f), text);
  ImGui::Dummy(ImVec2(avail, h));
}

bool BeginSurface(const char* id, float min_h, float pad, float rounding, float ui_s,
                  bool is_well, bool active = true) {
  SurfaceFrame f;
  f.parent_dl = ImGui::GetWindowDrawList();
  f.pad = pad;
  f.min_h = min_h;
  f.rounding = rounding;
  f.ui_s = ui_s;
  f.is_well = is_well;
  f.active = active;
  g_surfaces.push_back(f);

  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
  return ImGui::BeginChild(id, ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY, kChildWinFlags);
}

void EndSurface(float* out_natural_h = nullptr) {
  const SurfaceFrame f = g_surfaces.back();
  g_surfaces.pop_back();

  const float spacing_y = ImGui::GetStyle().ItemSpacing.y;
  const float content_end = std::max(f.pad, ImGui::GetCursorPosY() - spacing_y);
  const float natural_h = content_end + f.pad;
  if (out_natural_h) *out_natural_h = natural_h;

  if (f.min_h > natural_h + 0.5f) {
    ImGui::SetCursorPosY(f.min_h - f.pad);
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
  }
  ImGui::EndChild();
  ImGui::PopStyleVar();

  const ImVec2 a = ImGui::GetItemRectMin();
  const ImVec2 b = ImGui::GetItemRectMax();
  if (f.is_well) {
    DrawWellBg(f.parent_dl, a, b, f.rounding, f.ui_s, f.active);
  } else {
    DrawLacquerCardBg(f.parent_dl, a, b, f.rounding, f.ui_s);
  }
}

bool BeginCard(const char* id, float ui_s, float min_h = 0.0f, float pad_scale = 12.0f) {
  return BeginSurface(id, min_h, pad_scale * ui_s, 14.0f * ui_s, ui_s, false, true);
}

void EndCard(float* out_natural_h = nullptr) {
  EndSurface(out_natural_h);
}

bool BeginWell(const char* id, float ui_s, bool active, float min_h = 0.0f, float pad_scale = 10.0f) {
  return BeginSurface(id, min_h, pad_scale * ui_s, 10.0f * ui_s, ui_s, true, active);
}

void EndWell(float* out_natural_h = nullptr) {
  EndSurface(out_natural_h);
}

}  // namespace

void DrawSettingsTab(reshade::api::effect_runtime*) {
  Settings s = GetSettings();
  const auto st = graph::GetStatus();
  const std::string route = hooks::ActiveRoute();
  const float ui_s = std::clamp(ImGui::GetTextLineHeight() / 14.0f, 0.90f, 2.50f);

  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * ui_s, 7.0f * ui_s));
  if (BeginCard("QcnTabCard", ui_s, 0.0f, 12.0f)) {
    const float row_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    const ImVec2 lp = ImGui::GetCursorScreenPos();
    const float lh = ImGui::GetTextLineHeight();
    DrawPearlLed(ImGui::GetWindowDrawList(),
                 ImVec2(lp.x + 5.0f * ui_s, lp.y + lh * 0.5f), 4.0f * ui_s, s.enabled && st.active);
    ImGui::Dummy(ImVec2(14.0f * ui_s, lh));
    ImGui::SameLine(0.0f, 6.0f * ui_s);
    SilverText("QUANTUM CORE NEXT", 1.05f, !s.enabled);
    ImGui::SameLine(0.0f, 8.0f * ui_s);
    ImGui::TextColored(ImColor(kColSub), "%s", QCN_VERSION_LABEL);

    const char* btn_lbl = s.panel_open ? "Hide Panel" : "Show Panel";
    const ImVec2 btn_sz = CalcPhantomButtonSize(btn_lbl, ui_s);
    ImGui::SameLine();
    PlaceRight(row_right, btn_sz.x, 12.0f * ui_s);
    if (PhantomButton("##tab_panel_btn", btn_lbl, ui_s, btn_sz)) {
      s.panel_open = !s.panel_open;
      SetSettings(s);
      if (s.auto_save) SaveSettings();
    }

    const float div_y = ImGui::GetCursorScreenPos().y + 2.0f * ui_s;
    const ImVec2 win_p = ImGui::GetWindowPos();
    HairlineDivider(ImGui::GetWindowDrawList(),
                    win_p.x + 12.0f * ui_s,
                    win_p.x + ImGui::GetWindowSize().x - 12.0f * ui_s,
                    div_y);
    ImGui::Dummy(ImVec2(0.0f, 6.0f * ui_s));

    const char* guides_lbl = st.has_guides ? (st.has_depth ? "MV+DEPTH" : "MV") : "NONE";
    const char* hud_lbl = st.hud_preserved ? (st.hud_smooth ? "SMOOTH" : "CRISP") : "N/A";
    ImGui::TextColored(ImColor(kColLabel), "%s", s.enabled ? "Active" : "Bypassed");
    ImGui::SameLine(0.0f, 10.0f * ui_s);
    ImGui::TextColored(ImColor(kColSub), "Route %s  |  %ux%u  |  Guides %s  |  HUD %s",
                       route.c_str(), st.width, st.height, guides_lbl, hud_lbl);
  }
  EndCard();
  ImGui::PopStyleVar();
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

  const ImGuiIO& io = ImGui::GetIO();
  const float lh = ImGui::GetTextLineHeight();
  const float ui_s = std::clamp(lh / 14.0f, 0.90f, 2.50f);
  const float max_w = std::max(360.0f, io.DisplaySize.x * 0.90f);
  const float panel_w = std::clamp(820.0f * ui_s, std::min(680.0f, max_w), max_w);

  ImGui::SetNextWindowSize(ImVec2(panel_w, 0.0f), ImGuiCond_Always);

  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 18.0f * ui_s);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * ui_s, 14.0f * ui_s));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * ui_s);
  ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * ui_s);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * ui_s, 7.0f * ui_s));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 0));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(14, 16, 22, 240));
  ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(30, 34, 42, 250));
  ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(42, 48, 58, 255));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(10, 12, 16, 248));
  ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(44, 50, 62, 232));
  ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(62, 70, 84, 242));
  ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(74, 82, 98, 248));
  ImGui::PushStyleColor(ImGuiCol_CheckMark, IM_COL32(238, 244, 252, 255));
  ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(255, 255, 255, 34));
  ImGui::PushStyleColor(ImGuiCol_Text, kColLabel);

  bool open = s.panel_open;
  constexpr ImGuiWindowFlags kWinFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
      ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize;

  if (ImGui::Begin("##QcnPhantomPanel", &open, kWinFlags)) {
    const ImVec2 win_pos = ImGui::GetWindowPos();
    const ImVec2 win_sz = ImGui::GetWindowSize();
    DrawCarbonShell(ImGui::GetWindowDrawList(), win_pos,
                    ImVec2(win_pos.x + win_sz.x, win_pos.y + win_sz.y), 18.0f * ui_s, ui_s);

    // ---- TOP BAR ----
    if (BeginCard("QcnTopBar", ui_s, 0.0f, 10.0f)) {
      const float row_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
      const float btn_h = lh + 8.0f * ui_s;
      const float row_start_y = ImGui::GetCursorPosY();

      // Left cluster: power toggle + pearl LED + title + status.
      const float tog_h = 18.0f * ui_s;
      ImGui::SetCursorPosY(row_start_y + (btn_h - tog_h) * 0.5f);
      changed |= PhantomToggle("##power", &s.enabled, ui_s);

      ImGui::SameLine(0.0f, 8.0f * ui_s);
      {
        const ImVec2 lp = ImGui::GetCursorScreenPos();
        DrawPearlLed(ImGui::GetWindowDrawList(),
                     ImVec2(lp.x + 5.0f * ui_s, lp.y + tog_h * 0.5f),
                     4.0f * ui_s, s.enabled && st.active);
        ImGui::Dummy(ImVec2(12.0f * ui_s, tog_h));
      }

      ImGui::SameLine(0.0f, 6.0f * ui_s);
      const ImVec2 title_sz = ScaledTextSize("QUANTUM CORE NEXT", 1.06f);
      ImGui::SetCursorPosY(row_start_y + (btn_h - title_sz.y) * 0.5f);
      SilverText("QUANTUM CORE NEXT", 1.06f, !s.enabled);

      ImGui::SameLine(0.0f, 8.0f * ui_s);
      ImGui::SetCursorPosY(row_start_y + (btn_h - lh) * 0.5f);
      ImGui::TextColored(ImColor(s.enabled ? kColLabel : kColDim), "%s", s.enabled ? "ON" : "OFF");

      // Right cluster: dynamic widths for Preset dropdown + Save + Del + Auto + X.
      const auto presets = ListPresets();
      const bool has_presets = !presets.empty();
      if (!has_presets) {
        s.active_preset = -1;
      } else if (s.active_preset >= static_cast<int>(presets.size())) {
        s.active_preset = -1;
      }
      const bool can_delete = has_presets && s.active_preset >= 0 &&
                              s.active_preset < static_cast<int>(presets.size());
      const char* preview = !has_presets
                                ? "No Presets"
                                : (can_delete ? presets[static_cast<size_t>(s.active_preset)].c_str() : "Custom");

      const float combo_w = std::clamp(
          std::max(ImGui::CalcTextSize("No Presets").x, ImGui::CalcTextSize(preview).x) + 46.0f * ui_s,
          132.0f * ui_s, 220.0f * ui_s);
      const ImVec2 save_sz = CalcPhantomButtonSize("Save", ui_s, 0.0f, btn_h);
      const ImVec2 del_sz = CalcPhantomButtonSize("Del", ui_s, 0.0f, btn_h);
      const float auto_w = std::round(15.0f * ui_s) + 6.0f * ui_s + ImGui::CalcTextSize("Auto").x;
      const ImVec2 close_sz(btn_h, btn_h);
      const float gap = 6.0f * ui_s;
      const float right_group_w = combo_w + gap + save_sz.x + gap + del_sz.x + 8.0f * ui_s +
                                  auto_w + 8.0f * ui_s + close_sz.x;

      ImGui::SameLine();
      ImGui::SetCursorPosY(row_start_y);
      PlaceRight(row_right, right_group_w, 12.0f * ui_s);

      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * ui_s, (btn_h - lh) * 0.5f));
      ImGui::SetNextItemWidth(combo_w);
      ImGui::BeginDisabled(!has_presets);
      if (ImGui::BeginCombo("##presets", preview)) {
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
      ImGui::EndDisabled();
      ImGui::PopStyleVar();

      ImGui::SameLine(0.0f, gap);
      ImGui::SetCursorPosY(row_start_y);
      if (PhantomButton("##savebtn", "Save", ui_s, save_sz)) {
        SaveSettings();
        g_show_save_popup = true;
        g_save_toast_until = ImGui::GetTime() + 1.5;
      }
      Tip("Saves current settings and opens the Save Named Preset dialog.");

      ImGui::SameLine(0.0f, gap);
      ImGui::SetCursorPosY(row_start_y);
      if (PhantomButton("##delbtn", "Del", ui_s, del_sz, !can_delete) && can_delete) {
        if (DeleteNamedPreset(presets[static_cast<size_t>(s.active_preset)])) {
          s = GetSettings();
        }
      }
      if (can_delete) Tip("Deletes the currently selected user preset.");

      ImGui::SameLine(0.0f, 8.0f * ui_s);
      ImGui::SetCursorPosY(row_start_y);
      changed |= PhantomCheck("##auto_save", "Auto", &s.auto_save, ui_s, false, btn_h);

      ImGui::SameLine(0.0f, 8.0f * ui_s);
      ImGui::SetCursorPosY(row_start_y);
      if (PhantomButton("##close", "X", ui_s, close_sz)) {
        open = false;
      }

      // Telemetry strip below top controls.
      const ImVec2 top_win = ImGui::GetWindowPos();
      const float div_y = ImGui::GetCursorScreenPos().y + 1.0f * ui_s;
      HairlineDivider(ImGui::GetWindowDrawList(),
                      top_win.x + 10.0f * ui_s,
                      top_win.x + ImGui::GetWindowSize().x - 10.0f * ui_s,
                      div_y);
      ImGui::Dummy(ImVec2(0.0f, 5.0f * ui_s));

      const float tel_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
      const char* guides_lbl = st.has_guides ? (st.has_depth ? "MV+DEPTH" : "MV") : "NONE";
      const char* hud_lbl = st.hud_preserved ? (st.hud_smooth ? "SMOOTH" : "CRISP") : "N/A";
      ImGui::TextColored(ImColor(kColSub), "ROUTE %s   |   RES %ux%u   |   GUIDES %s   |   HUD %s",
                         route.c_str(), st.width, st.height, guides_lbl, hud_lbl);
      if (ImGui::GetTime() < g_save_toast_until) {
        const ImVec2 sv_sz = ImGui::CalcTextSize("SAVED");
        ImGui::SameLine();
        PlaceRight(tel_right, sv_sz.x, 10.0f * ui_s);
        SilverText("SAVED");
      }
    }
    EndCard();

    // Save Named Preset modal.
    if (g_show_save_popup) {
      if (g_preset_name[0] == '\0') {
        const auto cur_presets = ListPresets();
        if (s.active_preset >= 0 && s.active_preset < static_cast<int>(cur_presets.size())) {
          std::snprintf(g_preset_name, sizeof(g_preset_name), "%s",
                        cur_presets[static_cast<size_t>(s.active_preset)].c_str());
        }
      }
      ImGui::OpenPopup("Save Named Preset");
      g_show_save_popup = false;
    }
    if (ImGui::BeginPopupModal("Save Named Preset", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize)) {
      ImGui::SetNextItemWidth(220.0f * ui_s);
      const bool submitted = ImGui::InputTextWithHint("##pname", "Preset name",
                                                      g_preset_name, sizeof(g_preset_name),
                                                      ImGuiInputTextFlags_EnterReturnsTrue);
      const bool valid_name = (g_preset_name[0] != '\0');
      const ImVec2 sv_bsz = CalcPhantomButtonSize("Save Preset", ui_s, 104.0f * ui_s);
      const ImVec2 cl_bsz = CalcPhantomButtonSize("Cancel", ui_s, 80.0f * ui_s);
      if ((PhantomButton("##modal_save", "Save Preset", ui_s, sv_bsz, !valid_name) || submitted) && valid_name) {
        if (SaveNamedPreset(g_preset_name)) {
          s = GetSettings();
          g_save_toast_until = ImGui::GetTime() + 1.5;
        }
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine(0.0f, 8.0f * ui_s);
      if (PhantomButton("##modal_cancel", "Cancel", ui_s, cl_bsz)) {
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndPopup();
    }

    // ---- PASSES CARD (Asymmetric 0.90 | 1.05 | 1.05 locked side-by-side) ----
    static const char* kNets[] = {"A", "B"};
    static const char* kModels[] = {"D", "N", "C", "P"};
    static const char* kModelTips[] = {
        "D — Default",
        "N — Natural",
        "C — Cinematic",
        "P — Prism",
    };

    if (BeginCard("QcnPassesCard", ui_s, 0.0f, 12.0f)) {
      const float hdr_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
      SilverText("PASSES", 0.95f);

      const int n_on = 1 + (s.pass[1].enabled ? 1 : 0) + (s.pass[2].enabled ? 1 : 0);
      char sum[96] = {};
      if (s.pass[1].enabled && s.pass[2].enabled) {
        std::snprintf(sum, sizeof(sum), "%dx  ·  1.00x / %.2fx / %.2fx",
                      n_on, s.pass[1].scale, s.pass[2].scale);
      } else if (s.pass[1].enabled) {
        std::snprintf(sum, sizeof(sum), "%dx  ·  1.00x / %.2fx", n_on, s.pass[1].scale);
      } else if (s.pass[2].enabled) {
        std::snprintf(sum, sizeof(sum), "%dx  ·  1.00x / %.2fx", n_on, s.pass[2].scale);
      } else {
        std::snprintf(sum, sizeof(sum), "1x  ·  1.00x");
      }
      const ImVec2 ssz = ScaledTextSize(sum, 0.92f);
      ImGui::SameLine();
      PlaceRight(hdr_right, ssz.x, 12.0f * ui_s);
      SilverText(sum, 0.92f);
      ImGui::Dummy(ImVec2(0.0f, 2.0f * ui_s));

      const float well_gap = 6.0f * ui_s;
      float p1_nat = 0.0f;
      float sh_nat = 0.0f;
      float p2_nat = 0.0f;
      float p3_nat = 0.0f;

      if (ImGui::BeginTable("QcnPassesTbl", 3, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Col1", ImGuiTableColumnFlags_WidthStretch, 0.90f);
        ImGui::TableSetupColumn("Col2", ImGuiTableColumnFlags_WidthStretch, 1.05f);
        ImGui::TableSetupColumn("Col3", ImGuiTableColumnFlags_WidthStretch, 1.05f);
        ImGui::TableNextRow();

        // Column 1: stacked PASS 1 (top) + SHARED (bottom), flush with columns 2 & 3.
        ImGui::TableSetColumnIndex(0);
        if (BeginWell("QcnPass1Well", ui_s, true, 0.0f, 9.0f)) {
          const ImVec2 lp = ImGui::GetCursorScreenPos();
          DrawPearlLed(ImGui::GetWindowDrawList(),
                       ImVec2(lp.x + 4.5f * ui_s, lp.y + lh * 0.5f), 3.6f * ui_s, true);
          ImGui::Dummy(ImVec2(12.0f * ui_s, lh));
          ImGui::SameLine(0.0f, 5.0f * ui_s);
          SilverText("PASS 1", 0.92f);
          ImGui::Dummy(ImVec2(0.0f, 2.0f * ui_s));

          int net0 = s.pass[0].network - 1;
          ImGui::TextColored(ImColor(kColLabel), "Network");
          if (SegmentedPills("p1net", &net0, kNets, 2, ui_s)) {
            s.pass[0].network = net0 + 1;
            changed = true;
          }
          ImGui::TextColored(ImColor(kColLabel), "Model");
          changed |= SegmentedPills("p1mod", &s.pass[0].style, kModels, 4, ui_s, false, kModelTips);
          changed |= NoirSlider("p1tone", "Local Tone", &s.pass[0].local_tone, 0.0f, 2.0f, "%.2f",
                                ui_s, false, false, false, nullptr, nullptr, &kResetZero);
        }
        EndWell(&p1_nat);
        g_pass1_h = p1_nat;

        ImGui::Dummy(ImVec2(0.0f, well_gap));
        const float shared_min_h = std::max(0.0f, g_passes_row_h - g_pass1_h - well_gap);
        if (BeginWell("QcnSharedWell", ui_s, true, shared_min_h, 9.0f)) {
          const float sh_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
          SilverText("SHARED", 0.92f);
          const ImVec2 all_sz = ImGui::CalcTextSize("All");
          ImGui::SameLine();
          PlaceRight(sh_right, all_sz.x, 8.0f * ui_s);
          ImGui::TextColored(ImColor(kColSub), "All");
          ImGui::Dummy(ImVec2(0.0f, 2.0f * ui_s));

          changed |= NoirSlider("sh_int", "Intensity", &s.intensity, 0.0f, 3.0f, "%.2f",
                                ui_s, false, false, false, nullptr, nullptr, &kResetOne,
                                0.0f, 0.0f,
                                "0..1 native DLSS NR intensity; above 1.0 amplifies NR delta in ComposeFinish.");
          changed |= NoirSlider("sh_str", "Local Structure", &s.local_structure, 0.0f, 2.0f, "%.2f",
                                ui_s, false, false, false, nullptr, nullptr, &kResetOne);
        }
        EndWell(&sh_nat);

        // Columns 2 & 3: PASS 2 & PASS 3 (toggleable, commit-on-release Scale slider).
        for (int p = 1; p < 3; ++p) {
          ImGui::TableSetColumnIndex(p);
          ImGui::PushID(p);
          const bool en = s.pass[p].enabled;
          char wid[24] = {};
          std::snprintf(wid, sizeof(wid), "QcnPass%dWell", p + 1);
          float nat_h = 0.0f;
          if (BeginWell(wid, ui_s, en, g_passes_row_h, 9.0f)) {
            const float pright = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
            const ImVec2 lp = ImGui::GetCursorScreenPos();
            DrawPearlLed(ImGui::GetWindowDrawList(),
                         ImVec2(lp.x + 4.5f * ui_s, lp.y + lh * 0.5f), 3.6f * ui_s, en);
            ImGui::Dummy(ImVec2(12.0f * ui_s, lh));
            ImGui::SameLine(0.0f, 5.0f * ui_s);
            char title[16] = {};
            std::snprintf(title, sizeof(title), "PASS %d", p + 1);
            SilverText(title, 0.92f, !en);

            const float ptog_w = 34.0f * ui_s * 0.84f;
            ImGui::SameLine();
            PlaceRight(pright, ptog_w, 8.0f * ui_s);
            changed |= PhantomToggle("##ptog", &s.pass[p].enabled, ui_s, 0.84f);
            ImGui::Dummy(ImVec2(0.0f, 2.0f * ui_s));

            if (!g_dragging_scale[p]) g_drag_scale[p] = s.pass[p].scale;
            const bool sc_chg = NoirSlider("psc", "Scale", &g_drag_scale[p], 0.67f, 1.00f, "%.2fx",
                                           ui_s, false, !en, true, &s.pass[p].scale,
                                           &g_dragging_scale[p], &kResetOne, 0.0f, 0.0f,
                                           "Commits on release so NGX features do not churn while dragging. Hold Shift for fine drag, right-click to reset.");
            if (sc_chg) changed = true;

            int net = s.pass[p].network - 1;
            ImGui::TextColored(ImColor(en ? kColLabel : kColDim), "Network");
            if (SegmentedPills("pnet", &net, kNets, 2, ui_s, !en)) {
              s.pass[p].network = net + 1;
              changed = true;
            }
            ImGui::TextColored(ImColor(en ? kColLabel : kColDim), "Model");
            changed |= SegmentedPills("pmod", &s.pass[p].style, kModels, 4, ui_s, !en, kModelTips);

            changed |= NoirSlider("ptone", "Local Tone", &s.pass[p].local_tone, 0.0f, 2.0f, "%.2f",
                                  ui_s, false, !en, false, nullptr, nullptr, &kResetZero);
            changed |= NoirSlider("plgt", "Lighting", &s.pass[p].light, 0.0f, 1.5f, "%.2f",
                                  ui_s, false, !en, false, nullptr, nullptr, &kResetOne);
            changed |= NoirSlider("pdet", "Detail", &s.pass[p].detail, 0.0f, 1.0f, "%.2f",
                                  ui_s, false, !en, false, nullptr, nullptr, &kResetOne);
          }
          EndWell(&nat_h);
          if (p == 1) p2_nat = nat_h;
          else p3_nat = nat_h;
          ImGui::PopID();
        }
        ImGui::EndTable();
      }

      const float col0_nat = p1_nat + well_gap + sh_nat;
      g_passes_row_h = std::max({col0_nat, p2_nat, p3_nat});
    }
    EndCard();

    // ---- MIDDLE ROW (Asymmetric 1.08 | 0.92 locked side-by-side: SKIN | COLOURS) ----
    float skin_card_nat = 0.0f;
    float col_card_nat = 0.0f;
    if (ImGui::BeginTable("QcnMidTbl", 2, ImGuiTableFlags_SizingStretchProp)) {
      ImGui::TableSetupColumn("SkinCol", ImGuiTableColumnFlags_WidthStretch, 1.08f);
      ImGui::TableSetupColumn("ColCol", ImGuiTableColumnFlags_WidthStretch, 0.92f);
      ImGui::TableNextRow();

      // LEFT: SKIN
      ImGui::TableSetColumnIndex(0);
      if (BeginCard("QcnSkinCard", ui_s, g_mid_row_h, 12.0f)) {
        const float sk_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const float sk_hdr_y0 = ImGui::GetCursorPosY();
        SilverText("SKIN", 0.95f);

        const float prev_w = std::round(15.0f * ui_s) + 6.0f * ui_s + ImGui::CalcTextSize("Preview Mask").x;
        ImGui::SameLine();
        ImGui::SetCursorPosY(sk_hdr_y0);
        PlaceRight(sk_right, prev_w, 8.0f * ui_s);
        changed |= PhantomCheck("##sk_prev", "Preview Mask", &s.skin_preview, ui_s, false, lh);
        ImGui::Dummy(ImVec2(0.0f, 2.0f * ui_s));

        const float sk_hdr_used = ImGui::GetCursorPosY() - sk_hdr_y0;
        const float sk_well_min = std::max(0.0f, g_mid_row_h - sk_hdr_used - 24.0f * ui_s);
        if (BeginWell("QcnSkinWell", ui_s, true, sk_well_min, 10.0f)) {
          changed |= PhantomCheck("##sk_auto", "Skin Structure Auto", &s.skin_structure_auto, ui_s);
          if (s.skin_structure_auto) {
            float auto_val = s.local_structure;
            NoirSlider("sk_st_a", "Skin Structure", &auto_val, 0.0f, 2.5f, "Auto (%.2f)", ui_s, false, true);
          } else {
            changed |= NoirSlider("sk_st", "Skin Structure", &s.skin_structure, 0.0f, 2.5f, "%.2f",
                                  ui_s, false, false, false, nullptr, nullptr, &kResetOne);
          }
          float sc_pct = s.skin_colours * 100.0f;
          if (NoirSlider("sk_col", "Skin Colours", &sc_pct, 0.0f, 100.0f, "%.0f%%",
                         ui_s, false, false, false, nullptr, nullptr, &kResetZero)) {
            s.skin_colours = sc_pct * 0.01f;
            changed = true;
          }
          if (ImGui::BeginTable("SkinLD", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            changed |= NoirSlider("sk_lgt", "Skin Light", &s.skin_light, 0.0f, 2.0f, "%.2f",
                                  ui_s, false, false, false, nullptr, nullptr, &kResetOne);
            ImGui::TableSetColumnIndex(1);
            changed |= NoirSlider("sk_det", "Skin Detail", &s.skin_detail, 0.0f, 2.0f, "%.2f",
                                  ui_s, false, false, false, nullptr, nullptr, &kResetOne);
            ImGui::EndTable();
          }
          float scat_pct = s.skin_scatter * 100.0f;
          if (NoirSlider("sk_sct", "Skin Scatter", &scat_pct, 0.0f, 100.0f,
                         scat_pct < 0.5f ? "Off" : "%.0f%%",
                         ui_s, false, false, false, nullptr, nullptr, &kResetZero, 0.0f, 0.0f,
                         "8-tap golden-angle subsurface scatter (wider Red than Blue, pores kept).")) {
            s.skin_scatter = scat_pct * 0.01f;
            changed = true;
          }

          ImGui::Dummy(ImVec2(0.0f, 2.0f * ui_s));
          const float cal_h = lh + 8.0f * ui_s;
          if (cal_active) {
            char cbuf[48] = {};
            std::snprintf(cbuf, sizeof(cbuf), "Calibrating %.0f%%", cal_progress * 100.0f);
            DrawPhantomProgress(cal_progress, cbuf, ui_s);
          } else if (s.skin_calibrated) {
            const float half = (ImGui::GetContentRegionAvail().x - 8.0f * ui_s) * 0.5f;
            if (PhantomButton("##recal", "Recalibrate", ui_s, ImVec2(half, cal_h))) {
              graph::StartSkinCalibration();
            }
            ImGui::SameLine(0.0f, 8.0f * ui_s);
            if (PhantomButton("##rstcal", "Reset Cal", ui_s, ImVec2(half, cal_h))) {
              graph::ResetSkinCalibration();
              s = GetSettings();
            }
          } else {
            if (PhantomButton("##cal", "Calibrate Skin", ui_s,
                              ImVec2(ImGui::GetContentRegionAvail().x, cal_h))) {
              graph::StartSkinCalibration();
            }
          }
          changed |= PhantomCheck("##sk_curv", "Curved surfaces only", &s.skin_curved_only, ui_s);
          Tip("Uses game depth curvature to reject flat walls/floors from the skin mask.");
        }
        EndWell();
      }
      EndCard(&skin_card_nat);

      // RIGHT: COLOURS
      ImGui::TableSetColumnIndex(1);
      if (BeginCard("QcnColCard", ui_s, g_mid_row_h, 12.0f)) {
        const float co_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const float co_hdr_y0 = ImGui::GetCursorPosY();
        SilverText("COLOURS", 0.95f);

        const ImVec2 lf_sz = ImGui::CalcTextSize("Live Flow");
        ImGui::SameLine();
        PlaceRight(co_right, lf_sz.x, 8.0f * ui_s);
        ImGui::TextColored(ImColor(kColSub), "Live Flow");
        ImGui::Dummy(ImVec2(0.0f, 2.0f * ui_s));

        const float co_hdr_used = ImGui::GetCursorPosY() - co_hdr_y0;
        const float co_well_min = std::max(0.0f, g_mid_row_h - co_hdr_used - 24.0f * ui_s);
        if (BeginWell("QcnColWell", ui_s, true, co_well_min, 10.0f)) {
          float kc_pct = s.keep_colours * 100.0f;
          if (NoirSlider("co_kc", "Keep Colours", &kc_pct, 0.0f, 100.0f, "%.0f%%",
                         ui_s, false, false, false, nullptr, nullptr, &kResetZero)) {
            s.keep_colours = kc_pct * 0.01f;
            changed = true;
          }
          changed |= NoirSlider("co_sh", "Sharpness", &s.sharpness, 0.0f, 1.0f, "%.2f",
                                ui_s, false, false, false, nullptr, nullptr, &kResetZero);

          ImGui::Dummy(ImVec2(0.0f, 3.0f * ui_s));
          const ImVec2 div_p = ImGui::GetCursorScreenPos();
          HairlineDivider(ImGui::GetWindowDrawList(),
                          div_p.x, div_p.x + ImGui::GetContentRegionAvail().x, div_p.y);
          ImGui::Dummy(ImVec2(0.0f, 5.0f * ui_s));

          changed |= NoirSlider("co_br", "Brightness", &s.brightness, -1.0f, 1.0f, "%+.2f",
                                ui_s, true, false, false, nullptr, nullptr, &kResetZero);
          changed |= NoirSlider("co_ct", "Contrast", &s.contrast, -1.0f, 1.0f, "%+.2f",
                                ui_s, true, false, false, nullptr, nullptr, &kResetZero);
          changed |= NoirSlider("co_sa", "Saturation", &s.saturation, -1.0f, 1.0f, "%+.2f",
                                ui_s, true, false, false, nullptr, nullptr, &kResetZero);
          changed |= NoirSlider("co_wm", "Warmth", &s.warmth, -1.0f, 1.0f, "%+.2f",
                                ui_s, true, false, false, nullptr, nullptr, &kResetZero);
        }
        EndWell();
      }
      EndCard(&col_card_nat);
      ImGui::EndTable();
    }
    g_mid_row_h = std::max(skin_card_nat, col_card_nat);

    // ---- BOTTOM STRIP (inline Compare slider — zero child window black box!) ----
    if (BeginCard("QcnBottomCard", ui_s, 0.0f, 10.0f)) {
      const float bot_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
      const float bot_y0 = ImGui::GetCursorPosY();
      const float row_h = lh + 8.0f * ui_s;

      const char* guards_lbl = g_guards_open ? "Auto Guards (8) ^" : "Auto Guards (8) v";
      const ImVec2 guards_sz = CalcPhantomButtonSize(guards_lbl, ui_s, 0.0f, row_h);
      const ImVec2 reset_sz = CalcPhantomButtonSize("Reset", ui_s, 0.0f, row_h);
      const float right_w = guards_sz.x + 8.0f * ui_s + reset_sz.x;

      changed |= PhantomCheck("##cmp_on", "Compare", &s.compare_enabled, ui_s, false, row_h);
      ImGui::SameLine(0.0f, 10.0f * ui_s);
      ImGui::SetCursorPosY(bot_y0);

      char cmp_lbl[16] = {};
      if (s.compare_enabled) {
        std::snprintf(cmp_lbl, sizeof(cmp_lbl), "%.0f%%", s.compare_split * 100.0f);
      } else {
        std::snprintf(cmp_lbl, sizeof(cmp_lbl), "Off");
      }
      const float cmp_lbl_w = std::max(ImGui::CalcTextSize("100%").x, ImGui::CalcTextSize("Off").x);
      const float cmp_slider_w = std::clamp(170.0f * ui_s, 96.0f * ui_s, 260.0f * ui_s);
      float cmp_pct = s.compare_split * 100.0f;
      if (NoirSlider("cmp", "", &cmp_pct, 5.0f, 95.0f, "%.0f%%",
                     ui_s, false, !s.compare_enabled, false, nullptr, nullptr, &kResetCmp,
                     cmp_slider_w, row_h)) {
        s.compare_split = cmp_pct * 0.01f;
        changed = true;
      }

      ImGui::SameLine(0.0f, 8.0f * ui_s);
      ImGui::SetCursorPosY(bot_y0 + (row_h - ScaledTextSize(cmp_lbl, 0.92f).y) * 0.5f);
      SilverText(cmp_lbl, 0.92f, !s.compare_enabled);
      const float lbl_pad = std::max(0.0f, cmp_lbl_w - ScaledTextSize(cmp_lbl, 0.92f).x);

      ImGui::SameLine(0.0f, lbl_pad);
      ImGui::SetCursorPosY(bot_y0);
      PlaceRight(bot_right, right_w, 12.0f * ui_s);
      if (PhantomButton("##guards", guards_lbl, ui_s, guards_sz)) {
        g_guards_open = !g_guards_open;
      }
      ImGui::SameLine(0.0f, 8.0f * ui_s);
      ImGui::SetCursorPosY(bot_y0);
      if (PhantomButton("##reset", "Reset", ui_s, reset_sz)) {
        ResetSettingsToDefaults();
        graph::ResetSkinCalibration();
        s = GetSettings();
        g_drag_scale[1] = s.pass[1].scale;
        g_drag_scale[2] = s.pass[2].scale;
        g_dragging_scale[1] = false;
        g_dragging_scale[2] = false;
        changed = true;
      }

      if (g_guards_open) {
        ImGui::Dummy(ImVec2(0.0f, 4.0f * ui_s));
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
            if (BeginWell(gid, ui_s, true, 0.0f, 7.0f)) {
              SilverText(kTitles[i], 0.88f);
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

  ImGui::PopStyleColor(11);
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
