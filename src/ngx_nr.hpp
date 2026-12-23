#pragma once
#include <d3d12.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_params.h>

#include <cstdint>
#include <string>

namespace qcn::ngx {

enum class State { Unloaded, Loaded, Bound, Failed };

bool EnsureLoadedAndBound(ID3D12Device* device);
void ResetDevice(ID3D12Device* device);
State GetState();
const std::string& FailureReason();
ID3D12Device* BoundDevice();

NVSDK_NGX_Parameter* AllocateParameters();
void DestroyParameters(NVSDK_NGX_Parameter* params);
NVSDK_NGX_Result CreateNrFeature(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out_handle);
NVSDK_NGX_Result EvaluateNrFeature(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params);
NVSDK_NGX_Result ReleaseNrFeature(NVSDK_NGX_Handle* handle);

namespace keys {
inline constexpr char NGX_WIDTH[] = "Width";
inline constexpr char NGX_HEIGHT[] = "Height";
inline constexpr char NGX_OUT_WIDTH[] = "OutWidth";
inline constexpr char NGX_OUT_HEIGHT[] = "OutHeight";
inline constexpr char WIDTH[] = "DLSSNR.Width";
inline constexpr char HEIGHT[] = "DLSSNR.Height";
inline constexpr char INPUT_WIDTH[] = "DLSSNR.InputWidth";
inline constexpr char INPUT_HEIGHT[] = "DLSSNR.InputHeight";
inline constexpr char OUTPUT_WIDTH[] = "DLSSNR.OutputWidth";
inline constexpr char OUTPUT_HEIGHT[] = "DLSSNR.OutputHeight";
inline constexpr char OUTPUT_DOT_WIDTH[] = "DLSSNR.Output.Width";
inline constexpr char OUTPUT_DOT_HEIGHT[] = "DLSSNR.Output.Height";
inline constexpr char PRESET[] = "DLSSNR.Hint.Render.Preset";
inline constexpr char PERF_QUALITY[] = "PerfQualityValue";
inline constexpr char SCALING_RATIO_CALLBACK[] = "DLSSNR.ScalingRatioCallback";
inline constexpr char SCALING_RATIO[] = "DLSSNR.ScalingRatio";
inline constexpr char SCALE[] = "DLSSNR.Scale";
inline constexpr char UPSCALING[] = "DLSSNR.Upscaling";
inline constexpr char CREATION_NODE_MASK[] = "CreationNodeMask";
inline constexpr char VISIBILITY_NODE_MASK[] = "VisibilityNodeMask";
inline constexpr char COLOR[] = "DLSSNR.Color";
inline constexpr char COLOR_X[] = "DLSSNR.ColorSubrectBaseX";
inline constexpr char COLOR_Y[] = "DLSSNR.ColorSubrectBaseY";
inline constexpr char COLOR_W[] = "DLSSNR.ColorSubrectWidth";
inline constexpr char COLOR_H[] = "DLSSNR.ColorSubrectHeight";
inline constexpr char OUTPUT[] = "DLSSNR.Output";
inline constexpr char OUTPUT_X[] = "DLSSNR.OutputSubrectBaseX";
inline constexpr char OUTPUT_Y[] = "DLSSNR.OutputSubrectBaseY";
inline constexpr char OUTPUT_W[] = "DLSSNR.OutputSubrectWidth";
inline constexpr char OUTPUT_H[] = "DLSSNR.OutputSubrectHeight";
inline constexpr char MVEC[] = "DLSSNR.MVec";
inline constexpr char MVEC_X[] = "DLSSNR.MVecSubrectBaseX";
inline constexpr char MVEC_Y[] = "DLSSNR.MVecSubrectBaseY";
inline constexpr char MVEC_W[] = "DLSSNR.MVecSubrectWidth";
inline constexpr char MVEC_H[] = "DLSSNR.MVecSubrectHeight";
inline constexpr char MVEC_SCALE_X[] = "DLSSNR.MVecScaleX";
inline constexpr char MVEC_SCALE_Y[] = "DLSSNR.MVecScaleY";
inline constexpr char DEPTH[] = "DLSSNR.Depth";
inline constexpr char DEPTH_X[] = "DLSSNR.DepthSubrectBaseX";
inline constexpr char DEPTH_Y[] = "DLSSNR.DepthSubrectBaseY";
inline constexpr char DEPTH_W[] = "DLSSNR.DepthSubrectWidth";
inline constexpr char DEPTH_H[] = "DLSSNR.DepthSubrectHeight";
inline constexpr char DEPTH_INVERTED[] = "DLSSNR.DepthInverted";
inline constexpr char INTENSITY[] = "DLSSNR.Intensity";
inline constexpr char LOCAL_TONE[] = "DLSSNR.LocalToneStrength";
inline constexpr char LOCAL_STRUCTURE[] = "DLSSNR.LocalStructureStrength";
inline constexpr char SKIN_STRUCTURE[] = "DLSSNR.SkinStructureStrength";
inline constexpr char STYLE[] = "DLSSNR.Style";
inline constexpr char RESET[] = "DLSSNR.Reset";
inline constexpr char ENABLED[] = "DLSSNR.Enabled";
inline constexpr char USE_AUTO_MASK[] = "DLSSNR.UseAutoMask";
inline constexpr char UI_CORRECTION[] = "DLSSNR.UICorrection";
inline constexpr char JITTER_X[] = "DLSSNR.JitterOffsetX";
inline constexpr char JITTER_Y[] = "DLSSNR.JitterOffsetY";
inline constexpr char NGX_JITTER_X[] = "Jitter.Offset.X";
inline constexpr char NGX_JITTER_Y[] = "Jitter.Offset.Y";
}  // namespace keys

}  // namespace qcn::ngx
