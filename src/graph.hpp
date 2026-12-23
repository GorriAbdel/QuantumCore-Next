#pragma once
#include <d3d12.h>
#include <cstdint>

namespace qcn::graph {

struct GuideInput {
  ID3D12Resource* motion = nullptr;   // SRV in NON_PIXEL_SHADER_RESOURCE
  uint32_t mv_x = 0, mv_y = 0, mv_w = 0, mv_h = 0;
  float mv_scale_x = 1.f, mv_scale_y = 1.f;
  ID3D12Resource* depth = nullptr;    // SRV in NON_PIXEL_SHADER_RESOURCE
  uint32_t d_x = 0, d_y = 0, d_w = 0, d_h = 0;
  bool depth_inverted = false;
  bool reset = false;
  bool low_res_mv = false;
  float jitter_x = 0.f;
  float jitter_y = 0.f;
};

struct GraphStatus {
  bool active = false;
  int passes = 0;
  uint32_t width = 0, height = 0;
  uint32_t pass_w[3] = {};
  uint32_t pass_h[3] = {};
  bool has_guides = false;
  uint32_t mv_w = 0, mv_h = 0;
};

bool Init(ID3D12Device* device);
bool MatchesDevice(ID3D12Device* device);
void Shutdown(ID3D12Device* device);

// Zero-barrier SRV->UAV copy for game-owned motion vectors (is_depth=false) or depth (is_depth=true).
// `dst_uav` MUST be in UNORDERED_ACCESS; `src_srv` is read directly without mutating its state.
bool CopyGuide(ID3D12GraphicsCommandList* list, ID3D12Device* device,
               ID3D12Resource* src_srv, ID3D12Resource* dst_uav,
               uint32_t w, uint32_t h, bool is_depth);

// Executes full QuantumCore-Next pipeline:
// Encode -> Pass 1 -> Passes 2..N (Shrink + NR + HostResolve w/ Pass Damping) -> RimBlur (H+V) -> RimFix -> ComposeFinish.
// `input_srv` MUST be readable as NON_PIXEL_SHADER_RESOURCE (caller handles CopyResource when source is COPY_SOURCE).
// `output_uav` MUST be in UNORDERED_ACCESS and match (w, h, fmt).
bool Execute(ID3D12GraphicsCommandList* list, ID3D12Device* device,
             ID3D12Resource* input_srv, ID3D12Resource* output_uav,
             uint32_t w, uint32_t h, DXGI_FORMAT fmt, const GuideInput& guides);

GraphStatus GetStatus();

}  // namespace qcn::graph
