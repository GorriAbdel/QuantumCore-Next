// Execute all 6 compiled QuantumCore-Next v0.2.0 DXIL kernels on D3D12 WARP without NGX or a game.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <DirectXPackedVector.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

#include "qcn_dxil.h"

using Microsoft::WRL::ComPtr;
using DirectX::PackedVector::HALF;
using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;

constexpr float kLog2E = 1.4426950408889634f;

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
  uint32_t pad0, pad1, pad2, pad3;
};
static_assert(sizeof(Constants) == 128, "QcnCB must be 32 dwords");

static void Check(HRESULT hr, int line) {
  if (FAILED(hr)) {
    std::printf("D3D12 failure at line %d: 0x%08x\n", line, static_cast<unsigned>(hr));
    throw hr;
  }
}
#define OK(x) Check((x), __LINE__)

struct WarpCtx {
  ComPtr<ID3D12Device> dev;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  HANDLE event = nullptr;
  uint64_t fence_val = 0;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12DescriptorHeap> heap;
  UINT stride = 0;
  uint32_t cursor = 0;

  ComPtr<ID3D12PipelineState> pso_encode, pso_shrink, pso_resolve, pso_rim_blur, pso_compose, pso_copy;

  void Init() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    OK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    OK(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    OK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    OK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
    OK(dev->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&alloc)));
    OK(dev->CreateCommandList(0, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(&list)));
    OK(list->Close());
    OK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    OK(dev->CreateRootSignature(0, QCN_ENCODE, sizeof(QCN_ENCODE), IID_PPV_ARGS(&root)));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 512;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    OK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
    stride = dev->GetDescriptorHandleIncrementSize(hd.Type);

    auto make = [&](const uint8_t* bytes, size_t size, ComPtr<ID3D12PipelineState>& out) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
      d.pRootSignature = root.Get();
      d.CS = {bytes, size};
      OK(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&out)));
    };
    make(QCN_ENCODE, sizeof(QCN_ENCODE), pso_encode);
    make(QCN_SHRINK, sizeof(QCN_SHRINK), pso_shrink);
    make(QCN_HOSTRESOLVE, sizeof(QCN_HOSTRESOLVE), pso_resolve);
    make(QCN_RIMBLUR, sizeof(QCN_RIMBLUR), pso_rim_blur);
    make(QCN_COMPOSEFINISH, sizeof(QCN_COMPOSEFINISH), pso_compose);
    make(QCN_COPYGUIDE, sizeof(QCN_COPYGUIDE), pso_copy);
  }

  ~WarpCtx() {
    if (event) CloseHandle(event);
  }

  void Begin() {
    cursor = 0;
    OK(alloc->Reset());
    OK(list->Reset(alloc.Get(), nullptr));
    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root.Get());
  }

  void SubmitAndWait() {
    OK(list->Close());
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    const uint64_t target = ++fence_val;
    OK(queue->Signal(fence.Get(), target));
    if (fence->GetCompletedValue() < target) {
      OK(fence->SetEventOnCompletion(target, event));
      WaitForSingleObject(event, INFINITE);
    }
  }

  ComPtr<ID3D12Resource> Tex2D(uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES st) {
    ComPtr<ID3D12Resource> r;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h;
    d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc = {1, 0};
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    OK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r)));
    return r;
  }

  ComPtr<ID3D12Resource> Buf(size_t bytes, bool upload) {
    ComPtr<ID3D12Resource> r;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes; d.Height = 1;
    d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc = {1, 0};
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp = {upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK};
    OK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                    upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
                                    nullptr, IID_PPV_ARGS(&r)));
    return r;
  }

  void Bar(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (a == b) return;
    D3D12_RESOURCE_BARRIER bar = {};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition = {r, 0, a, b};
    list->ResourceBarrier(1, &bar);
  }

  void Dispatch(ID3D12PipelineState* pso, const Constants& cb,
                ID3D12Resource* out0, ID3D12Resource* out1,
                ID3D12Resource* in0, ID3D12Resource* in1 = nullptr,
                ID3D12Resource* in2 = nullptr, ID3D12Resource* mv = nullptr) {
    const uint32_t base = cursor;
    cursor += 6;
    auto cpu = [&](uint32_t i) {
      auto h = heap->GetCPUDescriptorHandleForHeapStart();
      h.ptr += static_cast<SIZE_T>(base + i) * stride;
      return h;
    };
    auto gpu = [&](uint32_t i) {
      auto h = heap->GetGPUDescriptorHandleForHeapStart();
      h.ptr += static_cast<UINT64>(base + i) * stride;
      return h;
    };
    auto uav = [&](uint32_t slot, ID3D12Resource* r) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC d = {};
      d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      d.Format = r ? r->GetDesc().Format : DXGI_FORMAT_R16G16B16A16_FLOAT;
      dev->CreateUnorderedAccessView(r, nullptr, &d, cpu(slot));
    };
    auto srv = [&](uint32_t slot, ID3D12Resource* r, DXGI_FORMAT null_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT) {
      D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
      d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Texture2D.MipLevels = 1;
      d.Format = r ? r->GetDesc().Format : null_fmt;
      dev->CreateShaderResourceView(r, &d, cpu(slot));
    };
    uav(0, out0);
    uav(1, out1);
    srv(2, in0); srv(3, in1); srv(4, in2); srv(5, mv, DXGI_FORMAT_R16G16_FLOAT);
    list->SetPipelineState(pso);
    list->SetComputeRoot32BitConstants(0, 32, &cb, 0);
    list->SetComputeRootDescriptorTable(1, gpu(0));
    list->SetComputeRootDescriptorTable(2, gpu(2));
    list->Dispatch((cb.dstW + 7u) / 8u, (cb.dstH + 7u) / 8u, 1u);
  }
};

