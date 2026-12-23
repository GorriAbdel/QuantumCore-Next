#pragma once
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <utility>
#include <vector>

namespace qcn::dx12 {

// Verifies two COM interfaces (e.g. a ReShade-wrapped proxy and a native ID3D12Device) share the exact same underlying GPU object.
bool VerifySameUnderlying(ID3D12Object* a, ID3D12Object* b);
// Stores/reads a CPU-side uint64 identity tag on a D3D12 object without holding any COM reference (resize-safe).
bool SetObjectTag(ID3D12Object* obj, uint64_t tag);
bool GetObjectTag(ID3D12Object* obj, uint64_t& out_tag);

struct ProxyPair {
  ID3D12Device* device = nullptr;
  ID3D12CommandQueue* queue = nullptr;
  bool device_wrapped = false;
  bool queue_wrapped = false;
};

// Resolves ReShade's D3D12 wrapper pointers from its api::device / api::command_queue handles so
// descriptor heaps created on our device match ReShade-proxied command lists. Falls back to native.
ProxyPair ResolveReShadeProxy(const void* api_device, ID3D12Device* native_device,
                              const void* api_queue, ID3D12CommandQueue* native_queue);
void InvalidateProxyCache();

bool IsCopyableFormat(DXGI_FORMAT fmt);
DXGI_FORMAT TypedViewFormat(DXGI_FORMAT fmt);
bool IsHdrFormat(DXGI_FORMAT fmt);

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to);
void UavBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* res);

Microsoft::WRL::ComPtr<ID3D12Resource> CreateTex2D(ID3D12Device* device, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                                                   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial,
                                                   const wchar_t* name = nullptr);

class ResourceGraveyard {
 public:
  void Retire(Microsoft::WRL::ComPtr<ID3D12Resource> res, uint32_t frames = 16);
  void Tick();
  void Clear();
 private:
  std::vector<std::pair<uint32_t, Microsoft::WRL::ComPtr<ID3D12Resource>>> items_;
};

class DescriptorRing {
 public:
  bool Init(ID3D12Device* device, uint32_t capacity);
  void Reset();
  uint32_t AllocateBlock(uint32_t count);
  ID3D12DescriptorHeap* Heap() const { return heap_.Get(); }
  D3D12_CPU_DESCRIPTOR_HANDLE Cpu(uint32_t index) const;
  D3D12_GPU_DESCRIPTOR_HANDLE Gpu(uint32_t index) const;
 private:
  Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
  uint32_t capacity_ = 0;
  uint32_t cursor_ = 0;
  uint32_t stride_ = 0;
};

}  // namespace qcn::dx12
