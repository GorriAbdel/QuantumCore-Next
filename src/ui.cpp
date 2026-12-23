#include "ui.hpp"

#include <imgui.h>
#include <reshade.hpp>

#include <cstdio>

#include "graph.hpp"
#include "hooks.hpp"
#include "settings.hpp"
#include "version.hpp"

namespace qcn::ui {
namespace {

constexpr const char* kStyles[] = {"Default", "Natural", "Cinematic", "Prism"};
constexpr const char* kPassStyles[] = {"Same", "Default", "Natural", "Cinematic", "Prism"};

void Tip(const char* text) {
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("%s", text);
  }
}

void DrawStatusDot(bool active) {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const float r = 4.5f;
  const float cy = p.y + ImGui::GetTextLineHeight() * 0.5f;
  dl->AddCircleFilled({p.x + r, cy}, r, active ? IM_COL32(118, 185, 0, 255) : IM_COL32(120, 124, 130, 255));
  ImGui::Dummy({r * 2.f + 4.f, ImGui::GetTextLineHeight()});
  ImGui::SameLine();
}

}  // namespace

void DrawOverlay(reshade::api::effect_runtime*) {
  Settings s = GetSettings();
  bool changed = false;
  const auto st = graph::GetStatus();
  const std::string route = hooks::ActiveRoute();

  // Scoped modern dark-carbon + NVIDIA green styling (strictly popped below).
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.f);
  ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 5.f);
  ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 5.f);
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.f);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.f, 4.f));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(22, 24, 28, 255));
  ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(34, 38, 44, 255));
  ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(44, 50, 56, 255));
  ImGui::PushStyleColor(ImGuiCol_SliderGrab, IM_COL32(118, 185, 0, 230));
  ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, IM_COL32(142, 214, 12, 255));
  ImGui::PushStyleColor(ImGuiCol_CheckMark, IM_COL32(142, 214, 12, 255));
  ImGui::PushStyleColor(ImGuiCol_Tab, IM_COL32(20, 22, 26, 255));
  ImGui::PushStyleColor(ImGuiCol_TabHovered, IM_COL32(46, 68, 14, 255));
  ImGui::PushStyleColor(ImGuiCol_TabActive, IM_COL32(62, 98, 8, 255));
  ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(28, 32, 36, 255));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(46, 68, 14, 255));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(68, 110, 8, 255));

  // Header bar
  DrawStatusDot(st.active && s.enabled);
  ImGui::Text("QuantumCore-Next %s", QCN_VERSION_LABEL);
  ImGui::SameLine();
  changed |= ImGui::Checkbox("Enabled", &s.enabled);
  ImGui::TextDisabled("%s | %ux%u | MV: %s | HUD: %s",
                      route.c_str(), st.width, st.height,
                      st.has_guides ? "RAW" : "OFF",
                      st.hud_preserved ? "CRISP" : "N/A");
  ImGui::Spacing();

  if (ImGui::BeginTabBar("QcnTabs")) {
    if (ImGui::BeginTabItem("Look")) {
      ImGui::Spacing();
      changed |= ImGui::Combo("Style", &s.style, kStyles, IM_ARRAYSIZE(kStyles));
      Tip("Default/Natural/Cinematic run inside DLSS NR. Prism adds linear shadow/midtone balance with skin protection.");
      changed |= ImGui::SliderFloat("Intensity", &s.intensity, 0.0f, 3.0f, "%.2f");
      Tip("0..1 drives native DLSS NR intensity; above 1.0 amplifies the NR lighting/detail delta.");
      changed |= ImGui::SliderFloat("Local Tone", &s.local_tone, 0.0f, 2.0f, "%.2f");
      Tip("Sent to every active pass for full lighting contrast and depth.");
      changed |= ImGui::SliderFloat("Local Structure", &s.local_structure, 0.0f, 2.0f, "%.2f");
      Tip("Controls fine surface and geometry detail reconstruction.");
      changed |= ImGui::SliderFloat("Skin Structure", &s.skin_structure, 0.0f, 2.5f, "%.2f");
      Tip("Controls facial/skin micro-detail inside DLSS NR.");
      ImGui::Separator();
      changed |= ImGui::SliderFloat("Keep Colours", &s.keep_colours, 0.0f, 1.0f, "%.2f");
      Tip("Preserves original game hue while keeping NR luminance shifts.");
      changed |= ImGui::SliderFloat("CAS Sharpness", &s.sharpness, 0.0f, 1.0f, "%.2f");
      Tip("10x10 LDS-cached Contrast Adaptive Sharpening with highlight headroom protection.");
      changed |= ImGui::SliderFloat("Compare Split", &s.compare, 0.0f, 1.0f, s.compare > 0.f ? "%.2f" : "Off");
      Tip("0 = off. Move right to compare original game (left) against NR output (right).");
      ImGui::Spacing();
      if (ImGui::Button("Reset Look")) {
        s.style = 0;
        s.intensity = 1.00f;
        s.local_tone = 0.50f;
        s.local_structure = 1.00f;
        s.skin_structure = 0.85f;
        s.keep_colours = 0.00f;
        s.sharpness = 0.00f;
        s.compare = 0.00f;
        changed = true;
      }
      ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("Passes")) {
      ImGui::Spacing();
      ImGui::Text("Active Passes:");
      for (int count = 1; count <= 3; ++count) {
        ImGui::SameLine();
        char lbl[16] = {};
        std::snprintf(lbl, sizeof(lbl), "%d", count);
        const bool selected = (s.passes == count);
        if (selected) ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(72, 118, 8, 255));
        if (ImGui::Button(lbl, ImVec2(36.f, 0.f))) {
          s.passes = count;
          changed = true;
        }
        if (selected) ImGui::PopStyleColor();
      }
      ImGui::Spacing();
      for (int i = 0; i < s.passes; ++i) {
        ImGui::PushID(i);
        char header[64] = {};
        if (st.pass_w[i] > 0 && st.pass_h[i] > 0) {
          std::snprintf(header, sizeof(header), "Pass %d  (%ux%u)", i + 1, st.pass_w[i], st.pass_h[i]);
        } else {
          std::snprintf(header, sizeof(header), "Pass %d", i + 1);
        }
        ImGui::SeparatorText(header);
        if (i == 0) {
          ImGui::TextDisabled("Scale: 1.00x (locked native)");
        } else {
          changed |= ImGui::SliderFloat("Scale", &s.pass[i].scale, 0.50f, 1.00f, "%.2f");
          Tip("Runs this NR pass at a reduced size and upsamples its full-power residual via joint-bilateral HostResolve.");
        }
        int net_idx = s.pass[i].network - 1;
        if (ImGui::Combo("Network", &net_idx, "Network A\0Network B\0")) {
          s.pass[i].network = net_idx + 1;
          changed = true;
        }
        if (i == 0) {
          ImGui::TextDisabled("Style: %s (set in Look tab)", kStyles[s.style]);
        } else {
          int style_idx = s.pass[i].style + 1;
          if (ImGui::Combo("Style Override", &style_idx, kPassStyles, IM_ARRAYSIZE(kPassStyles))) {
            s.pass[i].style = style_idx - 1;
            changed = true;
          }
        }
        ImGui::PopID();
      }
      ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("Image")) {
      ImGui::Spacing();
      changed |= ImGui::SliderFloat("Brightness", &s.brightness, -1.0f, 1.0f, "%.2f");
      changed |= ImGui::SliderFloat("Contrast", &s.contrast, -1.0f, 1.0f, "%.2f");
      changed |= ImGui::SliderFloat("Saturation", &s.saturation, -1.0f, 1.0f, "%.2f");
      changed |= ImGui::SliderFloat("Warmth", &s.warmth, -1.0f, 1.0f, "%.2f");
      Tip("Constant-luminance BT.709 warmth shift.");
      ImGui::Spacing();
      if (ImGui::Button("Reset Grade")) {
        s.brightness = s.contrast = s.saturation = s.warmth = 0.0f;
        changed = true;
      }
      ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("Status")) {
      ImGui::Spacing();
      changed |= ImGui::Checkbox("Auto Protections", &s.auto_protections);
      Tip("Automatic scene-dependent guards: 2-5px moving-border rim guard (0% static softening) and low-light shadow denoise (0% daylight cost).");
      ImGui::Separator();
      if (ImGui::BeginTable("QcnDiag", 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        auto row = [](const char* k, const char* v) {
          ImGui::TableNextRow();
          ImGui::TableSetColumnIndex(0); ImGui::TextDisabled("%s", k);
          ImGui::TableSetColumnIndex(1); ImGui::Text("%s", v);
        };
        row("Active Route", route.c_str());
        char buf[64] = {};
        std::snprintf(buf, sizeof(buf), "%ux%u", st.width, st.height);
        row("Resolution", buf);
        std::snprintf(buf, sizeof(buf), st.has_guides ? "%ux%u (raw DLSS)" : "None", st.mv_w, st.mv_h);
        row("Motion Guides", buf);
        row("HUD Preservation", st.hud_preserved ? "Dual-UAV Crisp Original" : "N/A (no HUDLess texture)");
        row("Highlight COMPRESS", "Active (SDR Prepare/Restore)");
        row("Rim Blur", s.auto_protections && st.has_guides ? "Quarter-res (2-5px moving border)" : "Bypassed");
        row("Pass Power", "100% (no hidden damping)");
        ImGui::EndTable();
      }
      ImGui::EndTabItem();
    }

    ImGui::EndTabBar();
  }

  ImGui::PopStyleColor(12);
  ImGui::PopStyleVar(5);

  if (changed) {
    SetSettings(s);
    SaveSettings();
  }
}

}  // namespace qcn::ui
