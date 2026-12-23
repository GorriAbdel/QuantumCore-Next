#include "hooks.hpp"

#include <Windows.h>
#include <MinHook.h>
#include <d3d12.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include "dx12_util.hpp"
#include "graph.hpp"
#include "log.hpp"
#include "ngx_nr.hpp"
#include "qcn_dxil.h"
#include "settings.hpp"

using Microsoft::WRL::ComPtr;

namespace qcn::hooks {
namespace {

using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using EvalFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using EvalCFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback_C);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using LoadLibFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);

template <class T>
T Param(const NVSDK_NGX_Parameter* p, const char* key, T fallback) {
  T v = fallback;
  if (p) const_cast<NVSDK_NGX_Parameter*>(p)->Get(key, &v);
  return v;
}

struct FeatureInfo {
  NVSDK_NGX_Feature id = NVSDK_NGX_Feature_SuperSampling;
  uint32_t render_w = 0, render_h = 0;
  bool low_res_mv = false;
  bool depth_inverted = false;
};

struct GuideSlot {
  bool valid = false;
  uint64_t serial = 0;
  uint32_t out_w = 0, out_h = 0;
  ComPtr<ID3D12Resource> mv, depth;
  uint32_t mv_x = 0, mv_y = 0, mv_w = 0, mv_h = 0;
  uint32_t d_x = 0, d_y = 0, d_w = 0, d_h = 0;
  float mv_scale_x = 1.f, mv_scale_y = 1.f;
  bool depth_inverted = false;
  bool reset = false;
  bool low_res_mv = false;
  float jitter_x = 0.f, jitter_y = 0.f;
};

// Self-contained device-local SRV->UAV guide copier.
// Owns its own root signature, PSO, and descriptor heap on the exact ID3D12Device* that owns the
// DLSS command list, preventing cross-wrapper descriptor-heap AVs inside ReShade (dxgi.dll).
struct GuideCopier {
  ComPtr<ID3D12Device> dev;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> pso;
  dx12::DescriptorRing desc;

