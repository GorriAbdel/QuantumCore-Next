#include "dx12_util.hpp"

#include <Windows.h>
#include <wrl/client.h>

#include <mutex>

namespace qcn::dx12 {
namespace {

// {7D5F24B1-4C8E-4E93-A811-2D31B629E4F7}
constexpr GUID kIdentityGuid = {0x7d5f24b1, 0x4c8e, 0x4e93, {0xa8, 0x11, 0x2d, 0x31, 0xb6, 0x29, 0xe4, 0xf7}};
// {92A4C713-6E1F-4B58-9C3D-48E7A120D5B6}
constexpr GUID kTagGuid = {0x92a4c713, 0x6e1f, 0x4b58, {0x9c, 0x3d, 0x48, 0xe7, 0xa1, 0x20, 0xd5, 0xb6}};
std::mutex g_identity_mutex;
std::mutex g_proxy_cache_mutex;
bool g_proxy_cached = false;
const void* g_cached_api_dev = nullptr;
ID3D12Device* g_cached_native_dev = nullptr;
const void* g_cached_api_q = nullptr;
ID3D12CommandQueue* g_cached_native_q = nullptr;
ProxyPair g_cached_pair;

bool IsReadableMemory(const void* ptr, size_t bytes) {
  if (ptr == nullptr) return false;
  const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
  if (addr < 0x10000u || (addr & (alignof(void*) - 1u)) != 0u) return false;
  MEMORY_BASIC_INFORMATION mbi = {};
  if (VirtualQuery(ptr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
  if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) != 0u) return false;
  const DWORD prot = mbi.Protect & 0xFFu;
  const bool readable = prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
                        prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
  if (!readable) return false;
  const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
  return end >= addr && (end - addr) >= bytes;
}

HMODULE ModuleFromAddr(const void* addr) {
  HMODULE mod = nullptr;
  if (!addr) return nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(addr), &mod)) {
    return nullptr;
  }
  return mod;
}

bool SameVtableModule(const void* obj, HMODULE expected_mod) {
  if (!expected_mod || !IsReadableMemory(obj, sizeof(void*))) return false;
  void* const* vtbl = *reinterpret_cast<void* const* const*>(obj);
  if (!IsReadableMemory(vtbl, sizeof(void*) * 3u)) return false;
  return ModuleFromAddr(vtbl[0]) == expected_mod;
}

}  // namespace

bool VerifySameUnderlying(ID3D12Object* a, ID3D12Object* b) {
  if (a == nullptr || b == nullptr) return false;
  if (a == b) return true;
  std::scoped_lock lock(g_identity_mutex);
  const uint64_t token = reinterpret_cast<uintptr_t>(a) ^ 0x51434E4558543031ULL;
  if (FAILED(a->SetPrivateData(kIdentityGuid, sizeof(token), &token))) return false;
  uint64_t readback = 0;
  UINT sz = sizeof(readback);
  const HRESULT hr = b->GetPrivateData(kIdentityGuid, &sz, &readback);
  a->SetPrivateData(kIdentityGuid, 0, nullptr);
  return SUCCEEDED(hr) && sz == sizeof(readback) && readback == token;
}

bool SetObjectTag(ID3D12Object* obj, uint64_t tag) {
  if (obj == nullptr) return false;
  return SUCCEEDED(obj->SetPrivateData(kTagGuid, sizeof(tag), &tag));
}

bool GetObjectTag(ID3D12Object* obj, uint64_t& out_tag) {
  out_tag = 0;
  if (obj == nullptr) return false;
  UINT sz = sizeof(out_tag);
  return SUCCEEDED(obj->GetPrivateData(kTagGuid, &sz, &out_tag)) && sz == sizeof(out_tag);
}

