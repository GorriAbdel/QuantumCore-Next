#include <Windows.h>
#include <d3d12.h>
#include <imgui.h>
#include <reshade.hpp>

#include "hooks.hpp"
#include "log.hpp"
#include "settings.hpp"
#include "ui.hpp"
#include "version.hpp"

extern "C" __declspec(dllexport) const char* NAME = "QuantumCore-Next";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Clean-room DLSS 5 Neural Rendering add-on (Direct SDR, Smooth Dual-UAV HUD, Live Flow/OptiScaler, Phantom Carbon Noir UI).";

namespace {

bool g_menu_open = false;

void OnDestroyDevice(reshade::api::device* dev) {
  if (!dev || dev->get_api() != reshade::api::device_api::d3d12) return;
  qcn::hooks::OnDestroyDevice(reinterpret_cast<ID3D12Device*>(dev->get_native()));
}

void OnPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain,
               const reshade::api::rect*, const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
  if (!queue || !swapchain) return;
  reshade::api::device* dev = queue->get_device();
  if (!dev || dev->get_api() != reshade::api::device_api::d3d12) return;
  auto* d12_dev = reinterpret_cast<ID3D12Device*>(dev->get_native());
  auto* d12_q = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
  auto* back = reinterpret_cast<ID3D12Resource*>(swapchain->get_current_back_buffer().handle);
  qcn::hooks::OnPresent(dev, d12_dev, queue, d12_q, back);
}

bool OnOpenOverlay(reshade::api::effect_runtime*, bool open, reshade::api::input_source) {
  g_menu_open = open;
  return false;
}

void OnOverlay(reshade::api::effect_runtime* runtime) {
  if (g_menu_open) qcn::ui::DrawFloatingPanel(runtime);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
  switch (reason) {
    case DLL_PROCESS_ATTACH:
      if (!reshade::register_addon(hModule)) return FALSE;
      qcn::SetAddonModule(hModule);
      qcn::LoadSettings();
      qcn::hooks::Install();
      reshade::register_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
      reshade::register_event<reshade::addon_event::present>(OnPresent);
      reshade::register_event<reshade::addon_event::reshade_open_overlay>(OnOpenOverlay);
      reshade::register_event<reshade::addon_event::reshade_overlay>(OnOverlay);
      reshade::register_overlay(nullptr, qcn::ui::DrawSettingsTab);
      qcn::log::Infof("loaded {}", QCN_VERSION_LABEL);
      break;
    case DLL_PROCESS_DETACH:
      qcn::hooks::Remove();
      reshade::unregister_overlay(nullptr, qcn::ui::DrawSettingsTab);
      reshade::unregister_event<reshade::addon_event::reshade_overlay>(OnOverlay);
      reshade::unregister_event<reshade::addon_event::reshade_open_overlay>(OnOpenOverlay);
      reshade::unregister_event<reshade::addon_event::present>(OnPresent);
      reshade::unregister_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
      reshade::unregister_addon(hModule);
      break;
  }
  return TRUE;
}
