#include "dx12_util.hpp"

#include <mutex>

namespace qcn::dx12 {
namespace {

// {7D5F24B1-4C8E-4E93-A811-2D31B629E4F7}
constexpr GUID kIdentityGuid = {0x7d5f24b1, 0x4c8e, 0x4e93, {0xa8, 0x11, 0x2d, 0x31, 0xb6, 0x29, 0xe4, 0xf7}};
// {92A4C713-6E1F-4B58-9C3D-48E7A120D5B6}
constexpr GUID kTagGuid = {0x92a4c713, 0x6e1f, 0x4b58, {0x9c, 0x3d, 0x48, 0xe7, 0xa1, 0x20, 0xd5, 0xb6}};
std::mutex g_identity_mutex;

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
