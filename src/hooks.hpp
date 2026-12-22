#pragma once
#include <d3d12.h>
#include <cstdint>
#include <string>

namespace qcn::hooks {

void Install();
void Remove();
void OnDestroyDevice(ID3D12Device* native_device);

// Called from ReShade present event (resolves ReShade proxy device/queue, skips when Before-FG owns frames).
void OnPresent(const void* api_device, ID3D12Device* native_device,
               const void* api_queue, ID3D12CommandQueue* native_queue,
               ID3D12Resource* backbuffer);

std::string ActiveRoute();

}  // namespace qcn::hooks
