#pragma once
namespace reshade::api { struct effect_runtime; }
namespace qcn::ui {
// Compact 1-line launcher inside ReShade's Add-ons tab.
void DrawSettingsTab(reshade::api::effect_runtime* runtime);
// Standalone floating Phantom Carbon Noir single-page panel drawn when ReShade overlay is open.
void DrawFloatingPanel(reshade::api::effect_runtime* runtime);
}  // namespace qcn::ui