static uint32_t Align256(uint32_t n) { return (n + 255u) & ~255u; }

static ComPtr<ID3D12Resource> UploadFP16(WarpCtx& ctx, uint32_t w, uint32_t h, const std::vector<float>& rgba,
                                         D3D12_RESOURCE_STATES final_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
  const uint32_t pitch = Align256(w * 8u);
  auto up = ctx.Buf(size_t(pitch) * h, true);
  uint8_t* ptr = nullptr;
  OK(up->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    auto* row = reinterpret_cast<HALF*>(ptr + size_t(y) * pitch);
    for (uint32_t x = 0; x < w * 4u; ++x) row[x] = XMConvertFloatToHalf(rgba[size_t(y) * w * 4u + x]);
  }
  up->Unmap(0, nullptr);
  auto tex = ctx.Tex2D(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex.Get(); a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = up.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1, pitch};
  ctx.Begin();
  ctx.list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
  ctx.Bar(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, final_state);
  ctx.SubmitAndWait();
  return tex;
}

static std::vector<float> ReadFP16(WarpCtx& ctx, ID3D12Resource* tex, uint32_t w, uint32_t h, D3D12_RESOURCE_STATES st) {
  const uint32_t pitch = Align256(w * 8u);
  auto rb = ctx.Buf(size_t(pitch) * h, false);
  ctx.Begin();
  ctx.Bar(tex, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = rb.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1, pitch};
  ctx.list->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
  ctx.Bar(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
  ctx.SubmitAndWait();
  std::vector<float> out(size_t(w) * h * 4u);
  uint8_t* ptr = nullptr;
  OK(rb->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    const auto* row = reinterpret_cast<const HALF*>(ptr + size_t(y) * pitch);
    for (uint32_t x = 0; x < w * 4u; ++x) out[size_t(y) * w * 4u + x] = XMConvertHalfToFloat(row[x]);
  }
  rb->Unmap(0, nullptr);
  return out;
}

static ComPtr<ID3D12Resource> UploadRG16F(WarpCtx& ctx, uint32_t w, uint32_t h, const std::vector<float>& rg) {
  const uint32_t pitch = Align256(w * 4u);
  auto up = ctx.Buf(size_t(pitch) * h, true);
  uint8_t* ptr = nullptr;
  OK(up->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    auto* row = reinterpret_cast<HALF*>(ptr + size_t(y) * pitch);
    for (uint32_t x = 0; x < w * 2u; ++x) row[x] = XMConvertFloatToHalf(rg[size_t(y) * w * 2u + x]);
  }
  up->Unmap(0, nullptr);
  auto tex = ctx.Tex2D(w, h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex.Get(); a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = up.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16_FLOAT, w, h, 1, pitch};
  ctx.Begin();
  ctx.list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
  ctx.Bar(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  ctx.SubmitAndWait();
  return tex;
}

static std::vector<float> ReadRG16F(WarpCtx& ctx, ID3D12Resource* tex, uint32_t w, uint32_t h) {
  const uint32_t pitch = Align256(w * 4u);
  auto rb = ctx.Buf(size_t(pitch) * h, false);
  ctx.Begin();
  ctx.Bar(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = rb.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16_FLOAT, w, h, 1, pitch};
  ctx.list->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
  ctx.Bar(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ctx.SubmitAndWait();
  std::vector<float> out(size_t(w) * h * 2u);
  uint8_t* ptr = nullptr;
  OK(rb->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    const auto* row = reinterpret_cast<const HALF*>(ptr + size_t(y) * pitch);
    for (uint32_t x = 0; x < w * 2u; ++x) out[size_t(y) * w * 2u + x] = XMConvertHalfToFloat(row[x]);
  }
  rb->Unmap(0, nullptr);
  return out;
}

static ComPtr<ID3D12Resource> UploadR32F(WarpCtx& ctx, uint32_t w, uint32_t h, const std::vector<float>& vals) {
  const uint32_t pitch = Align256(w * 4u);
  auto up = ctx.Buf(size_t(pitch) * h, true);
  uint8_t* ptr = nullptr;
  OK(up->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    std::memcpy(ptr + size_t(y) * pitch, vals.data() + size_t(y) * w, size_t(w) * 4u);
  }
  up->Unmap(0, nullptr);
  auto tex = ctx.Tex2D(w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex.Get(); a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = up.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, w, h, 1, pitch};
  ctx.Begin();
  ctx.list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
  ctx.Bar(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  ctx.SubmitAndWait();
  return tex;
}

static std::vector<float> ReadR32F(WarpCtx& ctx, ID3D12Resource* tex, uint32_t w, uint32_t h) {
  const uint32_t pitch = Align256(w * 4u);
  auto rb = ctx.Buf(size_t(pitch) * h, false);
  ctx.Begin();
  ctx.Bar(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = rb.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, w, h, 1, pitch};
  ctx.list->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
  ctx.Bar(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ctx.SubmitAndWait();
  std::vector<float> out(size_t(w) * h);
  uint8_t* ptr = nullptr;
  OK(rb->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    std::memcpy(out.data() + size_t(y) * w, ptr + size_t(y) * pitch, size_t(w) * 4u);
  }
  rb->Unmap(0, nullptr);
  return out;
}

static Constants BaseCB(uint32_t w, uint32_t h) {
  Constants cb = {};
  cb.srcW = w; cb.srcH = h; cb.dstW = w; cb.dstH = h;
  cb.encoding = 1u; cb.flags = 1u;
  cb.gain = 1.f; cb.damp = 1.f;
  const float sig_rgb = 0.016f;
  const float sig_xy = 3.0f;
  cb.negInvSigRgb2 = -0.5f * (1.f / 3.f) * kLog2E / (sig_rgb * sig_rgb);
  cb.negInvSigXy2 = -0.5f * kLog2E / (sig_xy * sig_xy);
  cb.rimSigmaR = 0.06f; cb.rimRadius = 4; cb.rimStep = 1;
  cb.mvScaleX = 1.f; cb.mvScaleY = 1.f;
  return cb;
}

int main() try {
  WarpCtx ctx;
  ctx.Init();
  constexpr uint32_t W = 64, H = 64;

  // Test 1: Encode (COMPRESS) + fused ComposeFinish exact identity when NR == W0.
  {
    std::vector<float> img(size_t(W) * H * 4u, 1.f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        img[i + 0] = float(x) / float(W - 1);
        img[i + 1] = float(y) / float(H - 1);
        img[i + 2] = 0.35f;
      }
    }
    auto t_in = UploadFP16(ctx, W, H, img);
    auto t_enc = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_out = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Constants cb = BaseCB(W, H);
    ctx.Begin();
    ctx.Dispatch(ctx.pso_encode.Get(), cb, t_enc.Get(), nullptr, t_in.Get());
    ctx.Bar(t_enc.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Dispatch(ctx.pso_compose.Get(), cb, t_out.Get(), nullptr, t_enc.Get(), t_enc.Get());
    ctx.SubmitAndWait();
    auto out = ReadFP16(ctx, t_out.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    float max_err = 0.f;
    for (size_t i = 0; i < out.size(); i += 4) {
      for (int c = 0; c < 3; ++c) max_err = std::max(max_err, std::fabs(out[i + c] - img[i + c]));
    }
    if (max_err >= 2.5e-3f) { std::printf("FAIL Test1 COMPRESS identity max_err=%f\n", max_err); return 1; }
    std::printf("PASS Test1 Encode(COMPRESS)+ComposeFinish identity (max_err=%.6f)\n", max_err);
  }

  // Test 2: 4-tap bilinear Shrink + exp2 HostResolve sharp silhouette edge preservation (damp = 1.0).
  {
    constexpr uint32_t LW = 32, LH = 32;
    std::vector<float> p_full(size_t(W) * H * 4u, 1.f);
    std::vector<float> p_low(size_t(LW) * LH * 4u, 1.f);
    std::vector<float> n_low(size_t(LW) * LH * 4u, 1.f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        float v = x < 32 ? 0.1f : 0.9f;
        p_full[i + 0] = p_full[i + 1] = p_full[i + 2] = v;
      }
    }
    for (uint32_t y = 0; y < LH; ++y) {
      for (uint32_t x = 0; x < LW; ++x) {
        size_t i = (size_t(y) * LW + x) * 4u;
        float v = x < 16 ? 0.1f : 0.9f;
        float r = x < 16 ? 0.02f : 0.25f;
        p_low[i + 0] = p_low[i + 1] = p_low[i + 2] = v;
        n_low[i + 0] = n_low[i + 1] = n_low[i + 2] = v + r;
      }
    }
    auto t_pf = UploadFP16(ctx, W, H, p_full);
    auto t_pl = UploadFP16(ctx, LW, LH, p_low);
    auto t_nl = UploadFP16(ctx, LW, LH, n_low);
    auto t_sh = ctx.Tex2D(LW, LH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_hr = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Constants cb_sh = BaseCB(W, H); cb_sh.dstW = LW; cb_sh.dstH = LH;
    Constants cb_hr = BaseCB(W, H); cb_hr.srcW = LW; cb_hr.srcH = LH; cb_hr.damp = 1.0f;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_shrink.Get(), cb_sh, t_sh.Get(), nullptr, t_pf.Get());
    ctx.Dispatch(ctx.pso_resolve.Get(), cb_hr, t_hr.Get(), nullptr, t_pf.Get(), t_pl.Get(), t_nl.Get());
    ctx.SubmitAndWait();
    auto out = ReadFP16(ctx, t_hr.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const float dark_edge = out[(size_t(32) * W + 31) * 4u];
    const float err = std::fabs(dark_edge - 0.12f);
    if (err >= 0.01f) { std::printf("FAIL Test2 HostResolve edge bleed=%f expected=0.12\n", dark_edge); return 1; }
    std::printf("PASS Test2 4-tap Shrink+exp2 HostResolve edge preservation (err=%.6f)\n", err);
  }

  // Test 3: Quarter-res RimBlur + fused ComposeFinish 2-5px moving border suppression (0% zone at 10px away).
  {
    std::vector<float> base_img(size_t(W) * H * 4u, 0.4f);
    std::vector<float> nr_img(size_t(W) * H * 4u, 0.4f);
    std::vector<float> mv_static(size_t(W) * H * 2u, 0.f);
    std::vector<float> mv_border(size_t(W) * H * 2u, 0.f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        base_img[i + 3] = nr_img[i + 3] = 1.f;
        // Inject identical sharp 1px bright spikes at x=32 (on border) and x=22 (10px away).
        if ((x == 32 || x == 22) && y == 32) { nr_img[i + 0] = nr_img[i + 1] = nr_img[i + 2] = 0.8f; }
        // Strong motion discontinuity right at x=32 -> spread > 4.5px within 2-5px ring only.
        if (x >= 32) { mv_border[(size_t(y) * W + x) * 2u] = 10.f; }
      }
    }
    auto t_base = UploadFP16(ctx, W, H, base_img);
    auto t_nr = UploadFP16(ctx, W, H, nr_img);
    auto t_mv0 = UploadRG16F(ctx, W, H, mv_static);
    auto t_mv1 = UploadRG16F(ctx, W, H, mv_border);
    constexpr uint32_t RW = W / 4, RH = H / 4;
    auto t_rh = ctx.Tex2D(RW, RH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_rv = ctx.Tex2D(RW, RH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_o0 = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_o1 = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    Constants bh = BaseCB(W, H); bh.encoding = 0u; bh.dstW = RW; bh.dstH = RH; bh.rimRadius = 4; bh.rimStep = 1; bh.flags = 2u;
    Constants bv = BaseCB(W, H); bv.encoding = 0u; bv.dstW = RW; bv.dstH = RH; bv.rimRadius = 4; bv.rimStep = 1; bv.flags = 4u;
    Constants cf = BaseCB(W, H); cf.encoding = 0u; cf.flags = 32u; cf.rimGain = 0.55f; cf.mvW = W; cf.mvH = H;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_rim_blur.Get(), bh, t_rh.Get(), nullptr, t_base.Get(), t_nr.Get(), t_base.Get());
    ctx.Bar(t_rh.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Dispatch(ctx.pso_rim_blur.Get(), bv, t_rv.Get(), nullptr, t_base.Get(), t_rh.Get());
    ctx.Bar(t_rv.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Dispatch(ctx.pso_compose.Get(), cf, t_o0.Get(), nullptr, t_base.Get(), t_nr.Get(), t_rv.Get(), t_mv0.Get());
    ctx.Dispatch(ctx.pso_compose.Get(), cf, t_o1.Get(), nullptr, t_base.Get(), t_nr.Get(), t_rv.Get(), t_mv1.Get());
    ctx.SubmitAndWait();
    auto o0 = ReadFP16(ctx, t_o0.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto o1 = ReadFP16(ctx, t_o1.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const float v_stat = o0[(size_t(32) * W + 32) * 4u];
    const float v_move = o1[(size_t(32) * W + 32) * 4u];
    const float v_far  = o1[(size_t(32) * W + 22) * 4u];
    if (!(v_move < v_stat) || std::fabs(v_far - v_stat) > 1e-3f) {
      std::printf("FAIL Test3 RimGuard static=%f moving=%f far10px=%f\n", v_stat, v_move, v_far);
      return 1;
    }
    std::printf("PASS Test3 Quarter-res RimBlur+fused 2-5px guard (static=%.4f > moving=%.4f, far10px=%.4f)\n",
                v_stat, v_move, v_far);
  }

  // Test 4: Dual-UAV crisp HUD preservation (u0 gets clean HUD-less NR, u1 preserves HUD pixels untouched).
  {
    std::vector<float> hudless(size_t(W) * H * 4u, 0.30f);
    std::vector<float> back(size_t(W) * H * 4u, 0.30f);
    std::vector<float> nr_out(size_t(W) * H * 4u, 0.65f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        hudless[i + 3] = back[i + 3] = nr_out[i + 3] = 1.f;
        if (x >= 4 && x <= 12 && y >= 4 && y <= 12) {
          back[i + 0] = back[i + 1] = back[i + 2] = 0.95f;
        }
      }
    }
    auto t_hl = UploadFP16(ctx, W, H, hudless);
    auto t_bk_srv = UploadFP16(ctx, W, H, back);
    auto t_bk_uav = UploadFP16(ctx, W, H, back, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_nr = UploadFP16(ctx, W, H, nr_out);
    auto t_enc = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_u0 = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    Constants cb = BaseCB(W, H);
    cb.flags = 1u | 8u;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_encode.Get(), cb, t_enc.Get(), nullptr, t_hl.Get(), t_bk_srv.Get());
    ctx.Bar(t_enc.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Dispatch(ctx.pso_compose.Get(), cb, t_u0.Get(), t_bk_uav.Get(), t_enc.Get(), t_nr.Get());
    ctx.SubmitAndWait();

    auto u0 = ReadFP16(ctx, t_u0.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto u1 = ReadFP16(ctx, t_bk_uav.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const float u0_hud = u0[(size_t(8) * W + 8) * 4u];
    const float u0_scn = u0[(size_t(32) * W + 32) * 4u];
    const float u1_hud = u1[(size_t(8) * W + 8) * 4u];
    const float u1_scn = u1[(size_t(32) * W + 32) * 4u];
    if (std::fabs(u1_hud - 0.95f) > 2e-3f || u1_scn < 0.50f || u0_hud < 0.50f || u0_scn < 0.50f) {
      std::printf("FAIL Test4 Dual-UAV HUD u0=(hud=%.4f,scn=%.4f) u1=(hud=%.4f,scn=%.4f)\n",
                  u0_hud, u0_scn, u1_hud, u1_scn);
      return 1;
    }
    std::printf("PASS Test4 Dual-UAV HUD preserve (u0_hud=%.4f u0_scn=%.4f, u1_hud=%.4f u1_scn=%.4f)\n",
                u0_hud, u0_scn, u1_hud, u1_scn);
  }

  // Test 5: CopyGuide copies MV & Depth verbatim and sanitizes NaN/Inf.
  {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    std::vector<float> mv_in(size_t(W) * H * 2u, 2.5f);
    mv_in[0] = nan; mv_in[1] = inf;
    std::vector<float> dp_in(size_t(W) * H, 0.75f);
    dp_in[0] = nan; dp_in[1] = -inf;
    auto t_mv_in = UploadRG16F(ctx, W, H, mv_in);
    auto t_dp_in = UploadR32F(ctx, W, H, dp_in);
    auto t_mv_out = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_dp_out = ctx.Tex2D(W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Constants c_mv = BaseCB(W, H); c_mv.flags = 0u;
    Constants c_dp = BaseCB(W, H); c_dp.flags = 1u;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_copy.Get(), c_mv, t_mv_out.Get(), nullptr, nullptr, nullptr, nullptr, t_mv_in.Get());
    ctx.Dispatch(ctx.pso_copy.Get(), c_dp, t_dp_out.Get(), nullptr, t_dp_in.Get());
    ctx.SubmitAndWait();
    auto mv_o = ReadRG16F(ctx, t_mv_out.Get(), W, H);
    auto dp_o = ReadR32F(ctx, t_dp_out.Get(), W, H);
    if (!std::isfinite(mv_o[0]) || !std::isfinite(mv_o[1]) || std::fabs(mv_o[2] - 2.5f) > 1e-2f ||
        !std::isfinite(dp_o[0]) || !std::isfinite(dp_o[1]) || std::fabs(dp_o[2] - 0.75f) > 1e-5f) {
      std::printf("FAIL Test5 CopyGuide sanitization/copy\n");
      return 1;
    }
    std::printf("PASS Test5 CopyGuide MV+Depth & NaN/Inf sanitize\n");
  }

  // Test 6: Zero NaN/Inf across full pipeline on extreme inputs with Prism, LDS CAS, Grade & Compare Split.
  {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    std::vector<float> bad(size_t(W) * H * 4u, 0.f);
    for (size_t i = 0; i < bad.size(); i += 4) {
      int k = int((i / 4) % 5);
      float v = (k == 0) ? nan : (k == 1) ? inf : (k == 2) ? -inf : (k == 3) ? -1.0f : 100.0f;
      bad[i + 0] = bad[i + 1] = bad[i + 2] = v;
      bad[i + 3] = 1.f;
    }
    auto t_bad = UploadFP16(ctx, W, H, bad);
    auto t_enc = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_out = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Constants cb = BaseCB(W, H);
    cb.flags = 1u | 16u | 64u;
    cb.sharp = 0.8f; cb.bright = 0.3f; cb.contrast = 0.4f; cb.sat = 0.5f; cb.warm = 0.2f;
    cb.lowLight = 0.35f; cb.keepColour = 0.7f; cb.compare = 0.5f;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_encode.Get(), cb, t_enc.Get(), nullptr, t_bad.Get());
    ctx.Bar(t_enc.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Dispatch(ctx.pso_compose.Get(), cb, t_out.Get(), nullptr, t_enc.Get(), t_bad.Get());
    ctx.SubmitAndWait();
    auto out = ReadFP16(ctx, t_out.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (float v : out) {
      if (!std::isfinite(v)) { std::printf("FAIL Test6 non-finite output detected\n"); return 1; }
    }
    std::printf("PASS Test6 Zero NaN/Inf on extreme inputs (Prism+CAS+Grade+Compare)\n");
  }

  std::printf("ALL QCN v0.2.0 D3D12 WARP TESTS PASSED\n");
  return 0;
} catch (...) {
  return 1;
}