ProxyPair ResolveReShadeProxy(const void* api_device, ID3D12Device* native_device,
                              const void* api_queue, ID3D12CommandQueue* native_queue) {
  using Microsoft::WRL::ComPtr;
  {
    std::scoped_lock lock(g_proxy_cache_mutex);
    if (g_proxy_cached && api_device == g_cached_api_dev && native_device == g_cached_native_dev &&
        api_queue == g_cached_api_q && native_queue == g_cached_native_q) {
      return g_cached_pair;
    }
  }
  ProxyPair out;
  out.device = native_device;
  out.queue = native_queue;
  if (!api_device || !native_device || !IsReadableMemory(api_device, sizeof(void*))) return out;
  void* const* api_vtbl = *reinterpret_cast<void* const* const*>(api_device);
  if (!IsReadableMemory(api_vtbl, sizeof(void*))) return out;
  HMODULE rs_mod = ModuleFromAddr(api_vtbl[0]);
  if (!rs_mod) return out;

  const void* cand_dev = reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(api_device) - sizeof(void*));
  ComPtr<ID3D12Device> qi_dev;
  if (SameVtableModule(cand_dev, rs_mod)) {
    if (SUCCEEDED(reinterpret_cast<IUnknown*>(const_cast<void*>(cand_dev))->QueryInterface(IID_PPV_ARGS(&qi_dev))) &&
        qi_dev && qi_dev.Get() != native_device && SameVtableModule(qi_dev.Get(), rs_mod) &&
        VerifySameUnderlying(native_device, qi_dev.Get())) {
      out.device = qi_dev.Get();
      out.device_wrapped = true;
    }
  }

  if (api_queue && native_queue) {
    const void* cand_q = reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(api_queue) - sizeof(void*));
    ComPtr<ID3D12CommandQueue> qi_q;
    if (SameVtableModule(cand_q, rs_mod)) {
      if (SUCCEEDED(reinterpret_cast<IUnknown*>(const_cast<void*>(cand_q))->QueryInterface(IID_PPV_ARGS(&qi_q))) &&
          qi_q && qi_q.Get() != native_queue && SameVtableModule(qi_q.Get(), rs_mod) &&
          VerifySameUnderlying(native_queue, qi_q.Get())) {
        ComPtr<ID3D12Device> q_dev;
        const bool dev_match = SUCCEEDED(qi_q->GetDevice(IID_PPV_ARGS(&q_dev))) && q_dev &&
                               (!out.device_wrapped || q_dev.Get() == out.device);
        if (dev_match) {
          out.queue = qi_q.Get();
          out.queue_wrapped = true;
        }
      }
    }
  }
  {
    std::scoped_lock lock(g_proxy_cache_mutex);
    g_proxy_cached = true;
    g_cached_api_dev = api_device;
    g_cached_native_dev = native_device;
    g_cached_api_q = api_queue;
    g_cached_native_q = native_queue;
    g_cached_pair = out;
  }
  return out;
}

void InvalidateProxyCache() {
  std::scoped_lock lock(g_proxy_cache_mutex);
  g_proxy_cached = false;
  g_cached_api_dev = nullptr;
  g_cached_native_dev = nullptr;
  g_cached_api_q = nullptr;
  g_cached_native_q = nullptr;
  g_cached_pair = {};
}

bool IsCopyableFormat(DXGI_FORMAT fmt) {
  switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      return true;
    default:
      return false;
  }
}

DXGI_FORMAT TypedViewFormat(DXGI_FORMAT fmt) {
  switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return fmt;
  }
}

bool IsHdrFormat(DXGI_FORMAT fmt) {
  return fmt == DXGI_FORMAT_R16G16B16A16_FLOAT || fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
         fmt == DXGI_FORMAT_R10G10B10A2_UNORM || fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS;
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  if (list == nullptr || res == nullptr || from == to) return;
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
  list->ResourceBarrier(1, &b);
}

void UavBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* res) {
  if (list == nullptr) return;
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  b.UAV.pResource = res;
  list->ResourceBarrier(1, &b);
}

Microsoft::WRL::ComPtr<ID3D12Resource> CreateTex2D(ID3D12Device* device, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                                                   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial,
                                                   const wchar_t* name) {
  Microsoft::WRL::ComPtr<ID3D12Resource> res;
  if (device == nullptr || w == 0 || h == 0) return res;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w;
  d.Height = h;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = fmt;
  d.SampleDesc = {1, 0};
  d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  d.Flags = flags;
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  if (SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initial, nullptr, IID_PPV_ARGS(&res))) && name) {
    res->SetName(name);
  }
  return res;
}

void ResourceGraveyard::Retire(Microsoft::WRL::ComPtr<ID3D12Resource> res, uint32_t frames) {
  if (res) items_.emplace_back(frames, std::move(res));
}

void ResourceGraveyard::Tick() {
  std::erase_if(items_, [](auto& entry) { return entry.first == 0 || --entry.first == 0; });
}

void ResourceGraveyard::Clear() {
  items_.clear();
}

bool DescriptorRing::Init(ID3D12Device* device, uint32_t capacity) {
  heap_.Reset();
  capacity_ = capacity;
  cursor_ = 0;
  if (device == nullptr || capacity == 0) return false;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hd.NumDescriptors = capacity;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) return false;
  stride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  return true;
}

void DescriptorRing::Reset() {
  heap_.Reset();
  capacity_ = 0;
  cursor_ = 0;
  stride_ = 0;
}

uint32_t DescriptorRing::AllocateBlock(uint32_t count) {
  if (capacity_ == 0 || count > capacity_) return 0;
  if (cursor_ + count > capacity_) cursor_ = 0;
  const uint32_t start = cursor_;
  cursor_ += count;
  return start;
}

D3D12_CPU_DESCRIPTOR_HANDLE DescriptorRing::Cpu(uint32_t index) const {
  auto h = heap_->GetCPUDescriptorHandleForHeapStart();
  h.ptr += static_cast<SIZE_T>(index) * stride_;
  return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE DescriptorRing::Gpu(uint32_t index) const {
  auto h = heap_->GetGPUDescriptorHandleForHeapStart();
  h.ptr += static_cast<UINT64>(index) * stride_;
  return h;
}

}  // namespace qcn::dx12
