#include "graph.hpp"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#include "dx12_util.hpp"
#include "log.hpp"
#include "ngx_nr.hpp"
#include "qcn_dxil.h"
#include "settings.hpp"

using Microsoft::WRL::ComPtr;

namespace qcn::graph {
namespace {

struct alignas(4) Constants {
  uint32_t srcW, srcH, dstW, dstH;
  uint32_t mvW, mvH, encoding, flags;
  float gain, damp, rimGain, edgeGuard;
  float lowLight, keepColour, sharp, bright;
  float contrast, sat, warm, sigmaRgb;
  float sigmaXy, rimSigmaR;
  int32_t rimRadius, rimStep;
  float mvScaleX, mvScaleY;
  uint32_t mvBaseX, mvBaseY;
  uint32_t pad0, pad1, pad2, pad3;
};
static_assert(sizeof(Constants) == 128, "QcnCB must be exactly 32 dwords");

struct FeatureSlot {
  NVSDK_NGX_Handle* handle = nullptr;
  NVSDK_NGX_Parameter* params = nullptr;
  uint32_t w = 0, h = 0;
  int network = 0;
};

struct State {
  ID3D12Device* device = nullptr;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> pso_encode, pso_shrink, pso_resolve, pso_rim_blur, pso_rim_fix, pso_compose, pso_copy_guide;
  dx12::DescriptorRing desc;
  dx12::ResourceGraveyard graveyard;

  uint32_t w = 0, h = 0;
  uint32_t rim_w = 0, rim_h_dim = 0;
  std::array<ComPtr<ID3D12Resource>, 3> full;     // w0 (encoded), w1 (cur), w2 (spare)
  ComPtr<ID3D12Resource> rim_h, rim_v, delta;     // FP16 rim blur & clean delta
  std::array<ComPtr<ID3D12Resource>, 2> low_in, low_out;
  std::array<uint32_t, 2> low_w{}, low_h{};
  std::array<FeatureSlot, 3> feat;
  std::vector<std::pair<uint32_t, FeatureSlot>> retired_features;

  bool logged_guides = false;
  GraphStatus status;
};

std::mutex g_mutex;
State g_state;

void ReleaseFeature(FeatureSlot& f) {
  if (f.handle) { ngx::ReleaseNrFeature(f.handle); f.handle = nullptr; }
  if (f.params) { ngx::DestroyParameters(f.params); f.params = nullptr; }
  f.w = f.h = 0;
  f.network = 0;
}

void RetireFeature(FeatureSlot& f) {
  if (f.handle || f.params) {
    g_state.retired_features.emplace_back(16u, f);
    f = {};
  }
}

void TickRetiredFeatures() {
  std::erase_if(g_state.retired_features, [](auto& entry) {
    if (entry.first == 0 || --entry.first == 0) {
      ReleaseFeature(entry.second);
      return true;
    }
    return false;
  });
}

bool MakePso(ID3D12Device* dev, const uint8_t* bytes, size_t size, ComPtr<ID3D12PipelineState>& out) {
  D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
  d.pRootSignature = g_state.root.Get();
  d.CS = {bytes, size};
  return SUCCEEDED(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&out)));
}

void CreateSrv(ID3D12Device* dev, D3D12_CPU_DESCRIPTOR_HANDLE dst, ID3D12Resource* res,
               DXGI_FORMAT null_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT) {
  D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
  d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  d.Texture2D.MipLevels = 1;
  d.Format = res ? dx12::TypedViewFormat(res->GetDesc().Format) : null_fmt;
  dev->CreateShaderResourceView(res, &d, dst);
}

