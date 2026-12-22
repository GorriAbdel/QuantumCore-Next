#include "ui.hpp"

#include <imgui.h>
#include <reshade.hpp>

#include "graph.hpp"
#include "hooks.hpp"
#include "settings.hpp"
#include "version.hpp"

namespace qcn::ui {

void DrawOverlay(reshade::api::effect_runtime*) {
  Settings s = GetSettings();
  bool changed = false;

  ImGui::Text("QuantumCore-Next %s", QCN_VERSION_LABEL);
  const auto st = graph::GetStatus();
  ImGui::TextDisabled("Route: %s | %s | %ux%u | Raw MV: %s",
                      hooks::ActiveRoute().c_str(),
                      st.active ? "ACTIVE" : "IDLE",
                      st.width, st.height,
                      st.has_guides ? "YES" : "NO");
  ImGui::Separator();

  changed |= ImGui::Checkbox("Enabled", &s.enabled);
  ImGui::SameLine();
  changed |= ImGui::Checkbox("Game Guides", &s.use_game_guides);
  ImGui::SameLine();
  changed |= ImGui::Checkbox("Before-FG", &s.before_fg);

  changed |= ImGui::SliderInt("Passes", &s.passes, 1, 3);
  for (int i = 0; i < s.passes; ++i) {
    ImGui::PushID(i);
    if (i == 0) ImGui::Text("Pass 1 (1.00x native)");
    else changed |= ImGui::SliderFloat("Scale", &s.pass[i].scale, 0.50f, 1.00f, "%.2f");
    int net_idx = s.pass[i].network - 1;
    if (ImGui::Combo("Network", &net_idx, "Network A\0Network B\0")) {
      s.pass[i].network = net_idx + 1;
      changed = true;
    }
    changed |= ImGui::Combo("Style", &s.pass[i].style, "Default\0Natural\0Cinematic\0");
    if (i > 0) changed |= ImGui::SliderFloat("Pass Damping", &s.pass[i].damp, 0.0f, 1.5f, "%.2f");
    ImGui::PopID();
  }

  ImGui::Separator();
  changed |= ImGui::SliderFloat("Intensity", &s.intensity, 0.0f, 3.0f, "%.2f");
  changed |= ImGui::SliderFloat("Local Tone", &s.local_tone, 0.0f, 2.0f, "%.2f");
  changed |= ImGui::SliderFloat("Local Structure", &s.local_structure, 0.0f, 2.0f, "%.2f");
  changed |= ImGui::SliderFloat("Skin Structure", &s.skin_structure, 0.0f, 2.0f, "%.2f");

  ImGui::Separator();
  changed |= ImGui::SliderFloat("Rim Guard (Moving Borders)", &s.rim_guard, 0.0f, 1.0f, "%.2f");
  changed |= ImGui::SliderFloat("Edge Guard", &s.edge_guard, 0.0f, 1.0f, "%.2f");
  changed |= ImGui::SliderFloat("Low-Light Denoise", &s.low_light, 0.0f, 1.0f, "%.2f");
  changed |= ImGui::SliderFloat("Keep Colours", &s.keep_colours, 0.0f, 1.0f, "%.2f");
  changed |= ImGui::SliderFloat("CAS Sharpness", &s.sharpness, 0.0f, 1.0f, "%.2f");

  ImGui::Separator();
  changed |= ImGui::SliderFloat("Brightness", &s.brightness, -1.0f, 1.0f, "%.2f");
  changed |= ImGui::SliderFloat("Contrast", &s.contrast, -1.0f, 1.0f, "%.2f");
  changed |= ImGui::SliderFloat("Saturation", &s.saturation, -1.0f, 1.0f, "%.2f");
  changed |= ImGui::SliderFloat("Warmth", &s.warmth, -1.0f, 1.0f, "%.2f");

  if (changed) {
    SetSettings(s);
    SaveSettings();
  }
}

}  // namespace qcn::ui
