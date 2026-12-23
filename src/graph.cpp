#include "graph.hpp"

#include <DirectXPackedVector.h>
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
using DirectX::PackedVector::HALF;
using DirectX::PackedVector::XMConvertHalfToFloat;

namespace qcn::graph {
namespace {

constexpr float kLog2E = 1.4426950408889634f;
constexpr uint32_t kCalW = 64;
constexpr uint32_t kCalH = 36;
constexpr uint32_t kCalPitch = (kCalW * 8u + 255u) & ~255u;
constexpr uint32_t kCalRing = 4;
constexpr uint32_t kCalTargetFrames = 24;

struct alignas(4) Constants {
  uint32_t srcW, srcH, dstW, dstH;
  uint32_t mvW, mvH, encoding, flags;
  float gain, damp, rimGain, compare;
  float lowLight, keepColour, sharp, bright;
  float contrast, sat, warm, negInvSigRgb2;
  float negInvSigXy2, rimSigmaR;
  int32_t rimRadius, rimStep;
  float mvScaleX, mvScaleY;
  uint32_t mvBaseX, mvBaseY;
  float extra0, extra1, extra2, extra3;
};
static_assert(sizeof(Constants) == 128, "QcnCB must be exactly 32 dwords");

struct FeatureSlot {
  NVSDK_NGX_Handle* handle = nullptr;
  NVSDK_NGX_Parameter* params = nullptr;
  uint32_t w = 0, h = 0;
  int network = 0;
};

struct CalibState {
  bool active = false;
  uint32_t submitted = 0;
  uint32_t harvested = 0;
  std::vector<float> hues;
  std::vector<float> sats;
};

struct State {
  ID3D12Device* device = nullptr;
  bool typed_uav_additional = false;
  bool typed_uav_rgba8 = false;
  bool typed_uav_bgra8 = false;
  bool typed_uav_r10g10b10a2 = false;
  bool typed_uav_rgba16f = false;

  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> pso_encode, pso_shrink, pso_resolve, pso_rim_blur;
  ComPtr<ID3D12PipelineState> pso_skin_post, pso_compose, pso_copy_guide;
  dx12::DescriptorRing desc;
  dx12::ResourceGraveyard graveyard;

  uint32_t w = 0, h = 0;
  uint32_t rim_w = 0, rim_h_dim = 0;
  std::array<ComPtr<ID3D12Resource>, 3> full;
  ComPtr<ID3D12Resource> rim_h, rim_v;
  ComPtr<ID3D12Resource> cal_tex;
  std::array<ComPtr<ID3D12Resource>, kCalRing> cal_rb;
  std::array<ComPtr<ID3D12Resource>, 2> low_in, low_out;
  std::array<uint32_t, 2> low_w{}, low_h{};
  std::array<FeatureSlot, 3> feat;
  std::vector<std::pair<uint32_t, FeatureSlot>> retired_features;

  bool logged_guides = false;
  CalibState cal;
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

bool CheckFormatTypedUavLoad(ID3D12Device* dev, DXGI_FORMAT fmt) {
  D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
  fs.Format = fmt;
  if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)))) return false;
  return (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
}

bool SupportsTypedUavLoadFor(DXGI_FORMAT fmt) {
  const DXGI_FORMAT typed = dx12::TypedViewFormat(fmt);
  switch (typed) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return g_state.typed_uav_rgba8;
    case DXGI_FORMAT_B8G8R8A8_UNORM: return g_state.typed_uav_bgra8;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return g_state.typed_uav_r10g10b10a2;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return g_state.typed_uav_rgba16f;
    default: return false;
  }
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
              const Constants& cb, ID3D12Resource* out0, ID3D12Resource* out1,
              ID3D12Resource* in0, ID3D12Resource* in1 = nullptr,
              ID3D12Resource* in2 = nullptr, ID3D12Resource* in3 = nullptr,
              DXGI_FORMAT in3_null_fmt = DXGI_FORMAT_R16G16_FLOAT,
              uint32_t gx = 0, uint32_t gy = 0) {
  ID3D12Device* dev = g_state.device;
  const uint32_t base = g_state.desc.AllocateBlock(6);
  CreateUav(dev, g_state.desc.Cpu(base + 0), out0);
  CreateUav(dev, g_state.desc.Cpu(base + 1), out1);
  CreateSrv(dev, g_state.desc.Cpu(base + 2), in0);
  CreateSrv(dev, g_state.desc.Cpu(base + 3), in1);
  CreateSrv(dev, g_state.desc.Cpu(base + 4), in2);
  CreateSrv(dev, g_state.desc.Cpu(base + 5), in3, in3_null_fmt);
  list->SetPipelineState(pso);
  list->SetComputeRoot32BitConstants(0, 32, &cb, 0);
  list->SetComputeRootDescriptorTable(1, g_state.desc.Gpu(base + 0));
  list->SetComputeRootDescriptorTable(2, g_state.desc.Gpu(base + 2));
  const uint32_t dispX = gx ? gx : (cb.dstW + 7u) / 8u;
  const uint32_t dispY = gy ? gy : (cb.dstH + 7u) / 8u;
  list->Dispatch(dispX, dispY, 1u);
}

