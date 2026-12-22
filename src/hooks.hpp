#pragma once
#include <d3d12.h>
#include <cstdint>
#include <string>

namespace qcn::hooks {

void Install();
void Remove();
void OnDestroyDevice(ID3D12Device* device);

// Called from ReShade present event (Path C fallback, or copies g_fg_target when Before-FG already evaluated this frame).
void OnPresent(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* backbuffer);

std::string ActiveRoute();

}  // namespace qcn::hooks
