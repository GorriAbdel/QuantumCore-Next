// Execute all 7 compiled QuantumCore-Next v0.4.0 DXIL kernels on D3D12 WARP without NGX or a game.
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
  float extra0, extra1, extra2, extra3;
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
  bool typed_uav_rgba8 = false;

  ComPtr<ID3D12PipelineState> pso_encode, pso_shrink, pso_resolve, pso_rim_blur;
  ComPtr<ID3D12PipelineState> pso_skin_post, pso_compose, pso_copy;

  void Init() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    OK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    OK(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    OK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));

    D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) &&
        opts.TypedUAVLoadAdditionalFormats) {
      D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
      fs.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)))) {
        typed_uav_rgba8 = (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
      }
    }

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
    make(QCN_SKINPOST, sizeof(QCN_SKINPOST), pso_skin_post);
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
                ID3D12Resource* in2 = nullptr, ID3D12Resource* in3 = nullptr,
                DXGI_FORMAT in3_null_fmt = DXGI_FORMAT_R16G16_FLOAT,
                uint32_t gx = 0, uint32_t gy = 0) {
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
    srv(2, in0); srv(3, in1); srv(4, in2); srv(5, in3, in3_null_fmt);
    list->SetPipelineState(pso);
    list->SetComputeRoot32BitConstants(0, 32, &cb, 0);
    list->SetComputeRootDescriptorTable(1, gpu(0));
    list->SetComputeRootDescriptorTable(2, gpu(2));
    uint32_t dx = gx;
    uint32_t dy = gy;
    if (dx == 0 || dy == 0) {
      if (pso == pso_resolve.Get()) {
        dx = (cb.dstW + 15u) / 16u;
        dy = (cb.dstH + 15u) / 16u;
      } else if (pso == pso_compose.Get()) {
        dx = (cb.sharp > 0.f) ? (cb.dstW + 13u) / 14u : (cb.dstW + 15u) / 16u;
        dy = (cb.sharp > 0.f) ? (cb.dstH + 13u) / 14u : (cb.dstH + 15u) / 16u;
      } else {
        dx = (cb.dstW + 7u) / 8u;
        dy = (cb.dstH + 7u) / 8u;
      }
    }
    list->Dispatch(dx, dy, 1u);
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

static ComPtr<ID3D12Resource> UploadRGBA8(WarpCtx& ctx, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba,
                                          D3D12_RESOURCE_STATES final_state) {
  const uint32_t pitch = Align256(w * 4u);
  auto up = ctx.Buf(size_t(pitch) * h, true);
  uint8_t* ptr = nullptr;
  OK(up->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    std::memcpy(ptr + size_t(y) * pitch, rgba.data() + size_t(y) * w * 4u, size_t(w) * 4u);
  }
  up->Unmap(0, nullptr);
  auto tex = ctx.Tex2D(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex.Get(); a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = up.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch};
  ctx.Begin();
  ctx.list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
  ctx.Bar(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, final_state);
  ctx.SubmitAndWait();
  return tex;
}

static std::vector<uint8_t> ReadRGBA8(WarpCtx& ctx, ID3D12Resource* tex, uint32_t w, uint32_t h, D3D12_RESOURCE_STATES st) {
  const uint32_t pitch = Align256(w * 4u);
  auto rb = ctx.Buf(size_t(pitch) * h, false);
  ctx.Begin();
  ctx.Bar(tex, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = rb.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch};
  ctx.list->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
  ctx.Bar(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
  ctx.SubmitAndWait();
  std::vector<uint8_t> out(size_t(w) * h * 4u);
  uint8_t* ptr = nullptr;
  OK(rb->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    std::memcpy(out.data() + size_t(y) * w * 4u, ptr + size_t(y) * pitch, size_t(w) * 4u);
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

static uint32_t PackR10A2(float r, float g, float b, float a = 1.f) {
  auto q10 = [](float v) -> uint32_t {
    return static_cast<uint32_t>(std::lround(std::clamp(v, 0.f, 1.f) * 1023.f));
  };
  auto q2 = [](float v) -> uint32_t {
    return static_cast<uint32_t>(std::lround(std::clamp(v, 0.f, 1.f) * 3.f));
  };
  return q10(r) | (q10(g) << 10) | (q10(b) << 20) | (q2(a) << 30);
}

static ComPtr<ID3D12Resource> UploadR10A2(WarpCtx& ctx, uint32_t w, uint32_t h, const std::vector<uint32_t>& px,
                                          D3D12_RESOURCE_STATES final_state) {
  const uint32_t pitch = Align256(w * 4u);
  auto up = ctx.Buf(size_t(pitch) * h, true);
  uint8_t* ptr = nullptr;
  OK(up->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    std::memcpy(ptr + size_t(y) * pitch, px.data() + size_t(y) * w, size_t(w) * 4u);
  }
  up->Unmap(0, nullptr);
  auto tex = ctx.Tex2D(w, h, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex.Get(); a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = up.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R10G10B10A2_UNORM, w, h, 1, pitch};
  ctx.Begin();
  ctx.list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
  ctx.Bar(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, final_state);
  ctx.SubmitAndWait();
  return tex;
}

static std::vector<float> ReadR10A2(WarpCtx& ctx, ID3D12Resource* tex, uint32_t w, uint32_t h, D3D12_RESOURCE_STATES st) {
  const uint32_t pitch = Align256(w * 4u);
  auto rb = ctx.Buf(size_t(pitch) * h, false);
  ctx.Begin();
  ctx.Bar(tex, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
  a.pResource = tex; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  b.pResource = rb.Get(); b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  b.PlacedFootprint.Footprint = {DXGI_FORMAT_R10G10B10A2_UNORM, w, h, 1, pitch};
  ctx.list->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
  ctx.Bar(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
  ctx.SubmitAndWait();
  std::vector<float> out(size_t(w) * h * 4u);
  uint8_t* ptr = nullptr;
  OK(rb->Map(0, nullptr, reinterpret_cast<void**>(&ptr)));
  for (uint32_t y = 0; y < h; ++y) {
    const auto* row = reinterpret_cast<const uint32_t*>(ptr + size_t(y) * pitch);
    for (uint32_t x = 0; x < w; ++x) {
      const uint32_t v = row[x];
      const size_t i = (size_t(y) * w + x) * 4u;
      out[i + 0] = float(v & 0x3FFu) / 1023.f;
      out[i + 1] = float((v >> 10) & 0x3FFu) / 1023.f;
      out[i + 2] = float((v >> 20) & 0x3FFu) / 1023.f;
      out[i + 3] = float((v >> 30) & 0x3u) / 3.f;
    }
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
  std::printf("WARP TypedUAVLoad RGBA8_UNORM=%d\n", ctx.typed_uav_rgba8 ? 1 : 0);
  constexpr uint32_t W = 64, H = 64;

  // Test 1: Direct SDR Encode + ComposeFinish exact identity (NO COMPRESS!).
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
    auto enc = ReadFP16(ctx, t_enc.Get(), W, H, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto out = ReadFP16(ctx, t_out.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    float max_err = 0.f, enc_err = 0.f;
    for (size_t i = 0; i < out.size(); i += 4) {
      for (int c = 0; c < 3; ++c) {
        enc_err = std::max(enc_err, std::fabs(enc[i + c] - img[i + c]));
        max_err = std::max(max_err, std::fabs(out[i + c] - img[i + c]));
      }
    }
    if (enc_err >= 1e-3f || max_err >= 1.5e-3f) {
      std::printf("FAIL Test1 Direct SDR enc_err=%f max_err=%f\n", enc_err, max_err);
      return 1;
    }
    std::printf("PASS Test1 Direct SDR Encode+ComposeFinish identity (no COMPRESS, enc_err=%.6f max_err=%.6f)\n",
                enc_err, max_err);
  }

  // Test 2: 4-tap bilinear Shrink + exp2 HostResolve + Lighting/Detail split (flags & 256u).
  {
    constexpr uint32_t LW = 32, LH = 32;
    std::vector<float> p_full(size_t(W) * H * 4u, 1.f);
    std::vector<float> p_low(size_t(LW) * LH * 4u, 1.f);
    std::vector<float> n_low(size_t(LW) * LH * 4u, 1.f);
    std::vector<float> smooth(size_t(W / 4) * (H / 4) * 4u, 0.01f);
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
    auto t_sm = UploadFP16(ctx, W / 4, H / 4, smooth);
    auto t_sh = ctx.Tex2D(LW, LH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_hr = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_sp = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Constants cb_sh = BaseCB(W, H); cb_sh.dstW = LW; cb_sh.dstH = LH;
    Constants cb_hr = BaseCB(W, H); cb_hr.srcW = LW; cb_hr.srcH = LH; cb_hr.damp = 1.0f;
    Constants cb_sp = cb_hr; cb_sp.flags = 1u | 256u; cb_sp.extra0 = 1.5f; cb_sp.extra1 = 0.0f; cb_sp.extra2 = 0.85f;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_shrink.Get(), cb_sh, t_sh.Get(), nullptr, t_pf.Get());
    ctx.Dispatch(ctx.pso_resolve.Get(), cb_hr, t_hr.Get(), nullptr, t_pf.Get(), t_pl.Get(), t_nl.Get());
    ctx.Dispatch(ctx.pso_resolve.Get(), cb_sp, t_sp.Get(), nullptr, t_pf.Get(), t_pl.Get(), t_nl.Get(), t_sm.Get(),
                 DXGI_FORMAT_R16G16B16A16_FLOAT);
    ctx.SubmitAndWait();
    auto out = ReadFP16(ctx, t_hr.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto sp = ReadFP16(ctx, t_sp.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const float dark_edge = out[(size_t(32) * W + 31) * 4u];
    const float sp_val = sp[(size_t(32) * W + 31) * 4u];
    if (std::fabs(dark_edge - 0.12f) >= 0.01f || std::fabs(sp_val - 0.115f) >= 0.005f) {
      std::printf("FAIL Test2 HostResolve edge=%f split=%f\n", dark_edge, sp_val);
      return 1;
    }
    std::printf("PASS Test2 4-tap Shrink+HostResolve edge=%.4f + Lighting/Detail split=%.4f\n", dark_edge, sp_val);
  }

  // Test 3: Quarter-res RimBlur + fused ComposeFinish 4-10px moving border guard (0% zone at 18px away).
  {
    std::vector<float> base_img(size_t(W) * H * 4u, 0.4f);
    std::vector<float> nr_img(size_t(W) * H * 4u, 0.4f);
    std::vector<float> mv_static(size_t(W) * H * 2u, 0.f);
    std::vector<float> mv_border(size_t(W) * H * 2u, 0.f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        base_img[i + 3] = nr_img[i + 3] = 1.f;
        if ((x == 32 || x == 14) && y == 32) { nr_img[i + 0] = nr_img[i + 1] = nr_img[i + 2] = 0.8f; }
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
    Constants cf = BaseCB(W, H); cf.encoding = 0u; cf.flags = 32u | 64u; cf.rimGain = 0.55f; cf.extra0 = 0.85f; cf.mvW = W; cf.mvH = H;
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
    const float v_far  = o1[(size_t(32) * W + 14) * 4u];
    if (!(v_move < v_stat) || std::fabs(v_far - v_stat) > 1e-3f) {
      std::printf("FAIL Test3 RimGuard static=%f moving=%f far18px=%f\n", v_stat, v_move, v_far);
      return 1;
    }
    std::printf("PASS Test3 Quarter-res RimBlur+4-10px guard+EdgeGuard (static=%.4f > moving=%.4f, far18px=%.4f)\n",
                v_stat, v_move, v_far);
  }

  // Test 4: Dual-UAV smooth proportional HUD blend on real DXGI_FORMAT_R8G8B8A8_UNORM.
  {
    if (!ctx.typed_uav_rgba8) {
      std::printf("FAIL Test4 WARP reported no UAV_TYPED_LOAD for R8G8B8A8_UNORM\n");
      return 1;
    }
    std::vector<uint8_t> hl(size_t(W) * H * 4u, 77);
    std::vector<uint8_t> bk(size_t(W) * H * 4u, 77);
    std::vector<float> nr_out(size_t(W) * H * 4u, 0.70f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        hl[i + 3] = bk[i + 3] = 255;
        nr_out[i + 3] = 1.f;
        // Opaque HUD square (diff > 0.05) -> keeps exact original 242.
        if (x >= 4 && x <= 10 && y >= 4 && y <= 10) { bk[i + 0] = bk[i + 1] = bk[i + 2] = 242; }
        // Translucent HUD edge pixel (diff = 7/255 = 0.0275 -> hudW ~ 0.49) -> smooth blend between NR(179) and orig(84).
        if (x == 20 && y == 20) { bk[i + 0] = bk[i + 1] = bk[i + 2] = 84; }
      }
    }
    auto t_hl = UploadRGBA8(ctx, W, H, hl, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto t_bk_srv = UploadRGBA8(ctx, W, H, bk, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto t_bk_uav = UploadRGBA8(ctx, W, H, bk, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_nr = UploadFP16(ctx, W, H, nr_out);
    auto t_enc = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_u0 = ctx.Tex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    Constants cb = BaseCB(W, H);
    cb.flags = 1u | 8u | 128u;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_encode.Get(), cb, t_enc.Get(), nullptr, t_hl.Get(), t_bk_srv.Get());
    ctx.Bar(t_enc.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Dispatch(ctx.pso_compose.Get(), cb, t_u0.Get(), t_bk_uav.Get(), t_enc.Get(), t_nr.Get());
    ctx.SubmitAndWait();

    auto u1 = ReadRGBA8(ctx, t_bk_uav.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const uint8_t u1_scn = u1[(size_t(40) * W + 40) * 4u];
    const uint8_t u1_hud = u1[(size_t(8) * W + 8) * 4u];
    const uint8_t u1_mid = u1[(size_t(20) * W + 20) * 4u];
    if (u1_scn < 170 || u1_hud != 242 || !(u1_mid > 105 && u1_mid < 160)) {
      std::printf("FAIL Test4 RGBA8 smooth HUD u1_scn=%u u1_hud=%u u1_mid=%u\n", u1_scn, u1_hud, u1_mid);
      return 1;
    }
    std::printf("PASS Test4 Dual-UAV smooth HUD on RGBA8_UNORM (scn=%u hud=%u mid=%u)\n", u1_scn, u1_hud, u1_mid);
  }

  // Test 5: SkinPost non-skin isolation + skin modification + 64x36 calibration tile population.
  {
    std::vector<float> orig(size_t(W) * H * 4u, 1.f);
    std::vector<float> cur(size_t(W) * H * 4u, 1.f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        if (x < 32) {
          // Left half: warm skin tone; NR shifted hue cooler so Skin Colours restores it.
          orig[i + 0] = 0.72f; orig[i + 1] = 0.50f; orig[i + 2] = 0.38f;
          cur[i + 0]  = 0.62f; cur[i + 1]  = 0.56f; cur[i + 2]  = 0.50f;
        } else {
          // Right half: blue sky (non-skin) must remain bit-exact.
          orig[i + 0] = 0.15f; orig[i + 1] = 0.45f; orig[i + 2] = 0.80f;
          cur[i + 0]  = 0.15f; cur[i + 1]  = 0.45f; cur[i + 2]  = 0.80f;
        }
      }
    }
    auto t_orig = UploadFP16(ctx, W, H, orig);
    auto t_cur = UploadFP16(ctx, W, H, cur);
    auto t_out = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_cal = ctx.Tex2D(64, 36, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Constants sk = {};
    sk.srcW = W; sk.srcH = H; sk.dstW = W; sk.dstH = H;
    sk.encoding = 1u; sk.flags = 1u | 64u;
    sk.gain = 1.f; sk.damp = 1.f; sk.keepColour = 1.f; sk.sharp = 0.5f;
    sk.mvH = 64u; sk.mvBaseX = 36u;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_skin_post.Get(), sk, t_out.Get(), t_cal.Get(), t_orig.Get(), t_cur.Get(), nullptr, nullptr, DXGI_FORMAT_R32_FLOAT);
    ctx.SubmitAndWait();
    auto out = ReadFP16(ctx, t_out.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto cal = ReadFP16(ctx, t_cal.Get(), 64, 36, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const size_t si = (size_t(32) * W + 16) * 4u;
    const size_t bi = (size_t(32) * W + 48) * 4u;
    const float skin_shift = std::fabs(out[si + 0] - cur[si + 0]);
    const float sky_err = std::max({std::fabs(out[bi + 0] - cur[bi + 0]),
                                    std::fabs(out[bi + 1] - cur[bi + 1]),
                                    std::fabs(out[bi + 2] - cur[bi + 2])});
    const float cal_r = cal[(size_t(18) * 64 + 16) * 4u];
    if (sky_err > 1e-3f || skin_shift < 0.02f || std::fabs(cal_r - 0.72f) > 0.01f) {
      std::printf("FAIL Test5 SkinPost sky_err=%f skin_shift=%f cal_r=%f\n", sky_err, skin_shift, cal_r);
      return 1;
    }
    std::printf("PASS Test5 SkinPost isolation (sky_err=%.6f skin_shift=%.4f cal_r=%.4f)\n", sky_err, skin_shift, cal_r);
  }

  // Test 6: CopyGuide copies MV & Depth verbatim and sanitizes NaN/Inf.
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
      std::printf("FAIL Test6 CopyGuide sanitization/copy\n");
      return 1;
    }
    std::printf("PASS Test6 CopyGuide MV+Depth & NaN/Inf sanitize\n");
  }

  // Test 7: Zero NaN/Inf across full pipeline on extreme inputs (SkinPost + ComposeFinish + Prism + CAS + Grade + Compare).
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
    auto t_sk  = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto t_out = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Constants cb = BaseCB(W, H);
    cb.flags = 1u | 16u | 64u;
    cb.sharp = 0.8f; cb.bright = 0.3f; cb.contrast = 0.4f; cb.sat = 0.5f; cb.warm = 0.2f;
    cb.lowLight = 0.35f; cb.keepColour = 0.7f; cb.compare = 0.5f;
    cb.extra0 = 0.85f; cb.extra1 = 0.75f; cb.extra2 = 0.85f; cb.extra3 = 0.50f;
    Constants sk = {};
    sk.srcW = W; sk.srcH = H; sk.dstW = W; sk.dstH = H;
    sk.encoding = 1u; sk.flags = 1u;
    sk.gain = 1.2f; sk.damp = 0.8f; sk.keepColour = 0.7f; sk.sharp = 0.6f;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_encode.Get(), cb, t_enc.Get(), nullptr, t_bad.Get());
    ctx.Bar(t_enc.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Dispatch(ctx.pso_skin_post.Get(), sk, t_sk.Get(), nullptr, t_enc.Get(), t_bad.Get(), nullptr, nullptr, DXGI_FORMAT_R32_FLOAT);
    ctx.Bar(t_sk.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ctx.Dispatch(ctx.pso_compose.Get(), cb, t_out.Get(), nullptr, t_enc.Get(), t_sk.Get());
    ctx.SubmitAndWait();
    auto out = ReadFP16(ctx, t_out.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (float v : out) {
      if (!std::isfinite(v)) { std::printf("FAIL Test7 non-finite output detected\n"); return 1; }
    }
    std::printf("PASS Test7 Zero NaN/Inf on extreme inputs (SkinPost+Prism+Guards+CAS+Grade+Compare)\n");
  }

  // Test 8: Prism vs Default measurable delta (>0.05 world, skin protected, <=1.0 gamut) on RGBA8, R10A2 (SDR), & FP16 (linear).
  {
    auto max_diff3 = [](float ar, float ag, float ab, float br, float bg, float bb) {
      return std::max({std::fabs(ar - br), std::fabs(ag - bg), std::fabs(ab - bb)});
    };

    // 8a: RGBA8_UNORM (encoding = 1, SDR)
    {
      std::vector<uint8_t> img(size_t(W) * H * 4u, 255);
      for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
          size_t i = (size_t(y) * W + x) * 4u;
          if (x < 32) { img[i + 0] = 71;  img[i + 1] = 122; img[i + 2] = 82; }   // world midtone (~0.28, 0.48, 0.32)
          else        { img[i + 0] = 184; img[i + 1] = 128; img[i + 2] = 97; }   // warm skin (~0.72, 0.50, 0.38)
        }
      }
      auto t_in = UploadRGBA8(ctx, W, H, img, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      auto t_enc = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      auto t_def = ctx.Tex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      auto t_pri = ctx.Tex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      Constants cb_def = BaseCB(W, H);
      cb_def.encoding = 1u; cb_def.flags = 1u;
      Constants cb_pri = cb_def;
      cb_pri.flags = 1u | 16u; cb_pri.extra1 = 0.75f;  // local_tone = 0.0 minimum Prism strength
      ctx.Begin();
      ctx.Dispatch(ctx.pso_encode.Get(), cb_def, t_enc.Get(), nullptr, t_in.Get());
      ctx.Bar(t_enc.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      ctx.Dispatch(ctx.pso_compose.Get(), cb_def, t_def.Get(), nullptr, t_enc.Get(), t_enc.Get());
      ctx.Dispatch(ctx.pso_compose.Get(), cb_pri, t_pri.Get(), nullptr, t_enc.Get(), t_enc.Get());
      ctx.SubmitAndWait();
      auto o_def = ReadRGBA8(ctx, t_def.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      auto o_pri = ReadRGBA8(ctx, t_pri.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const size_t wi = (size_t(32) * W + 16) * 4u;
      const size_t si = (size_t(32) * W + 48) * 4u;
      const float dw = max_diff3(o_pri[wi + 0] / 255.f, o_pri[wi + 1] / 255.f, o_pri[wi + 2] / 255.f,
                                 o_def[wi + 0] / 255.f, o_def[wi + 1] / 255.f, o_def[wi + 2] / 255.f);
      const float ds = max_diff3(o_pri[si + 0] / 255.f, o_pri[si + 1] / 255.f, o_pri[si + 2] / 255.f,
                                 o_def[si + 0] / 255.f, o_def[si + 1] / 255.f, o_def[si + 2] / 255.f);
      if (dw <= 0.05f || !(ds < dw)) {
        std::printf("FAIL Test8a RGBA8 Prism dw=%.4f ds=%.4f\n", dw, ds);
        return 1;
      }
      std::printf("PASS Test8a Prism RGBA8_UNORM (dw=%.4f > 0.05, skin ds=%.4f)\n", dw, ds);
    }

    // 8b: R10G10B10A2_UNORM (now SDR encoding = 1!)
    {
      std::vector<uint32_t> img(size_t(W) * H, 0u);
      for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
          img[size_t(y) * W + x] = (x < 32) ? PackR10A2(0.28f, 0.48f, 0.32f)
                                            : PackR10A2(0.72f, 0.50f, 0.38f);
        }
      }
      auto t_in = UploadR10A2(ctx, W, H, img, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      auto t_enc = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      auto t_def = ctx.Tex2D(W, H, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      auto t_pri = ctx.Tex2D(W, H, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      Constants cb_def = BaseCB(W, H);
      cb_def.encoding = 1u; cb_def.flags = 1u;
      Constants cb_pri = cb_def;
      cb_pri.flags = 1u | 16u; cb_pri.extra1 = 0.75f;
      ctx.Begin();
      ctx.Dispatch(ctx.pso_encode.Get(), cb_def, t_enc.Get(), nullptr, t_in.Get());
      ctx.Bar(t_enc.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      ctx.Dispatch(ctx.pso_compose.Get(), cb_def, t_def.Get(), nullptr, t_enc.Get(), t_enc.Get());
      ctx.Dispatch(ctx.pso_compose.Get(), cb_pri, t_pri.Get(), nullptr, t_enc.Get(), t_enc.Get());
      ctx.SubmitAndWait();
      auto o_def = ReadR10A2(ctx, t_def.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      auto o_pri = ReadR10A2(ctx, t_pri.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const size_t wi = (size_t(32) * W + 16) * 4u;
      const size_t si = (size_t(32) * W + 48) * 4u;
      const float dw = max_diff3(o_pri[wi + 0], o_pri[wi + 1], o_pri[wi + 2], o_def[wi + 0], o_def[wi + 1], o_def[wi + 2]);
      const float ds = max_diff3(o_pri[si + 0], o_pri[si + 1], o_pri[si + 2], o_def[si + 0], o_def[si + 1], o_def[si + 2]);
      if (dw <= 0.05f || !(ds < dw)) {
        std::printf("FAIL Test8b R10A2 Prism dw=%.4f ds=%.4f\n", dw, ds);
        return 1;
      }
      std::printf("PASS Test8b Prism R10G10B10A2_UNORM SDR (dw=%.4f > 0.05, skin ds=%.4f)\n", dw, ds);
    }

    // 8c: R16G16B16A16_FLOAT (linear encoding = 0)
    {
      std::vector<float> img(size_t(W) * H * 4u, 1.f);
      for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
          size_t i = (size_t(y) * W + x) * 4u;
          if (x < 32) { img[i + 0] = 0.14f; img[i + 1] = 0.28f; img[i + 2] = 0.48f; }
          else        { img[i + 0] = 0.48f; img[i + 1] = 0.22f; img[i + 2] = 0.12f; }
        }
      }
      auto t_in = UploadFP16(ctx, W, H, img);
      auto t_def = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      auto t_pri = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      Constants cb_def = BaseCB(W, H);
      cb_def.encoding = 0u; cb_def.flags = 0u;
      Constants cb_pri = cb_def;
      cb_pri.flags = 16u; cb_pri.extra1 = 0.75f;
      ctx.Begin();
      ctx.Dispatch(ctx.pso_compose.Get(), cb_def, t_def.Get(), nullptr, t_in.Get(), t_in.Get());
      ctx.Dispatch(ctx.pso_compose.Get(), cb_pri, t_pri.Get(), nullptr, t_in.Get(), t_in.Get());
      ctx.SubmitAndWait();
      auto o_def = ReadFP16(ctx, t_def.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      auto o_pri = ReadFP16(ctx, t_pri.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const size_t wi = (size_t(32) * W + 16) * 4u;
      const size_t si = (size_t(32) * W + 48) * 4u;
      const float dw = max_diff3(o_pri[wi + 0], o_pri[wi + 1], o_pri[wi + 2], o_def[wi + 0], o_def[wi + 1], o_def[wi + 2]);
      const float ds = max_diff3(o_pri[si + 0], o_pri[si + 1], o_pri[si + 2], o_def[si + 0], o_def[si + 1], o_def[si + 2]);
      const float mx = std::max({o_pri[wi + 0], o_pri[wi + 1], o_pri[wi + 2], o_pri[si + 0], o_pri[si + 1], o_pri[si + 2]});
      if (dw <= 0.05f || !(ds < dw) || mx > 1.001f) {
        std::printf("FAIL Test8c FP16 Prism dw=%.4f ds=%.4f mx=%.4f\n", dw, ds, mx);
        return 1;
      }
      std::printf("PASS Test8c Prism R16G16B16A16_FLOAT linear (dw=%.4f > 0.05, skin ds=%.4f, mx=%.4f)\n", dw, ds, mx);
    }
  }

  // Test 9: ComposeFinish 14x14 LDS CAS matches scalar reference (max_err < 1e-3, zero NaN/Inf).
  {
    std::vector<float> img(size_t(W) * H * 4u, 1.f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        img[i + 0] = XMConvertHalfToFloat(XMConvertFloatToHalf(0.10f + 0.80f * float((x * 7u + y * 13u) % 17u) / 16.f));
        img[i + 1] = XMConvertHalfToFloat(XMConvertFloatToHalf(0.15f + 0.70f * float((x * 3u + y * 11u) % 13u) / 12.f));
        img[i + 2] = XMConvertHalfToFloat(XMConvertFloatToHalf(0.20f + 0.60f * float((x * 5u + y * 9u) % 11u) / 10.f));
      }
    }
    auto t_in = UploadFP16(ctx, W, H, img);
    auto t_out = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Constants cb = BaseCB(W, H);
    cb.encoding = 0u; cb.flags = 1u; cb.sharp = 0.75f;
    ctx.Begin();
    ctx.Dispatch(ctx.pso_compose.Get(), cb, t_out.Get(), nullptr, t_in.Get(), t_in.Get(), nullptr, nullptr,
                 DXGI_FORMAT_R16G16_FLOAT, (W + 13u) / 14u, (H + 13u) / 14u);
    ctx.SubmitAndWait();
    auto out = ReadFP16(ctx, t_out.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    float max_err = 0.f;
    const float kScale = -0.2f * cb.sharp;
    auto tap = [&](int x, int y, int c) -> float {
      const uint32_t cx = static_cast<uint32_t>(std::clamp(x, 0, int(W) - 1));
      const uint32_t cy = static_cast<uint32_t>(std::clamp(y, 0, int(H) - 1));
      return img[(size_t(cy) * W + cx) * 4u + static_cast<size_t>(c)];
    };
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        for (int c = 0; c < 3; ++c) {
          const float v = out[(size_t(y) * W + x) * 4u + static_cast<size_t>(c)];
          if (!std::isfinite(v)) { std::printf("FAIL Test9 non-finite CAS output\n"); return 1; }
          const float vc = tap(int(x), int(y), c);
          const float vn = tap(int(x), int(y) - 1, c);
          const float vs = tap(int(x), int(y) + 1, c);
          const float vw = tap(int(x) - 1, int(y), c);
          const float ve = tap(int(x) + 1, int(y), c);
          const float mn = std::min({vc, vn, vs, vw, ve});
          const float mx = std::max({vc, vn, vs, vw, ve});
          const float amp = std::sqrt(std::clamp(std::min(mn, 1.f - mx) / std::max(mx, 1e-4f), 0.f, 1.f));
          const float k = amp * kScale;
          const float ref = std::clamp((vc + (vn + vs + vw + ve) * k) / (1.f + 4.f * k), 0.f, 1.f);
          max_err = std::max(max_err, std::fabs(v - ref));
        }
      }
    }
    if (max_err >= 1e-3f) {
      std::printf("FAIL Test9 14x14 LDS CAS max_err=%f\n", max_err);
      return 1;
    }
    std::printf("PASS Test9 ComposeFinish 14x14 LDS CAS scalar parity (max_err=%.6f)\n", max_err);
  }

  // Test 10: HostResolve [numthreads(16,16,1)] clean at 0.90x, 0.85x, 0.67x scales.
  {
    constexpr float kScales[3] = {0.90f, 0.85f, 0.67f};
    std::vector<float> p_full(size_t(W) * H * 4u, 1.f);
    for (uint32_t y = 0; y < H; ++y) {
      for (uint32_t x = 0; x < W; ++x) {
        size_t i = (size_t(y) * W + x) * 4u;
        const float v = x < W / 2 ? 0.12f : 0.85f;
        p_full[i + 0] = p_full[i + 1] = p_full[i + 2] = v;
      }
    }
    auto t_pf = UploadFP16(ctx, W, H, p_full);
    for (float sc : kScales) {
      const uint32_t lw = std::max(16u, (static_cast<uint32_t>(std::lround(float(W) * sc)) + 1u) & ~1u);
      const uint32_t lh = std::max(16u, (static_cast<uint32_t>(std::lround(float(H) * sc)) + 1u) & ~1u);
      std::vector<float> p_low(size_t(lw) * lh * 4u, 1.f);
      std::vector<float> n_low(size_t(lw) * lh * 4u, 1.f);
      for (uint32_t y = 0; y < lh; ++y) {
        for (uint32_t x = 0; x < lw; ++x) {
          size_t i = (size_t(y) * lw + x) * 4u;
          const float v = x < lw / 2 ? 0.12f : 0.85f;
          const float r = x < lw / 2 ? 0.04f : 0.15f;
          p_low[i + 0] = p_low[i + 1] = p_low[i + 2] = v;
          n_low[i + 0] = n_low[i + 1] = n_low[i + 2] = v + r;
        }
      }
      auto t_pl = UploadFP16(ctx, lw, lh, p_low);
      auto t_nl = UploadFP16(ctx, lw, lh, n_low);
      auto t_hr = ctx.Tex2D(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const float t_sc = std::clamp((sc - 0.5f) / 0.5f, 0.f, 1.f);
      const float sig = 0.020f - 0.008f * (t_sc * t_sc * t_sc);
      Constants cb_hr = BaseCB(W, H);
      cb_hr.srcW = lw; cb_hr.srcH = lh;
      cb_hr.negInvSigRgb2 = -0.5f * (1.f / 3.f) * kLog2E / (sig * sig);
      ctx.Begin();
      ctx.Dispatch(ctx.pso_resolve.Get(), cb_hr, t_hr.Get(), nullptr, t_pf.Get(), t_pl.Get(), t_nl.Get(),
                   nullptr, DXGI_FORMAT_R16G16_FLOAT, (W + 15u) / 16u, (H + 15u) / 16u);
      ctx.SubmitAndWait();
      auto out = ReadFP16(ctx, t_hr.Get(), W, H, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      for (float v : out) {
        if (!std::isfinite(v)) { std::printf("FAIL Test10 non-finite HostResolve at %.2fx\n", sc); return 1; }
      }
      const float lv = out[(size_t(H / 2) * W + (W / 2 - 2)) * 4u];
      const float rv = out[(size_t(H / 2) * W + (W / 2 + 2)) * 4u];
      if (std::fabs(lv - 0.16f) >= 0.02f || std::fabs(rv - 1.00f) >= 0.02f) {
        std::printf("FAIL Test10 HostResolve %.2fx (%ux%u) lv=%.4f rv=%.4f\n", sc, lw, lh, lv, rv);
        return 1;
      }
      std::printf("PASS Test10 HostResolve %.2fx (%ux%u, lv=%.4f rv=%.4f)\n", sc, lw, lh, lv, rv);
    }
  }

  std::printf("ALL QCN v0.4.0 D3D12 WARP TESTS PASSED\n");
  return 0;
} catch (...) {
  return 1;
}