bool EnsureFullResources(ID3D12Device* dev, uint32_t w, uint32_t h) {
  if (g_state.w == w && g_state.h == h && g_state.full[0]) return true;
  for (auto& r : g_state.full) g_state.graveyard.Retire(std::move(r));
  g_state.graveyard.Retire(std::move(g_state.rim_h));
  g_state.graveyard.Retire(std::move(g_state.rim_v));
  const auto flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  constexpr DXGI_FORMAT kWork = DXGI_FORMAT_R16G16B16A16_FLOAT;
  const uint32_t rw = std::max(1u, (w + 3u) / 4u);
  const uint32_t rh = std::max(1u, (h + 3u) / 4u);
  g_state.full[0] = dx12::CreateTex2D(dev, w, h, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN W0");
  g_state.full[1] = dx12::CreateTex2D(dev, w, h, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN W1");
  g_state.full[2] = dx12::CreateTex2D(dev, w, h, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN W2");
  g_state.rim_h   = dx12::CreateTex2D(dev, rw, rh, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN RimH");
  g_state.rim_v   = dx12::CreateTex2D(dev, rw, rh, kWork, flags, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN RimV");
  g_state.w = w;
  g_state.h = h;
  g_state.rim_w = rw;
  g_state.rim_h_dim = rh;
  return g_state.full[0] && g_state.full[1] && g_state.full[2] && g_state.rim_h && g_state.rim_v;
}

bool EnsureCalibResources(ID3D12Device* dev) {
  if (g_state.cal_tex && g_state.cal_rb[0]) return true;
  g_state.cal_tex = dx12::CreateTex2D(dev, kCalW, kCalH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"QCN SkinCal");
  if (!g_state.cal_tex) return false;
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = static_cast<UINT64>(kCalPitch) * kCalH;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc = {1, 0};
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  for (uint32_t i = 0; i < kCalRing; ++i) {
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&g_state.cal_rb[i])))) {
      return false;
    }
  }
  return true;
}

void HarvestCalibSlot(uint32_t slot) {
  ID3D12Resource* rb = g_state.cal_rb[slot].Get();
  if (!rb) return;
  uint8_t* ptr = nullptr;
  D3D12_RANGE range = {0, static_cast<SIZE_T>(kCalPitch) * kCalH};
  if (FAILED(rb->Map(0, &range, reinterpret_cast<void**>(&ptr))) || !ptr) return;
  for (uint32_t y = 0; y < kCalH; ++y) {
    const auto* row = reinterpret_cast<const HALF*>(ptr + static_cast<size_t>(y) * kCalPitch);
    for (uint32_t x = 0; x < kCalW; ++x) {
      const float r = std::clamp(XMConvertHalfToFloat(row[x * 4u + 0u]), 0.f, 1.f);
      const float g = std::clamp(XMConvertHalfToFloat(row[x * 4u + 1u]), 0.f, 1.f);
      const float b = std::clamp(XMConvertHalfToFloat(row[x * 4u + 2u]), 0.f, 1.f);
      const float lum = 0.2126729f * r + 0.7151522f * g + 0.0721750f * b;
      if (lum < 0.06f || lum > 0.90f) continue;
      const float mx = std::max({r, g, b});
      const float mn = std::min({r, g, b});
      const float d = mx - mn;
      if (d < 1e-4f) continue;
      const float sat = d / std::max(mx, 1e-3f);
      if (sat < 0.08f || sat > 0.85f) continue;
      float h = (mx == r) ? (g - b) / d : (mx == g) ? 2.f + (b - r) / d : 4.f + (r - g) / d;
      h *= 60.f;
      if (h < 0.f) h += 360.f;
      const float signed_h = h > 180.f ? h - 360.f : h;
      if (signed_h >= -28.f && signed_h <= 62.f) {
        g_state.cal.hues.push_back(signed_h);
        g_state.cal.sats.push_back(sat);
      }
    }
  }
  D3D12_RANGE none = {0, 0};
  rb->Unmap(0, &none);
  ++g_state.cal.harvested;

  if (g_state.cal.harvested >= kCalTargetFrames) {
    Settings s = GetSettings();
    if (g_state.cal.hues.size() >= 64) {
      std::sort(g_state.cal.hues.begin(), g_state.cal.hues.end());
      std::sort(g_state.cal.sats.begin(), g_state.cal.sats.end());
      auto pct = [](const std::vector<float>& v, float p) {
        const size_t idx = std::min(v.size() - 1, static_cast<size_t>(std::lround(p * static_cast<float>(v.size() - 1))));
        return v[idx];
      };
      const float hlo = std::clamp(pct(g_state.cal.hues, 0.05f), -30.0f, 20.0f);
      const float hhi = std::clamp(pct(g_state.cal.hues, 0.95f), hlo + 10.0f, 70.0f);
      const float slo = std::clamp(pct(g_state.cal.sats, 0.05f), 0.05f, 0.35f);
      const float shi = std::clamp(pct(g_state.cal.sats, 0.95f), slo + 0.12f, 0.85f);
      s.skin_hue_lo = hlo;
      s.skin_hue_hi = hhi;
      s.skin_sat_lo = slo;
      s.skin_sat_hi = shi;
      s.skin_calibrated = true;
      log::Infof("skin calibrated: hue=[{:.1f}, {:.1f}] sat=[{:.2f}, {:.2f}] ({} samples)",
                 hlo, hhi, slo, shi, g_state.cal.hues.size());
    } else {
      log::Warn("skin calibration collected too few warm-skin samples; keeping previous bounds");
    }
    SetSettings(s);
    if (s.auto_save) SaveSettings();
    g_state.cal.active = false;
    g_state.cal.submitted = 0;
    g_state.cal.harvested = 0;
    g_state.cal.hues.clear();
    g_state.cal.sats.clear();
  }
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

static_assert(static_cast<uint32_t>(NVSDK_NGX_Result_Success) == 1u);
static_assert(static_cast<uint32_t>(NVSDK_NGX_Result_FAIL_InvalidParameter) == 0xBAD00005u);

NVSDK_NGX_Result NVSDK_CONV ComputeScalingRatioCallback(NVSDK_NGX_Parameter* params) {
  if (params == nullptr) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  params->Set(ngx::keys::SCALING_RATIO, 1.0f);
  return NVSDK_NGX_Result_Success;
}

bool EnsureFeature(ID3D12GraphicsCommandList* list, int pass, uint32_t w, uint32_t h, float scale, int network) {
  FeatureSlot& f = g_state.feat[pass];
  if (f.handle && f.w == w && f.h == h && f.network == network) return true;
  RetireFeature(f);
  f.params = ngx::AllocateParameters();
  if (!f.params) return false;
  const unsigned int preset = static_cast<unsigned int>(std::clamp(network, 1, 2));
  // Match RenoDX / work-qc-r8 create-time parameters (all 20 keys, exact Set overloads and order).
  f.params->Set(ngx::keys::CREATION_NODE_MASK, 1u);
  f.params->Set(ngx::keys::VISIBILITY_NODE_MASK, 1u);
  f.params->Set(ngx::keys::NGX_WIDTH, w);
  f.params->Set(ngx::keys::NGX_HEIGHT, h);
  f.params->Set(ngx::keys::NGX_OUT_WIDTH, w);
  f.params->Set(ngx::keys::NGX_OUT_HEIGHT, h);
  f.params->Set(ngx::keys::WIDTH, w);
  f.params->Set(ngx::keys::HEIGHT, h);
  f.params->Set(ngx::keys::INPUT_WIDTH, w);
  f.params->Set(ngx::keys::INPUT_HEIGHT, h);
  f.params->Set(ngx::keys::OUTPUT_WIDTH, w);
  f.params->Set(ngx::keys::OUTPUT_HEIGHT, h);
  f.params->Set(ngx::keys::OUTPUT_DOT_WIDTH, w);
  f.params->Set(ngx::keys::OUTPUT_DOT_HEIGHT, h);
  f.params->Set(ngx::keys::PRESET, preset);
  f.params->Set(ngx::keys::PERF_QUALITY, 0);
  f.params->Set(ngx::keys::SCALING_RATIO_CALLBACK, reinterpret_cast<void*>(&ComputeScalingRatioCallback));
  f.params->Set(ngx::keys::SCALING_RATIO, 1.f);
  f.params->Set(ngx::keys::SCALE, 1.f);
  f.params->Set(ngx::keys::UPSCALING, 0);
  const NVSDK_NGX_Result r = ngx::CreateNrFeature(list, f.params, &f.handle);
  if (NVSDK_NGX_FAILED(r) || !f.handle) {
    log::Errorf("NR feature create failed pass={} ({}x{}, scale={:.2f}, preset={}, res={:#x})",
                pass + 1, w, h, scale, preset, static_cast<uint32_t>(r));
    ReleaseFeature(f);
    return false;
  }
  f.w = w; f.h = h; f.network = network;
  log::Infof("NR feature ready pass={} ({}x{}, scale={:.2f}, preset={}, res={:#x})",
             pass + 1, w, h, scale, preset, static_cast<uint32_t>(r));
  return true;
}

bool RunNrPass(ID3D12GraphicsCommandList* list, int pass, ID3D12Resource* in_res, ID3D12Resource* out_res,
               uint32_t w, uint32_t h, float scale, const PassConfig& cfg, const Settings& s, const GuideInput& guides, bool reset) {
  if (!EnsureFeature(list, pass, w, h, scale, cfg.network)) return false;
  FeatureSlot& f = g_state.feat[pass];
  f.params->Set(ngx::keys::COLOR, in_res);
  f.params->Set(ngx::keys::COLOR_X, 0u); f.params->Set(ngx::keys::COLOR_Y, 0u);
  f.params->Set(ngx::keys::COLOR_W, w);  f.params->Set(ngx::keys::COLOR_H, h);
  f.params->Set(ngx::keys::OUTPUT, out_res);
  f.params->Set(ngx::keys::OUTPUT_X, 0u); f.params->Set(ngx::keys::OUTPUT_Y, 0u);
  f.params->Set(ngx::keys::OUTPUT_W, w);  f.params->Set(ngx::keys::OUTPUT_H, h);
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
  f.params->Set(ngx::keys::LOCAL_TONE, std::clamp(cfg.local_tone, 0.f, 2.f));
  f.params->Set(ngx::keys::LOCAL_STRUCTURE, std::clamp(s.local_structure, 0.f, 2.f));
  const float eff_skin = s.skin_structure_auto ? s.local_structure : s.skin_structure;
  f.params->Set(ngx::keys::SKIN_STRUCTURE, std::clamp(eff_skin, 0.f, 2.5f));
  const int native_style = (cfg.style == 3) ? 0 : std::clamp(cfg.style, 0, 2);
  f.params->Set(ngx::keys::STYLE, static_cast<unsigned int>(native_style));
  f.params->Set(ngx::keys::RESET, reset ? 1 : 0);
  f.params->Set(ngx::keys::ENABLED, 1);
  f.params->Set(ngx::keys::USE_AUTO_MASK, 1);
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

void RunQuarterRimBlur(ID3D12GraphicsCommandList* list, const Constants& base,
                       ID3D12Resource* guide_srv, ID3D12Resource* a_srv, ID3D12Resource* b_srv) {
  Constants bh = base;
  bh.dstW = g_state.rim_w; bh.dstH = g_state.rim_h_dim;
  bh.rimRadius = 4; bh.rimStep = 1;
  bh.flags = (base.flags & 1u) | 2u;
  Dispatch(list, g_state.pso_rim_blur.Get(), bh, g_state.rim_h.Get(), nullptr, guide_srv, a_srv, b_srv);
  dx12::Transition(list, g_state.rim_h.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  Constants bv = base;
  bv.dstW = g_state.rim_w; bv.dstH = g_state.rim_h_dim;
  bv.rimRadius = 4; bv.rimStep = 1;
  bv.flags = (base.flags & 1u) | 4u;
  Dispatch(list, g_state.pso_rim_blur.Get(), bv, g_state.rim_v.Get(), nullptr, guide_srv, g_state.rim_h.Get());
  dx12::Transition(list, g_state.rim_h.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  dx12::Transition(list, g_state.rim_v.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

}  // namespace

bool Init(ID3D12Device* device) {
  std::scoped_lock lock(g_mutex);
  if (!device) return false;
  if (g_state.device) return device == g_state.device && g_state.root != nullptr;
  if (!ngx::EnsureLoadedAndBound(device)) return false;

  D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
  if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)))) {
    g_state.typed_uav_additional = opts.TypedUAVLoadAdditionalFormats != FALSE;
  }
  if (g_state.typed_uav_additional) {
    g_state.typed_uav_rgba8 = CheckFormatTypedUavLoad(device, DXGI_FORMAT_R8G8B8A8_UNORM);
    g_state.typed_uav_bgra8 = CheckFormatTypedUavLoad(device, DXGI_FORMAT_B8G8R8A8_UNORM);
    g_state.typed_uav_r10g10b10a2 = CheckFormatTypedUavLoad(device, DXGI_FORMAT_R10G10B10A2_UNORM);
    g_state.typed_uav_rgba16f = CheckFormatTypedUavLoad(device, DXGI_FORMAT_R16G16B16A16_FLOAT);
  }

  if (FAILED(device->CreateRootSignature(0, QCN_ENCODE, sizeof(QCN_ENCODE), IID_PPV_ARGS(&g_state.root)))) {
    log::Error("failed to create root signature from QCN_ENCODE");
    return false;
  }
  const bool ok =
      MakePso(device, QCN_ENCODE, sizeof(QCN_ENCODE), g_state.pso_encode) &&
      MakePso(device, QCN_SHRINK, sizeof(QCN_SHRINK), g_state.pso_shrink) &&
      MakePso(device, QCN_HOSTRESOLVE, sizeof(QCN_HOSTRESOLVE), g_state.pso_resolve) &&
      MakePso(device, QCN_RIMBLUR, sizeof(QCN_RIMBLUR), g_state.pso_rim_blur) &&
      MakePso(device, QCN_SKINPOST, sizeof(QCN_SKINPOST), g_state.pso_skin_post) &&
      MakePso(device, QCN_COMPOSEFINISH, sizeof(QCN_COMPOSEFINISH), g_state.pso_compose) &&
      MakePso(device, QCN_COPYGUIDE, sizeof(QCN_COPYGUIDE), g_state.pso_copy_guide) &&
      g_state.desc.Init(device, 2048);
  if (!ok) {
    log::Error("failed to initialize QuantumCore-Next v0.4.0 PSOs or descriptor ring");
    return false;
  }
  g_state.device = device;
  g_state.logged_guides = false;
  log::Infof("QuantumCore-Next v0.4.0 GPU graph ready (7 kernels, direct SDR, TypedUAVLoad RGBA8={} BGRA8={} R10A2={} FP16={})",
             g_state.typed_uav_rgba8 ? 1 : 0, g_state.typed_uav_bgra8 ? 1 : 0,
             g_state.typed_uav_r10g10b10a2 ? 1 : 0, g_state.typed_uav_rgba16f ? 1 : 0);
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
  g_state.rim_h.Reset(); g_state.rim_v.Reset();
  g_state.cal_tex.Reset();
  for (auto& rb : g_state.cal_rb) rb.Reset();
  for (auto& r : g_state.low_in) r.Reset();
  for (auto& r : g_state.low_out) r.Reset();
  g_state.graveyard.Clear();
  g_state.desc.Reset();
  g_state.pso_encode.Reset(); g_state.pso_shrink.Reset(); g_state.pso_resolve.Reset();
  g_state.pso_rim_blur.Reset(); g_state.pso_skin_post.Reset();
  g_state.pso_compose.Reset(); g_state.pso_copy_guide.Reset();
  g_state.root.Reset();
  g_state.w = g_state.h = 0;
  g_state.rim_w = g_state.rim_h_dim = 0;
  g_state.low_w = {}; g_state.low_h = {};
  g_state.device = nullptr;
  g_state.logged_guides = false;
  g_state.cal = {};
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
  Dispatch(list, g_state.pso_copy_guide.Get(), cb, dst_uav, nullptr,
           is_depth ? src_srv : nullptr, nullptr, nullptr, is_depth ? nullptr : src_srv,
           DXGI_FORMAT_R16G16_FLOAT);
  return true;
}

bool Execute(ID3D12GraphicsCommandList* list, ID3D12Device* device,
             ID3D12Resource* input_srv, ID3D12Resource* output_uav,
             uint32_t w, uint32_t h, DXGI_FORMAT fmt, const GuideInput& guides,
             ID3D12Resource* hud_back_srv, ID3D12Resource* hud_back_uav) {
  if (!list || !device || !input_srv || !output_uav || w < 256 || h < 256) return false;
  const Settings s = GetSettings();
  if (!s.enabled) return false;
  std::scoped_lock lock(g_mutex);
  if (!g_state.root || device != g_state.device || !EnsureFullResources(device, w, h)) return false;
  g_state.graveyard.Tick();
  TickRetiredFeatures();

  const bool is_sdr = !dx12::IsHdrFormat(fmt);
  const bool dual_hud = (hud_back_srv != nullptr && hud_back_uav != nullptr);
  const bool hud_smooth = dual_hud && SupportsTypedUavLoadFor(hud_back_uav->GetDesc().Format);

  bool any_prism = false;
  float max_prism_tone = 0.0f;
  int active_passes = 0;
  for (int p = 0; p < 3; ++p) {
    const bool en = (p == 0) || s.pass[p].enabled;
    g_state.status.pass_enabled[p] = en;
    if (!en) {
      g_state.status.pass_w[p] = 0;
      g_state.status.pass_h[p] = 0;
      continue;
    }
    ++active_passes;
    if (s.pass[p].style == 3) {
      any_prism = true;
      max_prism_tone = std::max(max_prism_tone, std::clamp(s.pass[p].local_tone, 0.f, 1.f));
    }
  }
  const float prism_strength = any_prism ? std::clamp(0.75f + 0.25f * max_prism_tone, 0.75f, 1.0f) : 0.f;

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
  base.compare = s.compare_enabled ? std::clamp(s.compare_split, 0.05f, 0.95f) : 0.f;
  base.keepColour = std::clamp(s.keep_colours, 0.f, 1.f);
  base.sharp = std::clamp(s.sharpness, 0.f, 1.f);
  base.bright = std::clamp(s.brightness, -1.f, 1.f);
  base.contrast = std::clamp(s.contrast, -1.f, 1.f);
  base.sat = std::clamp(s.saturation, -1.f, 1.f);
  base.warm = std::clamp(s.warmth, -1.f, 1.f);
  const float default_sigma_xy = 3.0f;
  base.negInvSigXy2 = -0.5f * kLog2E / (default_sigma_xy * default_sigma_xy);
  base.rimSigmaR = 0.06f;
  base.rimRadius = 4;
  base.rimStep = 1;

  ID3D12DescriptorHeap* heaps[] = {g_state.desc.Heap()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(g_state.root.Get());

  // 1. Encode: direct SDR pass-through (NO COMPRESS on SDR!) + smooth deadzoned HUD weight in W0.a.
  Constants enc = base;
  enc.flags = (is_sdr ? 1u : 0u) | (dual_hud ? 8u : 0u);
  Dispatch(list, g_state.pso_encode.Get(), enc, g_state.full[0].Get(), nullptr,
           input_srv, dual_hud ? hud_back_srv : nullptr);
  dx12::UavBarrier(list, g_state.full[0].Get());

  // 2. Pass 1 (always locked to full native resolution).
  if (!RunNrPass(list, 0, g_state.full[0].Get(), g_state.full[1].Get(), w, h, 1.0f, s.pass[0], s, guides, guides.reset)) return false;
  ID3D12Resource* cur = g_state.full[1].Get();
  ID3D12Resource* spare = g_state.full[2].Get();
  g_state.status.pass_w[0] = w;
  g_state.status.pass_h[0] = h;

  // 3. Passes 2..3 (toggleable, 0.67..1.00x, per-pass Lighting/Detail split via HostResolve).
  for (int p = 1; p < 3; ++p) {
    if (!s.pass[p].enabled) continue;
    const float sc = std::clamp(s.pass[p].scale, 0.67f, 1.00f);
    const uint32_t pw = std::max(64u, (static_cast<uint32_t>(std::lround(w * sc)) + 1u) & ~1u);
    const uint32_t ph = std::max(64u, (static_cast<uint32_t>(std::lround(h * sc)) + 1u) & ~1u);
    g_state.status.pass_w[p] = pw;
    g_state.status.pass_h[p] = ph;
    const float pl = std::clamp(s.pass[p].light, 0.f, 1.5f);
    const float pd = std::clamp(s.pass[p].detail, 0.f, 1.0f);
    const bool need_split = (std::fabs(pl - 1.f) > 1e-3f) || (std::fabs(pd - 1.f) > 1e-3f);
    const bool fast_uniform = (std::fabs(pl - pd) <= 1e-3f) && (pw == w && ph == h);
    const float density = (static_cast<float>(pw) / static_cast<float>(w)) *
                          (static_cast<float>(ph) / static_cast<float>(h));

    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_state.root.Get());
    if (pw == w && ph == h) {
      if (!RunNrPass(list, p, cur, spare, w, h, sc, s.pass[p], s, guides, guides.reset)) return false;
      if (need_split) {
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(g_state.root.Get());
        dx12::Transition(list, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        dx12::Transition(list, spare, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (!fast_uniform) {
          RunQuarterRimBlur(list, base, cur, spare, cur);
        }
        Constants hr = base;
        hr.srcW = w; hr.srcH = h; hr.dstW = w; hr.dstH = h;
        hr.damp = 1.0f;
        hr.flags = (is_sdr ? 1u : 0u) | 256u | (fast_uniform ? 512u : 0u);
        hr.extra0 = pl; hr.extra1 = pd; hr.extra2 = 1.0f;
        // Write resolved output into W0? NO — keep W0 pristine! Use rim_h? No, quarter-res!
        // Safe full-res swap: borrow the non-active pass slot? For fast_uniform / split at 1.00x we need a 3rd full-res buffer:
        // Wait: `g_state.low_in[p - 1]` at full size would only allocate if the user splits a 1.00x pass.
        if (EnsureLowResources(device, static_cast<uint32_t>(p - 1), w, h)) {
          ID3D12Resource* tmp_out = g_state.low_out[p - 1].Get();
          Dispatch(list, g_state.pso_resolve.Get(), hr, tmp_out, nullptr,
                   cur, cur, spare, fast_uniform ? nullptr : g_state.rim_v.Get(),
                   DXGI_FORMAT_R16G16B16A16_FLOAT,
                   (hr.dstW + 15u) / 16u, (hr.dstH + 15u) / 16u);
          dx12::Transition(list, tmp_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
          dx12::Transition(list, spare, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
          list->CopyResource(spare, tmp_out);
          dx12::Transition(list, tmp_out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
          dx12::Transition(list, spare, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        } else {
          dx12::Transition(list, spare, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (!fast_uniform) {
          dx12::Transition(list, g_state.rim_v.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        dx12::Transition(list, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        dx12::UavBarrier(list, spare);
      }
    } else {
      const uint32_t idx = static_cast<uint32_t>(p - 1);
      if (!EnsureLowResources(device, idx, pw, ph)) return false;
      Constants sh = base;
      sh.srcW = w; sh.srcH = h; sh.dstW = pw; sh.dstH = ph;
      dx12::Transition(list, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      Dispatch(list, g_state.pso_shrink.Get(), sh, g_state.low_in[idx].Get(), nullptr, cur);
      dx12::Transition(list, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      dx12::UavBarrier(list, g_state.low_in[idx].Get());
      if (!RunNrPass(list, p, g_state.low_in[idx].Get(), g_state.low_out[idx].Get(), pw, ph, sc, s.pass[p], s, guides, guides.reset)) return false;
      list->SetDescriptorHeaps(1, heaps);
      list->SetComputeRootSignature(g_state.root.Get());
      dx12::Transition(list, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      dx12::Transition(list, g_state.low_in[idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      dx12::Transition(list, g_state.low_out[idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      if (need_split) {
        RunQuarterRimBlur(list, base, g_state.low_in[idx].Get(), g_state.low_out[idx].Get(), g_state.low_in[idx].Get());
      }
      Constants hr = base;
      hr.srcW = pw; hr.srcH = ph; hr.dstW = w; hr.dstH = h;
      hr.damp = 1.0f;
      hr.flags = (is_sdr ? 1u : 0u) | (need_split ? 256u : 0u);
      hr.extra0 = pl; hr.extra1 = pd; hr.extra2 = density;
      const float t = std::clamp((sc - 0.5f) / 0.5f, 0.f, 1.f);
      const float sigma_rgb = 0.020f - 0.008f * (t * t * t);
      hr.negInvSigRgb2 = -0.5f * (1.f / 3.f) * kLog2E / (sigma_rgb * sigma_rgb);
      Dispatch(list, g_state.pso_resolve.Get(), hr, spare, nullptr,
               cur, g_state.low_in[idx].Get(), g_state.low_out[idx].Get(),
               need_split ? g_state.rim_v.Get() : nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT,
               (hr.dstW + 15u) / 16u, (hr.dstH + 15u) / 16u);
      if (need_split) {
        dx12::Transition(list, g_state.rim_v.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      }
      dx12::Transition(list, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      dx12::Transition(list, g_state.low_in[idx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      dx12::Transition(list, g_state.low_out[idx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      dx12::UavBarrier(list, spare);
    }
    std::swap(cur, spare);
  }

  // 4. Quarter-res RimBlur (H+V on cur - W0) when RimGuard OR SkinLight/SkinDetail needs it.
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(g_state.root.Get());
  dx12::Transition(list, g_state.full[0].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  dx12::Transition(list, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

  const bool skin_ld_active = (std::fabs(s.skin_light - 1.f) > 1e-3f) || (std::fabs(s.skin_detail - 1.f) > 1e-3f);
  const bool cal_active = g_state.cal.active && EnsureCalibResources(device);
  const bool run_skin = (s.skin_colours > 0.f) || skin_ld_active || (s.skin_scatter > 0.f) || s.skin_preview || cal_active;
  const bool run_rim = s.auto_protections && (guides.motion != nullptr) && (guides.mv_w > 0) && (guides.mv_h > 0);
  const bool need_rim_v = run_rim || (run_skin && skin_ld_active);

  if (need_rim_v) {
    RunQuarterRimBlur(list, base, g_state.full[0].Get(), cur, g_state.full[0].Get());
  }

  // 5. Optional SkinPost (0 GPU cost when idle).
  if (run_skin) {
    const bool use_depth = s.skin_curved_only && (guides.depth != nullptr) && (guides.d_w > 1) && (guides.d_h > 1);
    Constants sk = {};
    sk.srcW = w; sk.srcH = h; sk.dstW = w; sk.dstH = h;
    sk.encoding = is_sdr ? 1u : 0u;
    sk.flags = (is_sdr ? 1u : 0u) |
               (s.skin_calibrated ? 2u : 0u) |
               (s.skin_preview ? 4u : 0u) |
               (use_depth ? 16u : 0u) |
               (need_rim_v ? 32u : 0u) |
               (cal_active ? 64u : 0u);
    sk.gain = std::clamp(s.skin_light, 0.f, 2.f);
    sk.damp = std::clamp(s.skin_detail, 0.f, 2.f);
    sk.keepColour = std::clamp(s.skin_colours, 0.f, 1.f);
    sk.sharp = std::clamp(s.skin_scatter, 0.f, 1.f);
    sk.bright = s.skin_hue_lo;
    sk.contrast = s.skin_hue_hi;
    sk.sat = s.skin_sat_lo;
    sk.warm = s.skin_sat_hi;
    sk.extra0 = static_cast<float>(guides.d_x);
    sk.extra1 = static_cast<float>(guides.d_y);
    sk.extra2 = static_cast<float>(guides.d_w);
    sk.extra3 = static_cast<float>(guides.d_h);
    sk.mvW = use_depth ? std::max(2u, static_cast<uint32_t>(std::ceil(static_cast<float>(h) / static_cast<float>(guides.d_h)))) : 2u;
    sk.mvH = kCalW;
    sk.mvBaseX = kCalH;
    sk.mvBaseY = guides.depth_inverted ? 1u : 0u;

    Dispatch(list, g_state.pso_skin_post.Get(), sk,
             spare, cal_active ? g_state.cal_tex.Get() : nullptr,
             g_state.full[0].Get(), cur, need_rim_v ? g_state.rim_v.Get() : nullptr,
             use_depth ? guides.depth : nullptr, DXGI_FORMAT_R32_FLOAT);
    dx12::UavBarrier(list, spare);
    if (cal_active) {
      const uint32_t slot = g_state.cal.submitted % kCalRing;
      // Harvest the ring slot BEFORE recording the new frame's CopyTextureRegion into it.
      if (g_state.cal.submitted >= kCalRing) {
        HarvestCalibSlot(slot);
      }
      if (g_state.cal.active) {
        dx12::Transition(list, g_state.cal_tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION srcLoc = {}, dstLoc = {};
        srcLoc.pResource = g_state.cal_tex.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.pResource = g_state.cal_rb[slot].Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, kCalW, kCalH, 1, kCalPitch};
        list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        dx12::Transition(list, g_state.cal_tex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ++g_state.cal.submitted;
      }
    }
    dx12::Transition(list, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    std::swap(cur, spare);
    dx12::Transition(list, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }

  // 6. ComposeFinish (4px/10px moving rim guard + 5-tap EdgeGuard + low-light denoise +
  //    Near-Black/Highlight Guards + single PrismFinish + 16x16 LDS CAS + Grade + Compare + Smooth Dual-UAV HUD).
  if (dual_hud && hud_back_uav == hud_back_srv) {
    dx12::Transition(list, hud_back_uav, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  Constants cf = base;
  cf.flags = (is_sdr ? 1u : 0u) | (dual_hud ? 8u : 0u) | (any_prism ? 16u : 0u) |
             (run_rim ? 32u : 0u) | (s.auto_protections ? 64u : 0u) | (hud_smooth ? 128u : 0u);
  cf.rimGain = run_rim ? 0.55f : 0.f;
  cf.lowLight = s.auto_protections ? 0.35f : 0.f;
  cf.extra0 = s.auto_protections ? 0.85f : 0.f;   // EdgeGuard
  cf.extra1 = prism_strength;
  cf.extra2 = s.auto_protections ? 0.85f : 0.f;   // Near-Black guard
  cf.extra3 = s.auto_protections ? 0.50f : 0.f;   // Highlight guard
  if (run_rim) {
    const float rx = (guides.low_res_mv && guides.mv_w > 0) ? (static_cast<float>(w) / static_cast<float>(guides.mv_w)) : 1.f;
    const float ry = (guides.low_res_mv && guides.mv_h > 0) ? (static_cast<float>(h) / static_cast<float>(guides.mv_h)) : 1.f;
    cf.mvScaleX = guides.mv_scale_x * rx;
    cf.mvScaleY = guides.mv_scale_y * ry;
  }
  const uint32_t cgx = (cf.sharp > 0.f) ? (w + 13u) / 14u : (w + 15u) / 16u;
  const uint32_t cgy = (cf.sharp > 0.f) ? (h + 13u) / 14u : (h + 15u) / 16u;
  Dispatch(list, g_state.pso_compose.Get(), cf,
           output_uav, dual_hud ? hud_back_uav : nullptr,
           g_state.full[0].Get(), cur, need_rim_v ? g_state.rim_v.Get() : nullptr,
           run_rim ? guides.motion : nullptr, DXGI_FORMAT_R16G16_FLOAT,
           cgx, cgy);

  if (dual_hud && hud_back_uav == hud_back_srv) {
    dx12::Transition(list, hud_back_uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }
  if (need_rim_v) {
    dx12::Transition(list, g_state.rim_v.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  dx12::Transition(list, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  dx12::Transition(list, g_state.full[0].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

  if (guides.motion && !g_state.logged_guides) {
    g_state.logged_guides = true;
    log::Infof("raw guides: motion {}x{} subrect {},{} scale {:.4f},{:.4f}, depth {}x{} inverted={}",
               guides.mv_w, guides.mv_h, guides.mv_x, guides.mv_y, guides.mv_scale_x, guides.mv_scale_y,
               guides.d_w, guides.d_h, guides.depth_inverted ? "yes" : "no");
  }

  g_state.status.active = true;
  g_state.status.passes = active_passes;
  g_state.status.width = w;
  g_state.status.height = h;
  g_state.status.has_guides = guides.motion != nullptr;
  g_state.status.has_depth = guides.depth != nullptr;
  g_state.status.hud_preserved = dual_hud;
  g_state.status.hud_smooth = hud_smooth;
  g_state.status.mv_w = guides.mv_w;
  g_state.status.mv_h = guides.mv_h;
  return true;
}

GraphStatus GetStatus() {
  std::scoped_lock lock(g_mutex);
  return g_state.status;
}

void StartSkinCalibration() {
  std::scoped_lock lock(g_mutex);
  g_state.cal.active = true;
  g_state.cal.submitted = 0;
  g_state.cal.harvested = 0;
  g_state.cal.hues.clear();
  g_state.cal.sats.clear();
}

void ResetSkinCalibration() {
  {
    std::scoped_lock lock(g_mutex);
    g_state.cal = {};
  }
  Settings s = GetSettings();
  s.skin_calibrated = false;
  s.skin_hue_lo = -14.0f;
  s.skin_hue_hi = 48.0f;
  s.skin_sat_lo = 0.18f;
  s.skin_sat_hi = 0.58f;
  SetSettings(s);
  if (s.auto_save) SaveSettings();
}

void GetCalibrationState(bool& active, float& progress) {
  std::scoped_lock lock(g_mutex);
  active = g_state.cal.active;
  progress = active ? std::clamp(static_cast<float>(g_state.cal.harvested) / static_cast<float>(kCalTargetFrames), 0.f, 1.f) : 0.f;
}

}  // namespace qcn::graph