void CreateUav(ID3D12Device* dev, D3D12_CPU_DESCRIPTOR_HANDLE dst, ID3D12Resource* res) {
  D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
  d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  d.Format = res ? dx12::TypedViewFormat(res->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
  dev->CreateUnorderedAccessView(res, nullptr, &d, dst);
}

void Dispatch(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso,
              const Constants& cb, ID3D12Resource* out0,
              ID3D12Resource* in0, ID3D12Resource* in1 = nullptr,
              ID3D12Resource* in2 = nullptr, ID3D12Resource* mv = nullptr) {
  ID3D12Device* dev = g_state.device;
  const uint32_t base = g_state.desc.AllocateBlock(5);
  CreateUav(dev, g_state.desc.Cpu(base + 0), out0);
  CreateSrv(dev, g_state.desc.Cpu(base + 1), in0);
  CreateSrv(dev, g_state.desc.Cpu(base + 2), in1);
  CreateSrv(dev, g_state.desc.Cpu(base + 3), in2);
  CreateSrv(dev, g_state.desc.Cpu(base + 4), mv, DXGI_FORMAT_R16G16_FLOAT);
  list->SetPipelineState(pso);
  list->SetComputeRoot32BitConstants(0, 32, &cb, 0);
  list->SetComputeRootDescriptorTable(1, g_state.desc.Gpu(base + 0));
  list->SetComputeRootDescriptorTable(2, g_state.desc.Gpu(base + 1));
  list->Dispatch((cb.dstW + 7u) / 8u, (cb.dstH + 7u) / 8u, 1u);
}

bool EnsureFullResources(ID3D12Device* dev, uint32_t w, uint32_t h) {
  if (g_state.w == w && g_state.h == h && g_state.full[0]) return true;
  for (auto& r : g_state.full) g_state.graveyard.Retire(std::move(r));
  g_state.graveyard.Retire(std::move(g_state.rim_h));
  g_state.graveyard.Retire(std::move(g_state.rim_v));
  g_state.graveyard.Retire(std::move(g_state.delta));
  const auto flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  constexpr DXGI_FORMAT kWork = DXGI_FORMAT_R16G16B16A16_FLOAT;
  const uint32_t rw = std::max(1u, (w + 1u) / 2u);
  const uint32_t rh = std::max(1u, (h + 1u) / 2u);
  g_state.full[0] = dx12::CreateTex2D(dev, w, h, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN W0");
  g_state.full[1] = dx12::CreateTex2D(dev, w, h, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN W1");
  g_state.full[2] = dx12::CreateTex2D(dev, w, h, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN W2");
  g_state.rim_h   = dx12::CreateTex2D(dev, rw, rh, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN RimH");
  g_state.rim_v   = dx12::CreateTex2D(dev, rw, rh, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN RimV");
  g_state.delta   = dx12::CreateTex2D(dev, w, h, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN Delta");
  g_state.w = w;
  g_state.h = h;
  g_state.rim_w = rw;
  g_state.rim_h_dim = rh;
  return g_state.full[0] && g_state.full[1] && g_state.full[2] && g_state.rim_h && g_state.rim_v && g_state.delta;
}

bool EnsureLowResources(ID3D12Device* dev, uint32_t idx, uint32_t w, uint32_t h) {
  if (g_state.low_w[idx] == w && g_state.low_h[idx] == h && g_state.low_in[idx] && g_state.low_out[idx]) return true;
  g_state.graveyard.Retire(std::move(g_state.low_in[idx]));
  g_state.graveyard.Retire(std::move(g_state.low_out[idx]));
  const auto flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  g_state.low_in[idx]  = dx12::CreateTex2D(dev, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN LowIn");
  g_state.low_out[idx] = dx12::CreateTex2D(dev, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN LowOut");
  g_state.low_w[idx] = w;
  g_state.low_h[idx] = h;
  return g_state.low_in[idx] && g_state.low_out[idx];
}

bool EnsureFeature(ID3D12GraphicsCommandList* list, int pass, uint32_t w, uint32_t h, int network) {
  FeatureSlot& f = g_state.feat[pass];
  if (f.handle && f.w == w && f.h == h && f.network == network) return true;
  RetireFeature(f);
  f.params = ngx::AllocateParameters();
  if (!f.params) return false;
  f.params->Set(ngx::keys::NGX_WIDTH, w);
  f.params->Set(ngx::keys::NGX_HEIGHT, h);
  f.params->Set(ngx::keys::NGX_OUT_WIDTH, w);
  f.params->Set(ngx::keys::NGX_OUT_HEIGHT, h);
  f.params->Set(ngx::keys::WIDTH, w);
  f.params->Set(ngx::keys::HEIGHT, h);
  f.params->Set(ngx::keys::PRESET, static_cast<unsigned int>(std::clamp(network, 1, 2)));
  f.params->Set(ngx::keys::PERF_QUALITY, 2);
  f.params->Set(ngx::keys::CREATION_NODE_MASK, 1u);
  f.params->Set(ngx::keys::VISIBILITY_NODE_MASK, 1u);
  const NVSDK_NGX_Result r = ngx::CreateNrFeature(list, f.params, &f.handle);
  if (NVSDK_NGX_FAILED(r) || !f.handle) {
    log::Errorf("NR feature create failed pass={} ({}x{}, preset={}, res={:#x})", pass + 1, w, h, network, static_cast<uint32_t>(r));
    ReleaseFeature(f);
    return false;
  }
  f.w = w; f.h = h; f.network = network;
  log::Infof("NR feature ready pass={} ({}x{}, preset={})", pass + 1, w, h, network);
  return true;
}

bool RunNrPass(ID3D12GraphicsCommandList* list, int pass, ID3D12Resource* in_res, ID3D12Resource* out_res,
               uint32_t w, uint32_t h, const PassConfig& cfg, const Settings& s, const GuideInput& guides, bool reset) {
  if (!EnsureFeature(list, pass, w, h, cfg.network)) return false;
  FeatureSlot& f = g_state.feat[pass];
  f.params->Set(ngx::keys::COLOR, in_res);
  f.params->Set(ngx::keys::COLOR_X, 0u); f.params->Set(ngx::keys::COLOR_Y, 0u);
  f.params->Set(ngx::keys::COLOR_W, w);  f.params->Set(ngx::keys::COLOR_H, h);
  f.params->Set(ngx::keys::OUTPUT, out_res);
  f.params->Set(ngx::keys::OUTPUT_X, 0u); f.params->Set(ngx::keys::OUTPUT_Y, 0u);
  f.params->Set(ngx::keys::OUTPUT_W, w);  f.params->Set(ngx::keys::OUTPUT_H, h);
  // Direct raw game guides (zero resampling, exact subrects & raw game scale).
  f.params->Set(ngx::keys::MVEC, guides.motion);
  f.params->Set(ngx::keys::MVEC_X, guides.motion ? guides.mv_x : 0u);
  f.params->Set(ngx::keys::MVEC_Y, guides.motion ? guides.mv_y : 0u);
  f.params->Set(ngx::keys::MVEC_W, guides.motion ? guides.mv_w : 0u);
  f.params->Set(ngx::keys::MVEC_H, guides.motion ? guides.mv_h : 0u);
  f.params->Set(ngx::keys::MVEC_SCALE_X, guides.mv_scale_x);
  f.params->Set(ngx::keys::MVEC_SCALE_Y, guides.mv_scale_y);
  f.params->Set(ngx::keys::DEPTH, guides.depth);
  f.params->Set(ngx::keys::DEPTH_X, guides.depth ? guides.d_x : 0u);
  f.params->Set(ngx::keys::DEPTH_Y, guides.depth ? guides.d_y : 0u);
  f.params->Set(ngx::keys::DEPTH_W, guides.depth ? guides.d_w : 0u);
  f.params->Set(ngx::keys::DEPTH_H, guides.depth ? guides.d_h : 0u);
  f.params->Set(ngx::keys::DEPTH_INVERTED, guides.depth_inverted ? 1 : 0);
  f.params->Set(ngx::keys::INTENSITY, std::clamp(s.intensity, 0.f, 1.f));
  f.params->Set(ngx::keys::LOCAL_TONE, pass == 0 ? std::clamp(s.local_tone, 0.f, 2.f) : 0.f);
  f.params->Set(ngx::keys::LOCAL_STRUCTURE, std::clamp(s.local_structure, 0.f, 2.f));
  f.params->Set(ngx::keys::SKIN_STRUCTURE, std::clamp(s.skin_structure, 0.f, 2.f));
  f.params->Set(ngx::keys::STYLE, static_cast<unsigned int>(std::clamp(cfg.style, 0, 2)));
  f.params->Set(ngx::keys::RESET, reset ? 1 : 0);
  f.params->Set(ngx::keys::ENABLED, 1);
  f.params->Set(ngx::keys::USE_AUTO_MASK, 1);
  f.params->Set(ngx::keys::UI_CORRECTION, 1);
  f.params->Set(ngx::keys::NGX_JITTER_X, guides.jitter_x);
  f.params->Set(ngx::keys::NGX_JITTER_Y, guides.jitter_y);
  f.params->Set(ngx::keys::JITTER_X, guides.jitter_x);
  f.params->Set(ngx::keys::JITTER_Y, guides.jitter_y);

  dx12::Transition(list, in_res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  const NVSDK_NGX_Result r = ngx::EvaluateNrFeature(list, f.handle, f.params);
  dx12::Transition(list, in_res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  dx12::UavBarrier(list, out_res);
  if (NVSDK_NGX_FAILED(r)) {
    log::Errorf("NR evaluate failed pass={} ({:#x})", pass + 1, static_cast<uint32_t>(r));
    return false;
  }
  return true;
}

}  // namespace

bool Init(ID3D12Device* device) {
  std::scoped_lock lock(g_mutex);
  if (!device) return false;
  if (g_state.device) return device == g_state.device && g_state.root != nullptr;
  if (!ngx::EnsureLoadedAndBound(device)) return false;

  if (FAILED(device->CreateRootSignature(0, QCN_ENCODE, sizeof(QCN_ENCODE), IID_PPV_ARGS(&g_state.root)))) {
    log::Error("failed to create root signature from QCN_ENCODE");
    return false;
  }
  const bool ok =
      MakePso(device, QCN_ENCODE, sizeof(QCN_ENCODE), g_state.pso_encode) &&
      MakePso(device, QCN_SHRINK, sizeof(QCN_SHRINK), g_state.pso_shrink) &&
      MakePso(device, QCN_HOSTRESOLVE, sizeof(QCN_HOSTRESOLVE), g_state.pso_resolve) &&
      MakePso(device, QCN_RIMBLUR, sizeof(QCN_RIMBLUR), g_state.pso_rim_blur) &&
      MakePso(device, QCN_RIMFIX, sizeof(QCN_RIMFIX), g_state.pso_rim_fix) &&
      MakePso(device, QCN_COMPOSEFINISH, sizeof(QCN_COMPOSEFINISH), g_state.pso_compose) &&
      MakePso(device, QCN_COPYGUIDE, sizeof(QCN_COPYGUIDE), g_state.pso_copy_guide) &&
      g_state.desc.Init(device, 2048);
  if (!ok) {
    log::Error("failed to initialize QuantumCore-Next PSOs or descriptor ring");
    return false;
  }
  g_state.device = device;
  g_state.logged_guides = false;
  log::Info("QuantumCore-Next GPU graph initialized");
  return true;
}

bool MatchesDevice(ID3D12Device* device) {
  std::scoped_lock lock(g_mutex);
  return g_state.device != nullptr && device == g_state.device;
}

void Shutdown(ID3D12Device* device) {
  std::scoped_lock lock(g_mutex);
  if (device && g_state.device && device != g_state.device && !dx12::VerifySameUnderlying(device, g_state.device)) return;
  for (auto& f : g_state.feat) ReleaseFeature(f);
  for (auto& entry : g_state.retired_features) ReleaseFeature(entry.second);
  g_state.retired_features.clear();
  for (auto& r : g_state.full) r.Reset();
  g_state.rim_h.Reset(); g_state.rim_v.Reset(); g_state.delta.Reset();
  for (auto& r : g_state.low_in) r.Reset();
  for (auto& r : g_state.low_out) r.Reset();
  g_state.graveyard.Clear();
  g_state.desc.Reset();
  g_state.pso_encode.Reset(); g_state.pso_shrink.Reset(); g_state.pso_resolve.Reset();
  g_state.pso_rim_blur.Reset(); g_state.pso_rim_fix.Reset(); g_state.pso_compose.Reset();
  g_state.pso_copy_guide.Reset();
  g_state.root.Reset();
  g_state.w = g_state.h = 0;
  g_state.low_w = {}; g_state.low_h = {};
  g_state.device = nullptr;
  g_state.logged_guides = false;
  g_state.status = {};
}

bool CopyGuide(ID3D12GraphicsCommandList* list, ID3D12Device* device,
               ID3D12Resource* src_srv, ID3D12Resource* dst_uav,
               uint32_t w, uint32_t h, bool is_depth) {
  if (!list || !device || !src_srv || !dst_uav || w == 0 || h == 0) return false;
  std::scoped_lock lock(g_mutex);
  if (!g_state.root || !g_state.pso_copy_guide || device != g_state.device) return false;
  Constants cb = {};
  cb.srcW = w; cb.srcH = h;
  cb.dstW = w; cb.dstH = h;
  cb.flags = is_depth ? 1u : 0u;
  ID3D12DescriptorHeap* heaps[] = {g_state.desc.Heap()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(g_state.root.Get());
  Dispatch(list, g_state.pso_copy_guide.Get(), cb, dst_uav,
           is_depth ? src_srv : nullptr, nullptr, nullptr, is_depth ? nullptr : src_srv);
  return true;
}

bool Execute(ID3D12GraphicsCommandList* list, ID3D12Device* device,
             ID3D12Resource* input_srv, ID3D12Resource* output_uav,
             uint32_t w, uint32_t h, DXGI_FORMAT fmt, const GuideInput& guides) {
  if (!list || !device || !input_srv || !output_uav || w < 256 || h < 256) return false;
  const Settings s = GetSettings();
  if (!s.enabled) return false;
  std::scoped_lock lock(g_mutex);
  if (!g_state.root || device != g_state.device || !EnsureFullResources(device, w, h)) return false;
  g_state.graveyard.Tick();
  TickRetiredFeatures();

  const bool is_sdr = !dx12::IsHdrFormat(fmt);
  Constants base = {};
  base.srcW = w; base.srcH = h;
  base.dstW = w; base.dstH = h;
  base.mvW = guides.motion ? guides.mv_w : 0u;
  base.mvH = guides.motion ? guides.mv_h : 0u;
  base.mvBaseX = guides.mv_x;
  base.mvBaseY = guides.mv_y;
  base.mvScaleX = guides.mv_scale_x;
  base.mvScaleY = guides.mv_scale_y;
  base.encoding = is_sdr ? 1u : 0u;
  base.flags = is_sdr ? 1u : 0u;
  base.gain = s.intensity > 1.f ? std::clamp(s.intensity, 1.f, 3.f) : 1.f;
  base.damp = 1.f;
  base.rimGain = std::clamp(s.rim_guard, 0.f, 1.f);
  base.edgeGuard = std::clamp(s.edge_guard, 0.f, 1.f);
  base.lowLight = std::clamp(s.low_light, 0.f, 1.f);
  base.keepColour = std::clamp(s.keep_colours, 0.f, 1.f);
  base.sharp = std::clamp(s.sharpness, 0.f, 1.f);
  base.bright = std::clamp(s.brightness, -1.f, 1.f);
  base.contrast = std::clamp(s.contrast, -1.f, 1.f);
  base.sat = std::clamp(s.saturation, -1.f, 1.f);
  base.warm = std::clamp(s.warmth, -1.f, 1.f);
  base.sigmaRgb = 0.015f;
  base.sigmaXy = 3.0f;
  base.rimSigmaR = 0.06f;
  base.rimRadius = 16;
  base.rimStep = 2;

  ID3D12DescriptorHeap* heaps[] = {g_state.desc.Heap()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(g_state.root.Get());

  // 1. Encode input -> W0
  Dispatch(list, g_state.pso_encode.Get(), base, g_state.full[0].Get(), input_srv);
  dx12::UavBarrier(list, g_state.full[0].Get());

  // 2. Pass 1 (always native)
  const int passes = std::clamp(s.passes, 1, 3);
  if (!RunNrPass(list, 0, g_state.full[0].Get(), g_state.full[1].Get(), w, h, s.pass[0], s, guides, guides.reset)) return false;
  ID3D12Resource* cur = g_state.full[1].Get();
  ID3D12Resource* spare = g_state.full[2].Get();

  g_state.status.pass_w[0] = w;
  g_state.status.pass_h[0] = h;

  // 3. Passes 2..N: Shrink -> NR -> HostResolve (OptiScaler 3x3 joint-bilateral residual + Pass Damping)
  for (int p = 1; p < passes; ++p) {
    const float sc = std::clamp(s.pass[p].scale, 0.50f, 1.00f);
    const uint32_t pw = std::max(64u, (static_cast<uint32_t>(std::lround(w * sc)) + 1u) & ~1u);
    const uint32_t ph = std::max(64u, (static_cast<uint32_t>(std::lround(h * sc)) + 1u) & ~1u);
    g_state.status.pass_w[p] = pw;
    g_state.status.pass_h[p] = ph;
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_state.root.Get());
    if (pw == w && ph == h) {
      if (!RunNrPass(list, p, cur, spare, w, h, s.pass[p], s, guides, guides.reset)) return false;
    } else {
      const uint32_t idx = static_cast<uint32_t>(p - 1);
      if (!EnsureLowResources(device, idx, pw, ph)) return false;
      Constants sh = base;
      sh.srcW = w; sh.srcH = h; sh.dstW = pw; sh.dstH = ph;
      dx12::Transition(list, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Dispatch(list, g_state.pso_shrink.Get(), sh, g_state.low_in[idx].Get(), cur);
      dx12::Transition(list, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      dx12::UavBarrier(list, g_state.low_in[idx].Get());
      if (!RunNrPass(list, p, g_state.low_in[idx].Get(), g_state.low_out[idx].Get(), pw, ph, s.pass[p], s, guides, guides.reset)) return false;
      list->SetDescriptorHeaps(1, heaps);
      list->SetComputeRootSignature(g_state.root.Get());
      Constants hr = base;
      hr.srcW = pw; hr.srcH = ph; hr.dstW = w; hr.dstH = h;
      hr.damp = std::clamp(s.pass[p].damp, 0.f, 1.5f);
      // OptiScaler Superior cubic scale-adaptive range sigma (0.015 @ 0.50x -> 0.008856 @ 0.90x -> 0.003 @ 1.00x).
      const float t = std::clamp((sc - 0.5f) / 0.5f, 0.f, 1.f);
      hr.sigmaRgb = 0.015f - 0.012f * (t * t * t);
      dx12::Transition(list, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      dx12::Transition(list, g_state.low_in[idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      dx12::Transition(list, g_state.low_out[idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Dispatch(list, g_state.pso_resolve.Get(), hr, spare, cur, g_state.low_in[idx].Get(), g_state.low_out[idx].Get());
      dx12::Transition(list, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      dx12::Transition(list, g_state.low_in[idx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      dx12::Transition(list, g_state.low_out[idx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      dx12::UavBarrier(list, spare);
    }
    std::swap(cur, spare);
  }

  // 4. RimBlur (H + V, Live Flow 18_0x6ec80) + RimFix (Live Flow 19_0x6f150) + ComposeFinish (04 + 21)
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(g_state.root.Get());
  dx12::Transition(list, g_state.full[0].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  dx12::Transition(list, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

  if (base.rimGain > 0.f) {
    // Half-res separable RimBlur (radius=8, step=1) preserves the exact 16px 4K footprint at 4x fewer pixels.
    Constants bh = base;
    bh.dstW = g_state.rim_w; bh.dstH = g_state.rim_h_dim;
    bh.rimRadius = 8; bh.rimStep = 1;
    bh.flags = (base.flags & 1u) | 2u;          // horiz, subMode (A-B)
    Dispatch(list, g_state.pso_rim_blur.Get(), bh, g_state.rim_h.Get(), g_state.full[0].Get(), cur, g_state.full[0].Get());
    dx12::Transition(list, g_state.rim_h.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Constants bv = base;
    bv.dstW = g_state.rim_w; bv.dstH = g_state.rim_h_dim;
    bv.rimRadius = 8; bv.rimStep = 1;
    bv.flags = (base.flags & 1u) | 4u;          // vert, copy mode
    Dispatch(list, g_state.pso_rim_blur.Get(), bv, g_state.rim_v.Get(), g_state.full[0].Get(), g_state.rim_h.Get());
    dx12::Transition(list, g_state.rim_h.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dx12::Transition(list, g_state.rim_v.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // Scale low-res MVs into output pixels for RimFix's motion-border detector (keep raw scale for nvngx_dlssnr.dll).
    Constants rf = base;
    const float rx = (guides.motion && guides.mv_w > 0 && guides.low_res_mv) ? (static_cast<float>(w) / static_cast<float>(guides.mv_w)) : 1.f;
    const float ry = (guides.motion && guides.mv_h > 0 && guides.low_res_mv) ? (static_cast<float>(h) / static_cast<float>(guides.mv_h)) : 1.f;
    rf.mvScaleX = guides.mv_scale_x * rx;
    rf.mvScaleY = guides.mv_scale_y * ry;
    Dispatch(list, g_state.pso_rim_fix.Get(), rf, g_state.delta.Get(), g_state.full[0].Get(), cur, g_state.rim_v.Get(), guides.motion);
    dx12::Transition(list, g_state.rim_v.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  } else {
    Dispatch(list, g_state.pso_rim_fix.Get(), base, g_state.delta.Get(), g_state.full[0].Get(), cur, nullptr, nullptr);
  }
  dx12::Transition(list, g_state.delta.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  Dispatch(list, g_state.pso_compose.Get(), base, output_uav, g_state.full[0].Get(), g_state.delta.Get());

  dx12::Transition(list, g_state.delta.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  dx12::Transition(list, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  dx12::Transition(list, g_state.full[0].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  if (guides.motion && !g_state.logged_guides) {
    g_state.logged_guides = true;
    log::Infof("raw guides: motion {}x{} subrect {},{} scale {:.4f},{:.4f}, depth {}x{} inverted={}",
               guides.mv_w, guides.mv_h, guides.mv_x, guides.mv_y, guides.mv_scale_x, guides.mv_scale_y,
               guides.d_w, guides.d_h, guides.depth_inverted ? "yes" : "no");
  }

  g_state.status.active = true;
  g_state.status.passes = passes;
  g_state.status.width = w;
  g_state.status.height = h;
  g_state.status.has_guides = guides.motion != nullptr;
  g_state.status.mv_w = guides.mv_w;
  g_state.status.mv_h = guides.mv_h;
  return true;
}

GraphStatus GetStatus() {
  std::scoped_lock lock(g_mutex);
  return g_state.status;
}

}  // namespace qcn::graph