  bool Ensure(ID3D12Device* list_dev) {
    if (!list_dev) return false;
    if (dev && dev.Get() == list_dev && pso && root) return true;
    if (dev && dev.Get() != list_dev) return false;
    if (FAILED(list_dev->CreateRootSignature(0, QCN_COPYGUIDE, sizeof(QCN_COPYGUIDE), IID_PPV_ARGS(&root)))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = root.Get();
    pd.CS = {QCN_COPYGUIDE, sizeof(QCN_COPYGUIDE)};
    if (FAILED(list_dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
      root.Reset();
      return false;
    }
    if (!desc.Init(list_dev, 256)) {
      pso.Reset();
      root.Reset();
      return false;
    }
    dev = list_dev;
    return true;
  }

  void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* src_srv, ID3D12Resource* dst_uav,
            uint32_t w, uint32_t h, bool is_depth) {
    const uint32_t base = desc.AllocateBlock(6);
    auto make_uav = [&](uint32_t slot, ID3D12Resource* r) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
      d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      d.Format = r ? dx12::TypedViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
      dev->CreateUnorderedAccessView(r, nullptr, &d, desc.Cpu(base + slot));
    };
    auto make_srv = [&](uint32_t slot, ID3D12Resource* r, DXGI_FORMAT null_fmt) {
      D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
      d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Texture2D.MipLevels = 1;
      d.Format = r ? dx12::TypedViewFormat(r->GetDesc().Format) : null_fmt;
      dev->CreateShaderResourceView(r, &d, desc.Cpu(base + slot));
    };
    make_uav(0, dst_uav);
    make_uav(1, nullptr);
    make_srv(2, is_depth ? src_srv : nullptr, DXGI_FORMAT_R32_FLOAT);
    make_srv(3, nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
    make_srv(4, nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT);
    make_srv(5, is_depth ? nullptr : src_srv, DXGI_FORMAT_R16G16_FLOAT);

    uint32_t cb[32] = {};
    cb[0] = w; cb[1] = h;
    cb[2] = w; cb[3] = h;
    cb[7] = is_depth ? 1u : 0u;
    ID3D12DescriptorHeap* heaps[] = {desc.Heap()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root.Get());
    list->SetPipelineState(pso.Get());
    list->SetComputeRoot32BitConstants(0, 32, cb, 0);
    list->SetComputeRootDescriptorTable(1, desc.Gpu(base + 0));
    list->SetComputeRootDescriptorTable(2, desc.Gpu(base + 2));
    list->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
  }

  void Reset() {
    desc.Reset();
    pso.Reset();
    root.Reset();
    dev.Reset();
  }
};

constexpr size_t kGuideSlots = 4;
constexpr uint32_t kPresRing = 4;
constexpr uint32_t kMinFrameDim = 256;

struct PresSlot {
  ComPtr<ID3D12CommandAllocator> alloc;
  uint64_t fence_val = 0;
};

std::mutex g_mutex;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_active{false};
std::atomic<uint64_t> g_serial{0};
std::unordered_map<const NVSDK_NGX_Handle*, FeatureInfo> g_features;
std::array<GuideSlot, kGuideSlots> g_guides;
GuideCopier g_copier;

// Owned Before-FG targets (DLSSG.Backbuffer / DLSSG.HUDLess are both in NON_PIXEL_SHADER_RESOURCE during eval).
ComPtr<ID3D12Resource> g_fg_target;
ComPtr<ID3D12Resource> g_fg_hud_back;
D3D12_RESOURCE_STATES g_fg_hud_state = D3D12_RESOURCE_STATE_COMMON;
uint32_t g_fg_hud_w = 0, g_fg_hud_h = 0;
DXGI_FORMAT g_fg_hud_fmt = DXGI_FORMAT_UNKNOWN;
std::atomic<uint64_t> g_fg_last_tick_ms{0};
D3D12_RESOURCE_STATES g_fg_state = D3D12_RESOURCE_STATE_COMMON;
uint32_t g_fg_w = 0, g_fg_h = 0;
DXGI_FORMAT g_fg_fmt = DXGI_FORMAT_UNKNOWN;
std::atomic<bool> g_fg_ready{false};
std::atomic<bool> g_fg_logged{false};
std::atomic<bool> g_fg_bypass_logged{false};
std::atomic<bool> g_proxy_logged{false};
std::string g_route = "Idle";

std::array<PresSlot, kPresRing> g_pres_ring;
uint32_t g_pres_idx = 0;
ComPtr<ID3D12GraphicsCommandList> g_pres_list;
ComPtr<ID3D12Fence> g_pres_fence;
HANDLE g_pres_event = nullptr;
uint64_t g_pres_val = 0;
ComPtr<ID3D12Resource> g_pres_src, g_pres_dst;
uint32_t g_pres_w = 0, g_pres_h = 0;
DXGI_FORMAT g_pres_fmt = DXGI_FORMAT_UNKNOWN;
ID3D12Device* g_pres_dev = nullptr;

CreateFn g_real_create = nullptr;
EvalFn g_real_eval = nullptr;
EvalCFn g_real_eval_c = nullptr;
ReleaseFn g_real_release = nullptr;
LoadLibFn g_real_load = nullptr;

void DrainPresentFenceLocked(DWORD timeout_ms) {
  if (!g_pres_fence || g_pres_val == 0 || !g_pres_event) return;
  if (g_pres_fence->GetCompletedValue() < g_pres_val) {
    if (SUCCEEDED(g_pres_fence->SetEventOnCompletion(g_pres_val, g_pres_event))) {
      WaitForSingleObject(g_pres_event, timeout_ms);
    }
  }
}

bool EnsureFgTarget(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
  if (g_fg_target && g_fg_w == w && g_fg_h == h && g_fg_fmt == fmt) return true;
  g_fg_target.Reset();
  g_fg_state = D3D12_RESOURCE_STATE_COMMON;
  g_fg_target = dx12::CreateTex2D(dev, w, h, fmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, L"QCN FG Target");
  g_fg_w = w; g_fg_h = h; g_fg_fmt = fmt;
  g_fg_ready.store(false, std::memory_order_release);
  return g_fg_target != nullptr;
}

bool EnsureFgHudBack(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
  if (g_fg_hud_back && g_fg_hud_w == w && g_fg_hud_h == h && g_fg_hud_fmt == fmt) return true;
  g_fg_hud_back.Reset();
  g_fg_hud_state = D3D12_RESOURCE_STATE_COPY_DEST;
  g_fg_hud_back = dx12::CreateTex2D(dev, w, h, fmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, L"QCN FG HudBack");
  g_fg_hud_w = w; g_fg_hud_h = h; g_fg_hud_fmt = fmt;
  return g_fg_hud_back != nullptr;
}

void CaptureGuides(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params) {
  if (!list || !params) return;
  FeatureInfo fi{NVSDK_NGX_Feature_SuperSampling, 0, 0, false, false};
  auto it = g_features.find(handle);
  if (it != g_features.end()) {
    fi = it->second;
  } else {
    // Created before our hooks installed: an upscaler evaluate carries Color, Output, and MotionVectors.
    if (!Param<ID3D12Resource*>(params, NVSDK_NGX_Parameter_Color, nullptr) ||
        !Param<ID3D12Resource*>(params, NVSDK_NGX_Parameter_Output, nullptr) ||
        !Param<ID3D12Resource*>(params, NVSDK_NGX_Parameter_MotionVectors, nullptr)) {
      return;
    }
  }
  if (fi.id != NVSDK_NGX_Feature_SuperSampling && fi.id != NVSDK_NGX_Feature_RayReconstruction) return;

  ID3D12Resource* mv = Param<ID3D12Resource*>(params, NVSDK_NGX_Parameter_MotionVectors, nullptr);
  ID3D12Resource* dp = Param<ID3D12Resource*>(params, NVSDK_NGX_Parameter_Depth, nullptr);
  ID3D12Resource* out = Param<ID3D12Resource*>(params, NVSDK_NGX_Parameter_Output, nullptr);
  if (!mv || !out) return;

  ComPtr<ID3D12Device> dev;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
  if (!g_copier.Ensure(dev.Get())) return;

  const D3D12_RESOURCE_DESC od = out->GetDesc();
  const D3D12_RESOURCE_DESC md = mv->GetDesc();
  if ((md.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) return;
  const uint32_t out_w = static_cast<uint32_t>(od.Width), out_h = od.Height;
  if (out_w < kMinFrameDim || out_h < kMinFrameDim) return;
  const uint32_t rw = Param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, fi.render_w);
  const uint32_t rh = Param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, fi.render_h);
  const uint32_t mw = static_cast<uint32_t>(md.Width), mh = md.Height;
  const uint32_t mx = std::min<uint32_t>(Param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u), mw);
  const uint32_t my = std::min<uint32_t>(Param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u), mh);
  const uint32_t reg_w = fi.low_res_mv && rw ? rw : out_w;
  const uint32_t reg_h = fi.low_res_mv && rh ? rh : out_h;
  const uint32_t vw = std::min<uint32_t>(reg_w, mw - mx);
  const uint32_t vh = std::min<uint32_t>(reg_h, mh - my);
  if (vw == 0 || vh == 0) return;

  const DXGI_FORMAT mv_fmt = (md.Format == DXGI_FORMAT_R32G32_FLOAT || md.Format == DXGI_FORMAT_R32G32_TYPELESS)
                                 ? DXGI_FORMAT_R32G32_FLOAT
                                 : DXGI_FORMAT_R16G16_FLOAT;
  const uint64_t ser = ++g_serial;
  GuideSlot& slot = g_guides[ser % kGuideSlots];
  if (!slot.mv || slot.mv->GetDesc().Width != md.Width || slot.mv->GetDesc().Height != md.Height || slot.mv->GetDesc().Format != mv_fmt) {
    slot.mv = dx12::CreateTex2D(dev.Get(), mw, mh, mv_fmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN Raw MV");
  } else {
    dx12::Transition(list, slot.mv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  if (!slot.mv) return;
  // Zero-barrier SRV->UAV copy on g_copier's matching device: never mutates game MV resource state.
  g_copier.Copy(list, mv, slot.mv.Get(), mw, mh, false);
  dx12::Transition(list, slot.mv.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

  slot.d_x = slot.d_y = slot.d_w = slot.d_h = 0;
  if (dp && (dp->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) {
    const D3D12_RESOURCE_DESC dd = dp->GetDesc();
    const uint32_t dw = static_cast<uint32_t>(dd.Width), dh = dd.Height;
    if (!slot.depth || slot.depth->GetDesc().Width != dd.Width || slot.depth->GetDesc().Height != dd.Height) {
      slot.depth = dx12::CreateTex2D(dev.Get(), dw, dh, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN Raw Depth");
    } else {
      dx12::Transition(list, slot.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (slot.depth) {
      g_copier.Copy(list, dp, slot.depth.Get(), dw, dh, true);
      const bool d_low = (rw > 0 && rw < out_w) || (dw < out_w * 9u / 10u);
      slot.d_x = std::min<uint32_t>(Param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u), dw);
      slot.d_y = std::min<uint32_t>(Param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u), dh);
      slot.d_w = std::min<uint32_t>(d_low && rw ? rw : out_w, dw - slot.d_x);
      slot.d_h = std::min<uint32_t>(d_low && rh ? rh : out_h, dh - slot.d_y);
      dx12::Transition(list, slot.depth.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
  }
  const float sx = Param<float>(params, NVSDK_NGX_Parameter_MV_Scale_X, 1.f);
  const float sy = Param<float>(params, NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
  slot.mv_x = mx; slot.mv_y = my; slot.mv_w = vw; slot.mv_h = vh;
  slot.mv_scale_x = sx == 0.f ? 1.f : sx;
  slot.mv_scale_y = sy == 0.f ? 1.f : sy;
  slot.out_w = out_w; slot.out_h = out_h;
  slot.depth_inverted = fi.depth_inverted;
  slot.reset = Param<int>(params, NVSDK_NGX_Parameter_Reset, 0) != 0;
  slot.low_res_mv = fi.low_res_mv || (vw < out_w * 9u / 10u);
  slot.jitter_x = Param<float>(params, NVSDK_NGX_Parameter_Jitter_Offset_X, 0.f);
  slot.jitter_y = Param<float>(params, NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.f);
  slot.serial = ser;
  slot.valid = true;
}

graph::GuideInput PickNewestGuideLocked(uint32_t w, uint32_t h) {
  const GuideSlot* best = nullptr;
  for (const auto& s : g_guides) {
    if (!s.valid || s.out_w != w || s.out_h != h || !s.mv) continue;
    if (!best || s.serial > best->serial) best = &s;
  }
  graph::GuideInput g;
  if (!best) return g;
  g.motion = best->mv.Get();
  g.mv_x = best->mv_x; g.mv_y = best->mv_y; g.mv_w = best->mv_w; g.mv_h = best->mv_h;
  g.mv_scale_x = best->mv_scale_x; g.mv_scale_y = best->mv_scale_y;
  if (best->depth && best->d_w > 0 && best->d_h > 0) {
    g.depth = best->depth.Get();
    g.d_x = best->d_x; g.d_y = best->d_y; g.d_w = best->d_w; g.d_h = best->d_h;
  }
  g.depth_inverted = best->depth_inverted;
  g.reset = best->reset;
  g.low_res_mv = best->low_res_mv;
  g.jitter_x = best->jitter_x;
  g.jitter_y = best->jitter_y;
  return g;
}

struct FgSwapGuard {
  NVSDK_NGX_Parameter* params = nullptr;
  ID3D12Resource* orig_hudless = nullptr;
  bool swapped_hudless = false;
  ~FgSwapGuard() {
    if (params && swapped_hudless) params->Set("DLSSG.HUDLess", orig_hudless);
  }
};

void BeforeEvaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* const_params, FgSwapGuard& guard) {
  const Settings s = GetSettings();
  if (!s.enabled || !list || !const_params) return;
  auto* params = const_cast<NVSDK_NGX_Parameter*>(const_params);
  ID3D12Resource* fg_back = Param<ID3D12Resource*>(params, "DLSSG.Backbuffer", nullptr);
  ID3D12Resource* fg_out = Param<ID3D12Resource*>(params, "DLSSG.OutputInterpolated", nullptr);
  if (!fg_back || !fg_out) return;
  ID3D12Resource* fg_hudless = Param<ID3D12Resource*>(params, "DLSSG.HUDLess", nullptr);
  const uint32_t mf_idx = Param<unsigned int>(params, "DLSSG.MultiFrameIndex", 1u);

  const D3D12_RESOURCE_DESC bd = fg_back->GetDesc();
  const bool hudless_match = fg_hudless && fg_hudless->GetDesc().Width == bd.Width &&
                             fg_hudless->GetDesc().Height == bd.Height &&
                             fg_hudless->GetDesc().Format == bd.Format;
  const bool direct_fg_uav = hudless_match && ((bd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
  ID3D12Resource* src_tex = hudless_match ? fg_hudless : fg_back;
  const D3D12_RESOURCE_DESC sd = src_tex->GetDesc();
  if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sd.SampleDesc.Count != 1) return;
  const uint32_t w = static_cast<uint32_t>(sd.Width), h = sd.Height;
  if (w < kMinFrameDim || h < kMinFrameDim || !dx12::IsCopyableFormat(sd.Format)) return;

  std::scoped_lock lock(g_mutex);
  if (mf_idx > 1u) {
    if (g_fg_target && g_fg_ready.load(std::memory_order_acquire) && g_fg_w == w && g_fg_h == h && g_fg_fmt == sd.Format) {
      g_fg_last_tick_ms.store(GetTickCount64(), std::memory_order_release);
      if (hudless_match) {
        guard.params = params;
        guard.orig_hudless = fg_hudless;
        params->Set("DLSSG.HUDLess", g_fg_target.Get());
        guard.swapped_hudless = true;
      }
    }
    return;
  }

  ComPtr<ID3D12Device> dev;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
  if (!graph::MatchesDevice(dev.Get()) && !graph::Init(dev.Get())) {
    if (!g_fg_bypass_logged.exchange(true, std::memory_order_relaxed)) {
      log::Warn("Before-FG bypassed safely: device wrapper mismatch");
    }
    return;
  }
  if (!graph::MatchesDevice(dev.Get())) {
    if (!g_fg_bypass_logged.exchange(true, std::memory_order_relaxed)) {
      log::Warn("Before-FG bypassed safely: graph bound to different device wrapper");
    }
    return;
  }
  if (!EnsureFgTarget(dev.Get(), w, h, sd.Format)) return;

  graph::GuideInput gi = PickNewestGuideLocked(w, h);
  if (!gi.motion) {
    gi.motion = Param<ID3D12Resource*>(params, "DLSSG.MVecs", nullptr);
    if (gi.motion) {
      const auto md = gi.motion->GetDesc();
      gi.mv_w = Param<unsigned int>(params, "DLSSG.MVecsSubrectWidth", static_cast<uint32_t>(md.Width));
      gi.mv_h = Param<unsigned int>(params, "DLSSG.MVecsSubrectHeight", md.Height);
      gi.mv_x = Param<unsigned int>(params, "DLSSG.MVecsSubrectBaseX", 0u);
      gi.mv_y = Param<unsigned int>(params, "DLSSG.MVecsSubrectBaseY", 0u);
      const float sx = Param<float>(params, "DLSSG.MVecsScaleX", 1.f);
      const float sy = Param<float>(params, "DLSSG.MVecsScaleY", 1.f);
      gi.mv_scale_x = sx == 0.f ? 1.f : sx;
      gi.mv_scale_y = sy == 0.f ? 1.f : sy;
      gi.low_res_mv = gi.mv_w < w * 9u / 10u;
    }
    gi.depth = Param<ID3D12Resource*>(params, "DLSSG.Depth", nullptr);
    if (gi.depth) {
      const auto dd = gi.depth->GetDesc();
      const uint32_t dw = static_cast<uint32_t>(dd.Width), dh = dd.Height;
      gi.d_x = std::min<uint32_t>(Param<unsigned int>(params, "DLSSG.DepthSubrectBaseX", 0u), dw);
      gi.d_y = std::min<uint32_t>(Param<unsigned int>(params, "DLSSG.DepthSubrectBaseY", 0u), dh);
      gi.d_w = std::min<uint32_t>(Param<unsigned int>(params, "DLSSG.DepthSubrectWidth", dw), dw - gi.d_x);
      gi.d_h = std::min<uint32_t>(Param<unsigned int>(params, "DLSSG.DepthSubrectHeight", dh), dh - gi.d_y);
    }
    gi.depth_inverted = Param<unsigned int>(params, "DLSSG.DepthInverted", 0u) != 0u;
    gi.reset = Param<unsigned int>(params, "DLSSG.Reset", 0u) != 0u;
  }

  // Per dlssfg.rs:4446 & :4476, both DLSSG.Backbuffer (pictures.kept) and DLSSG.HUDLess
  // are already in NON_PIXEL_SHADER_RESOURCE during DLSSG evaluate.
  if (direct_fg_uav) {
    // Case A (zero-copy): u0 = g_fg_target (clean HUD-less NR for DLSSG.HUDLess),
    // u1 = fg_back (scene-only NR, leaving crisp original HUD pixels untouched in place).
    dx12::Transition(list, g_fg_target.Get(), g_fg_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_fg_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const bool ran = graph::Execute(list, dev.Get(), fg_hudless, g_fg_target.Get(), w, h, sd.Format, gi, fg_back, fg_back);
    dx12::Transition(list, g_fg_target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_GENERIC_READ);
    g_fg_state = D3D12_RESOURCE_STATE_GENERIC_READ;
    if (!ran) return;
    g_route = "Before-FG (Direct Dual-UAV + Crisp HUD)";
  } else if (hudless_match) {
    // Case B (generic game without UAV backbuffer): copy fg_back to g_fg_hud_back, run dual-UAV, copy back.
    if (!EnsureFgHudBack(dev.Get(), w, h, sd.Format)) return;
    dx12::Transition(list, fg_back, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    dx12::Transition(list, g_fg_hud_back.Get(), g_fg_hud_state, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(g_fg_hud_back.Get(), fg_back);
    dx12::Transition(list, fg_back, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx12::Transition(list, g_fg_hud_back.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_fg_hud_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    dx12::Transition(list, g_fg_target.Get(), g_fg_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_fg_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const bool ran = graph::Execute(list, dev.Get(), fg_hudless, g_fg_target.Get(), w, h, sd.Format, gi, fg_back, g_fg_hud_back.Get());
    if (!ran) {
      dx12::Transition(list, g_fg_hud_back.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
      g_fg_hud_state = D3D12_RESOURCE_STATE_COPY_DEST;
      dx12::Transition(list, g_fg_target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_GENERIC_READ);
      g_fg_state = D3D12_RESOURCE_STATE_GENERIC_READ;
      return;
    }
    dx12::Transition(list, g_fg_hud_back.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    dx12::Transition(list, fg_back, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(fg_back, g_fg_hud_back.Get());
    dx12::Transition(list, fg_back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx12::Transition(list, g_fg_hud_back.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    g_fg_hud_state = D3D12_RESOURCE_STATE_COPY_DEST;
    dx12::Transition(list, g_fg_target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_GENERIC_READ);
    g_fg_state = D3D12_RESOURCE_STATE_GENERIC_READ;
    g_route = "Before-FG (HUD-Preserving Copy)";
  } else {
    // Case C (no HUDLess texture provided): single-target in-place backbuffer.
    dx12::Transition(list, g_fg_target.Get(), g_fg_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_fg_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const bool ran = graph::Execute(list, dev.Get(), src_tex, g_fg_target.Get(), w, h, sd.Format, gi);
    if (!ran) {
      dx12::Transition(list, g_fg_target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_GENERIC_READ);
      g_fg_state = D3D12_RESOURCE_STATE_GENERIC_READ;
      return;
    }
    dx12::Transition(list, g_fg_target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    dx12::Transition(list, fg_back, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(fg_back, g_fg_target.Get());
    dx12::Transition(list, fg_back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    dx12::Transition(list, g_fg_target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_GENERIC_READ);
    g_fg_state = D3D12_RESOURCE_STATE_GENERIC_READ;
    g_route = "Before-FG (In-Place Backbuffer)";
  }

  g_fg_ready.store(true, std::memory_order_release);
  g_fg_last_tick_ms.store(GetTickCount64(), std::memory_order_release);
  if (!g_fg_logged.exchange(true, std::memory_order_relaxed)) {
    log::Infof("active route: {} ({}x{}, fmt={})", g_route, w, h, static_cast<int>(sd.Format));
  }
  if (hudless_match) {
    guard.params = params;
    guard.orig_hudless = fg_hudless;
    params->Set("DLSSG.HUDLess", g_fg_target.Get());
    guard.swapped_hudless = true;
  }
}

NVSDK_NGX_Result NVSDK_CONV HookCreate(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature id, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) {
  const NVSDK_NGX_Result r = g_real_create(list, id, params, out);
  if (NVSDK_NGX_SUCCEED(r) && out && *out && params) {
    std::scoped_lock lock(g_mutex);
    FeatureInfo fi;
    fi.id = id;
    fi.render_w = Param<unsigned int>(params, NVSDK_NGX_Parameter_Width, 0u);
    fi.render_h = Param<unsigned int>(params, NVSDK_NGX_Parameter_Height, 0u);
    const int flags = Param<int>(params, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, 0);
    fi.low_res_mv = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
    fi.depth_inverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
    g_features[*out] = fi;
  }
  return r;
}

NVSDK_NGX_Result NVSDK_CONV HookEval(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* h, const NVSDK_NGX_Parameter* p, PFN_NVSDK_NGX_ProgressCallback cb) {
  FgSwapGuard guard;
  BeforeEvaluate(list, p, guard);
  const NVSDK_NGX_Result r = g_real_eval(list, h, p, cb);
  if (NVSDK_NGX_SUCCEED(r)) {
    std::scoped_lock lock(g_mutex);
    CaptureGuides(list, h, p);
  }
  return r;
}

NVSDK_NGX_Result NVSDK_CONV HookEvalC(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* h, const NVSDK_NGX_Parameter* p, PFN_NVSDK_NGX_ProgressCallback_C cb) {
  FgSwapGuard guard;
  BeforeEvaluate(list, p, guard);
  const NVSDK_NGX_Result r = g_real_eval_c(list, h, p, cb);
  if (NVSDK_NGX_SUCCEED(r)) {
    std::scoped_lock lock(g_mutex);
    CaptureGuides(list, h, p);
  }
  return r;
}

NVSDK_NGX_Result NVSDK_CONV HookRelease(NVSDK_NGX_Handle* h) {
  {
    std::scoped_lock lock(g_mutex);
    g_features.erase(h);
  }
  return g_real_release(h);
}

void TryInstallNgx() {
  if (g_installed.load(std::memory_order_acquire)) return;
  HMODULE mod = GetModuleHandleW(L"_nvngx.dll");
  if (!mod) return;
  MH_Initialize();
  void* c = reinterpret_cast<void*>(GetProcAddress(mod, "NVSDK_NGX_D3D12_CreateFeature"));
  void* e = reinterpret_cast<void*>(GetProcAddress(mod, "NVSDK_NGX_D3D12_EvaluateFeature"));
  void* ec = reinterpret_cast<void*>(GetProcAddress(mod, "NVSDK_NGX_D3D12_EvaluateFeature_C"));
  void* r = reinterpret_cast<void*>(GetProcAddress(mod, "NVSDK_NGX_D3D12_ReleaseFeature"));
  if (!c || !e || !r) return;
  if (MH_CreateHook(c, reinterpret_cast<void*>(&HookCreate), reinterpret_cast<void**>(&g_real_create)) == MH_OK) MH_EnableHook(c);
  if (MH_CreateHook(e, reinterpret_cast<void*>(&HookEval), reinterpret_cast<void**>(&g_real_eval)) == MH_OK) MH_EnableHook(e);
  if (ec && MH_CreateHook(ec, reinterpret_cast<void*>(&HookEvalC), reinterpret_cast<void**>(&g_real_eval_c)) == MH_OK) MH_EnableHook(ec);
  if (MH_CreateHook(r, reinterpret_cast<void*>(&HookRelease), reinterpret_cast<void**>(&g_real_release)) == MH_OK) MH_EnableHook(r);
  g_installed.store(true, std::memory_order_release);
  log::Info("NGX hooks installed (raw guide capture + Before-FG)");
}

HMODULE WINAPI HookLoadLib(LPCWSTR name, HANDLE file, DWORD flags) {
  HMODULE m = g_real_load(name, file, flags);
  if (m && g_active.load(std::memory_order_acquire) && !g_installed.load(std::memory_order_acquire)) TryInstallNgx();
  return m;
}

bool EnsurePresentList(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
  if (!g_pres_ring[0].alloc || !g_pres_list || !g_pres_fence || !g_pres_event || g_pres_dev != dev) {
    DrainPresentFenceLocked(1000);
    for (auto& s : g_pres_ring) { s.alloc.Reset(); s.fence_val = 0; }
    g_pres_list.Reset(); g_pres_fence.Reset();
    g_pres_src.Reset(); g_pres_dst.Reset();
    g_pres_val = 0; g_pres_idx = 0;
    if (!g_pres_event) g_pres_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_pres_event) return false;
    for (auto& s : g_pres_ring) {
      if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc)))) return false;
    }
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_pres_ring[0].alloc.Get(), nullptr, IID_PPV_ARGS(&g_pres_list)))) return false;
    g_pres_list->Close();
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pres_fence)))) return false;
    g_pres_dev = dev;
  }
  if (!g_pres_src || !g_pres_dst || g_pres_w != w || g_pres_h != h || g_pres_fmt != fmt) {
    DrainPresentFenceLocked(1000);
    g_pres_src = dx12::CreateTex2D(dev, w, h, fmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, L"QCN Pres Src");
    g_pres_dst = dx12::CreateTex2D(dev, w, h, fmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN Pres Dst");
    g_pres_w = w; g_pres_h = h; g_pres_fmt = fmt;
  }
  return g_pres_src && g_pres_dst;
}

}  // namespace

void Install() {
  g_active.store(true, std::memory_order_release);
  TryInstallNgx();
  HMODULE kb = GetModuleHandleW(L"KernelBase.dll");
  if (kb) {
    void* fn = reinterpret_cast<void*>(GetProcAddress(kb, "LoadLibraryExW"));
    if (fn && MH_CreateHook(fn, reinterpret_cast<void*>(&HookLoadLib), reinterpret_cast<void**>(&g_real_load)) == MH_OK) {
      MH_EnableHook(fn);
    }
  }
}

void Remove() {
  g_active.store(false, std::memory_order_release);
  MH_DisableHook(MH_ALL_HOOKS);
}

void OnDestroyDevice(ID3D12Device* native_device) {
  std::scoped_lock lock(g_mutex);
  // Ignore teardown of unrelated temporary/probe devices (e.g. 64x64 capability probes).
  if (g_pres_dev && native_device && !dx12::VerifySameUnderlying(native_device, g_pres_dev)) return;
  DrainPresentFenceLocked(1000);
  g_fg_target.Reset();
  g_fg_hud_back.Reset();
  g_fg_hud_state = D3D12_RESOURCE_STATE_COMMON;
  g_fg_hud_w = g_fg_hud_h = 0;
  g_fg_hud_fmt = DXGI_FORMAT_UNKNOWN;
  g_fg_state = D3D12_RESOURCE_STATE_COMMON;
  g_fg_w = g_fg_h = 0;
  g_fg_fmt = DXGI_FORMAT_UNKNOWN;
  g_fg_ready.store(false, std::memory_order_release);
  g_fg_logged.store(false, std::memory_order_relaxed);
  g_fg_bypass_logged.store(false, std::memory_order_relaxed);
  g_proxy_logged.store(false, std::memory_order_relaxed);
  g_fg_last_tick_ms.store(0, std::memory_order_release);
  for (auto& s : g_pres_ring) { s.alloc.Reset(); s.fence_val = 0; }
  g_pres_list.Reset(); g_pres_fence.Reset(); g_pres_src.Reset(); g_pres_dst.Reset();
  if (g_pres_event) { CloseHandle(g_pres_event); g_pres_event = nullptr; }
  g_pres_val = 0; g_pres_idx = 0;
  g_pres_w = g_pres_h = 0; g_pres_fmt = DXGI_FORMAT_UNKNOWN;
  g_pres_dev = nullptr;
  for (auto& g : g_guides) { g.mv.Reset(); g.depth.Reset(); g.valid = false; }
  g_copier.Reset();
  dx12::InvalidateProxyCache();
  graph::Shutdown(native_device);
  ngx::ResetDevice(native_device);
}

void OnPresent(const void* api_device, ID3D12Device* native_device,
               const void* api_queue, ID3D12CommandQueue* native_queue,
               ID3D12Resource* backbuffer) {
  if (!native_device || !native_queue || !backbuffer || !GetSettings().enabled) return;
  // Lock-free fast path while Before-FG owns the frame pipeline (zero VirtualQuery/QI/mutex stalls).
  const uint64_t last_fg = g_fg_last_tick_ms.load(std::memory_order_acquire);
  if (last_fg != 0 && (GetTickCount64() - last_fg) < 500ULL) return;

  const D3D12_RESOURCE_DESC bd = backbuffer->GetDesc();
  const uint32_t w = static_cast<uint32_t>(bd.Width), h = bd.Height;
  if (w < kMinFrameDim || h < kMinFrameDim || !dx12::IsCopyableFormat(bd.Format)) return;

  const dx12::ProxyPair proxy = dx12::ResolveReShadeProxy(api_device, native_device, api_queue, native_queue);
  std::scoped_lock lock(g_mutex);
  if (!g_proxy_logged.exchange(true, std::memory_order_relaxed)) {
    log::Infof("present device resolved: {} (wrapped={}, queue_wrapped={})",
               log::Ptr(proxy.device), proxy.device_wrapped ? "yes" : "no", proxy.queue_wrapped ? "yes" : "no");
  }
  if (g_pres_dev && !dx12::VerifySameUnderlying(proxy.device, g_pres_dev)) return;

  if (!graph::Init(proxy.device)) return;
  if (!EnsurePresentList(proxy.device, w, h, bd.Format)) return;

  PresSlot& slot = g_pres_ring[g_pres_idx % kPresRing];
  if (slot.fence_val != 0 && g_pres_fence->GetCompletedValue() < slot.fence_val) {
    if (SUCCEEDED(g_pres_fence->SetEventOnCompletion(slot.fence_val, g_pres_event))) {
      WaitForSingleObject(g_pres_event, 2000);
    }
  }
  if (FAILED(slot.alloc->Reset()) || FAILED(g_pres_list->Reset(slot.alloc.Get(), nullptr))) return;

  dx12::Transition(g_pres_list.Get(), backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g_pres_list->CopyResource(g_pres_src.Get(), backbuffer);
  dx12::Transition(g_pres_list.Get(), backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  dx12::Transition(g_pres_list.Get(), g_pres_src.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  const graph::GuideInput gi = PickNewestGuideLocked(w, h);
  const bool ran = graph::Execute(g_pres_list.Get(), proxy.device, g_pres_src.Get(), g_pres_dst.Get(), w, h, bd.Format, gi);
  dx12::Transition(g_pres_list.Get(), g_pres_src.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
  if (ran) {
    dx12::Transition(g_pres_list.Get(), g_pres_dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_pres_list->CopyResource(backbuffer, g_pres_dst.Get());
    dx12::Transition(g_pres_list.Get(), g_pres_dst.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_route = proxy.device_wrapped ? "Present (Proxy)" : "Present (Fallback)";
  }
  dx12::Transition(g_pres_list.Get(), backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);

  if (FAILED(g_pres_list->Close())) return;
  ID3D12CommandList* lists[] = {g_pres_list.Get()};
  proxy.queue->ExecuteCommandLists(1, lists);
  if (SUCCEEDED(proxy.queue->Signal(g_pres_fence.Get(), ++g_pres_val))) {
    slot.fence_val = g_pres_val;
  }
  ++g_pres_idx;
}

std::string ActiveRoute() {
  std::scoped_lock lock(g_mutex);
  return g_route;
}

}  // namespace qcn::hooks
