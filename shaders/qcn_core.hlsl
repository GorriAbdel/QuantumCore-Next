// QuantumCore-Next v0.4.0 core compute kernels (SM 6.0, DXC -WX -O3).
// Direct SDR (zero COMPRESS), OptiScaler HostResolve w/ Lighting/Detail split,
// quarter-res RimBlur, optional SkinPost (mask, curved-surface depth check,
// Skin Light/Detail, R11 linear Skin Colours, golden-angle Skin Scatter, calibration tile),
// fused ComposeFinish (4px/10px moving-border rim guard, Live Flow 5-tap EdgeGuard,
// low-light shadow denoise, Keep Colours, Near-Black/Highlight Guards, single PrismFinish,
// 16x16 LDS CAS, Grade, Compare Split, smooth proportional Dual-UAV HUD preserve).

#define QCN_ROOT \
  "RootConstants(num32BitConstants=32, b0), " \
  "DescriptorTable(UAV(u0, numDescriptors=2)), " \
  "DescriptorTable(SRV(t0, numDescriptors=4)), " \
  "StaticSampler(s0, filter=FILTER_MIN_MAG_LINEAR_MIP_POINT, " \
  "addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP)"

cbuffer QcnCB : register(b0) {
  uint  srcW;
  uint  srcH;
  uint  dstW;
  uint  dstH;
  uint  mvW;            // SkinPost: depthStep
  uint  mvH;            // SkinPost: calW (64)
  uint  encoding;       // 0 linear HDR, 1 sRGB SDR
  uint  flags;          // Per-kernel flags (documented above each kernel)
  float gain;           // Compose: >=1.0 excess intensity | SkinPost: skinLight
  float damp;           // HostResolve: 1.0 full power | SkinPost: skinDetail
  float rimGain;        // Compose: max moving-border rim suppression (0.55)
  float compare;        // Compose: split divider 0..1 (0 = off)
  float lowLight;       // Compose: low-light shadow denoise max strength (0.35)
  float keepColour;     // Compose: Keep Colours (0..1) | SkinPost: skinColours (0..1)
  float sharp;          // Compose: 10x10 LDS CAS (0..1) | SkinPost: skinScatter (0..1)
  float bright;         // Compose: Grade bright (-1..1) | SkinPost: hueLo (deg)
  float contrast;       // Compose: Grade contrast (-1..1) | SkinPost: hueHi (deg)
  float sat;            // Compose: Grade sat (-1..1) | SkinPost: satLo
  float warm;           // Compose: Grade warm (-1..1) | SkinPost: satHi
  float negInvSigRgb2;  // HostResolve: -0.5*(1/3)*log2(e)/(sigmaRgb^2)
  float negInvSigXy2;   // HostResolve: -0.5*log2(e)/(sigmaXy^2)
  float rimSigmaR;      // RimBlur: cross-bilateral luma sigma (0.06)
  int   rimRadius;      // RimBlur: radius (4 at quarter-res = 16px at 4K)
  int   rimStep;        // RimBlur: step (1)
  float mvScaleX;       // Compose: MV scale X to output pixels
  float mvScaleY;       // Compose: MV scale Y to output pixels
  uint  mvBaseX;        // Compose: MV subrect X | SkinPost: calH (36)
  uint  mvBaseY;        // Compose: MV subrect Y | SkinPost: depthInverted (0|1)
  float extra0;         // Compose: edgeGuard | HostResolve: passLight | SkinPost: d_x
  float extra1;         // Compose: prismStrength | HostResolve: passDetail | SkinPost: d_y
  float extra2;         // Compose: guardNearBlack | HostResolve: passDensity | SkinPost: d_w
  float extra3;         // Compose: guardHighlight | SkinPost: d_h
};

RWTexture2D<float4> gOut0 : register(u0);
RWTexture2D<float4> gOut1 : register(u1);

Texture2D<float4> gIn0 : register(t0);
Texture2D<float4> gIn1 : register(t1);
Texture2D<float4> gIn2 : register(t2);
Texture2D<float4> gIn3 : register(t3);

SamplerState gLin : register(s0);

static const float3 kLuma601 = float3(0.299f, 0.587f, 0.114f);
static const float3 kLuma709 = float3(0.2126729f, 0.7151522f, 0.0721750f);

float3 Sanitize3(float3 v) {
  return float3(isfinite(v.x) ? v.x : 0.f,
                isfinite(v.y) ? v.y : 0.f,
                isfinite(v.z) ? v.z : 0.f);
}

float3 SrgbToLinear(float3 v) {
  const float3 a = abs(v);
  return sign(v) * select(a <= 0.04045f, a / 12.92f, pow((a + 0.055f) / 1.055f, 2.4f));
}

float3 LinearToSrgb(float3 v) {
  const float3 a = abs(v);
  return sign(v) * select(a <= 0.0031308f, 12.92f * a, 1.055f * pow(a, 1.f / 2.4f) - 0.055f);
}

float3 FitSDR(float3 c, float white) {
  white = max(white, 1e-5f);
  const float y = dot(c, kLuma709);
  const float Y = clamp(y, 0.f, white);
  const float3 d = c - y;
  const float lo = min(d.r, min(d.g, d.b));
  const float hi = max(d.r, max(d.g, d.b));
  float k = 1.f;
  if (lo < -Y) k = min(k, Y / max(-lo, 1e-5f));
  if (hi > white - Y) k = min(k, (white - Y) / max(hi, 1e-5f));
  return clamp(Y + d * saturate(k), 0.f, white);
}

float LfHue(float3 c) {
  const float mx = max(c.r, max(c.g, c.b));
  const float mn = min(c.r, min(c.g, c.b));
  const float d = mx - mn;
  if (d < 1e-5f) return 0.f;
  float h = (mx == c.r) ? (c.g - c.b) / d : (mx == c.g) ? 2.f + (c.b - c.r) / d : 4.f + (c.r - c.g) / d;
  h *= 60.f;
  return h < 0.f ? h + 360.f : h;
}

float LfBump(float x, float a, float b, float soft) {
  return smoothstep(a - soft, a, x) * (1.f - smoothstep(b, b + soft, x));
}

// Branchless warm-skin hue weight (exact match to work-qc-r8 WarmSkinWeight on [-14, +50] deg).
float WarmSkinWeight(float3 c, float mx, float d) {
  if (d < 1e-5f || c.r < mx) return 0.f;
  const float sh = 60.f * (c.g - c.b) / d;
  return smoothstep(-14.f, -6.f, sh) * (1.f - smoothstep(40.f, 50.f, sh));
}

// Near-black crush protection + bright/specular highlight roll-off guard (work-qc-r8 Guards parity).
float3 AutoGuards(float3 result, float3 game, float gNearBlack, float gHighlight, bool sdrFit) {
  game = max(game, 0.f);
  const float yg = dot(game, kLuma709);
  float yr = dot(result, kLuma709);
  if (gNearBlack > 0.f && yg > 0.02f) {
    result = lerp(result, game * (max(yr, 0.f) / yg),
                  (1.f - smoothstep(0.08f, 0.25f, yr / yg)) * saturate(gNearBlack));
    yr = dot(result, kLuma709);
  }
  if (gHighlight > 0.f && yr > 1e-6f) {
    const float lowest = yg * exp2(-lerp(0.5f, 0.05f, saturate(gHighlight)));
    if (yr < lowest) {
      const float y = lerp(yr, lowest, smoothstep(0.60f, 0.92f, yg));
      result *= y / yr;
      if (sdrFit) {
        const float top = max(result.r, max(result.g, result.b));
        if (top > 1.f) result = y + (result - y) * saturate((1.f - y) / max(top - y, 1e-5f));
      }
    }
  }
  return sdrFit ? FitSDR(max(result, 0.f), 1.f) : max(result, 0.f);
}

// Prism linear-space finish (scaled by t in [0, 1], skin-protected, gamut-clamped).
float3 PrismFinish(float3 rel, float t) {
  if (t <= 0.f) return rel;
  const float y = dot(rel, kLuma709);
  const float mx0 = max(rel.r, max(rel.g, rel.b));
  const float mn0 = min(rel.r, min(rel.g, rel.b));
  const float d0 = mx0 - mn0;
  const float skin = WarmSkinWeight(rel, mx0, d0);
  const float shadow_bell = smoothstep(0.003f, 0.03f, y) * (1.f - smoothstep(0.10f, 0.30f, y));
  const float mid_bell = smoothstep(0.015f, 0.12f, y) * (1.f - smoothstep(0.45f, 0.85f, y));
  const float face_tame = 1.f - 0.35f * skin * smoothstep(0.14f, 0.40f, y);
  const float lift_amt = t * (0.34f * mid_bell + 0.22f * shadow_bell) * face_tame;
  const float lift = min(1.f + lift_amt, mx0 > 1e-5f ? max(1.f / mx0, 1.f) : 1.f);
  const float3 v = rel * lift;
  const float yv = y * lift;
  const float mx = mx0 * lift;
  const float mn = mn0 * lift;
  const float d = d0 * lift;
  const float sat_v = d / max(mx, 1e-3f);
  const float kv = t * 0.48f * (1.f - 0.70f * sat_v) * saturate(sat_v * 10.f) * (1.f - 0.80f * skin)
                 * (1.f - smoothstep(0.58f, 0.92f, yv));
  float g = min(1.f + kv, yv / max(yv - mn, 1e-5f));
  if (mx > yv) g = min(g, max(1.f - yv, 0.f) / (mx - yv));
  return saturate(yv + (v - yv) * max(g, 1.f));
}

float3 Grade(float3 c) {
  c = saturate(Sanitize3(c));
  if (bright != 0.f) {
    const float p = exp2(-bright * 0.7f);
    c = select(c > 0.f, pow(c, p), 0.f);
  }
  if (contrast > 0.f) {
    c = lerp(c, c * c * (3.f - 2.f * c), contrast * 0.85f);
  } else if (contrast < 0.f) {
    c = lerp(c, 0.5f + (c - 0.5f) * 0.5f, -contrast);
  }
  if (sat != 0.f) {
    const float l = dot(c, kLuma709);
    const float chroma = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
    const float g = sat > 0.f ? 1.f + sat * (1.f - 0.6f * saturate(chroma)) : 1.f + sat;
    c = l + (c - l) * g;
  }
  if (warm != 0.f) {
    const float l0 = dot(c, kLuma709);
    const float3 t = c * float3(1.f + 0.10f * warm, 1.f + 0.015f * warm, 1.f - 0.10f * warm);
    const float l1 = dot(t, kLuma709);
    c = l1 > 1e-4f ? t * (l0 / l1) : t;
  }
  return saturate(c);
}

// 1. Encode: direct SDR sRGB pass-through (NO COMPRESS on SDR!) or linear HDR clamp,
//    plus smooth deadzoned HUD weight in u0.a when flags & 8u.
//    t0 = input (fg_hudless or backbuffer), t1 = fg_back (when flags & 8u), u0 = W0.
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void Encode(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  float3 c = Sanitize3(gIn0[id.xy].rgb);
  if (encoding == 1u) {
    c = saturate(c);
  } else {
    c = max(c, 0.f);
  }
  float hudW = 0.f;
  if ((flags & 8u) != 0u) {
    float3 b = Sanitize3(gIn1[id.xy].rgb);
    b = (encoding == 1u) ? saturate(b) : max(b, 0.f);
    const float3 hd = abs(b - c);
    const float hudDiff = max(hd.r, max(hd.g, hd.b));
    hudW = saturate((hudDiff - 0.006f) * (1.f / 0.044f));
  }
  gOut0[id.xy] = float4(Sanitize3(c), isfinite(hudW) ? hudW : 0.f);
}

// 2. Shrink: fast 4-tap hardware bilinear downsample full-res FP16 (t0) -> scaled pass input (u0).
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void Shrink(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  const float2 invDst = 1.f / float2(dstW, dstH);
  const float2 base = float2(id.xy) + 0.5f;
  const float3 s0 = Sanitize3(gIn0.SampleLevel(gLin, (base + float2(-0.25f, -0.25f)) * invDst, 0).rgb);
  const float3 s1 = Sanitize3(gIn0.SampleLevel(gLin, (base + float2( 0.25f, -0.25f)) * invDst, 0).rgb);
  const float3 s2 = Sanitize3(gIn0.SampleLevel(gLin, (base + float2(-0.25f,  0.25f)) * invDst, 0).rgb);
  const float3 s3 = Sanitize3(gIn0.SampleLevel(gLin, (base + float2( 0.25f,  0.25f)) * invDst, 0).rgb);
  gOut0[id.xy] = float4(Sanitize3(0.25f * (s0 + s1 + s2 + s3)), 1.f);
}

// 3. HostResolve: OptiScaler 3x3 joint-bilateral residual upsample (exp2) + optional Lighting/Detail split.
//    flags: 1u=SDR clamp, 256u=Lighting/Detail split active, 512u=no-blur fast uniform scale (passLight==passDetail).
//    t0 = cur (full), t1 = low_in, t2 = low_out, t3 = quarter-res RimV smooth delta (when 256u && !512u), u0 = spare.
[RootSignature(QCN_ROOT)] [numthreads(16, 16, 1)]
void HostResolve(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  const float3 proxyFull = Sanitize3(gIn0[id.xy].rgb);
  const float2 dstSize = float2(dstW, dstH);
  const float2 uv = (float2(id.xy) + 0.5f) / dstSize;
  float3 residual;

  if (srcW == dstW && srcH == dstH) {
    residual = Sanitize3(gIn2[id.xy].rgb) - proxyFull;
  } else {
    const float2 lowSize = float2(srcW, srcH);
    const float2 uLow = (float2(id.xy) + 0.5f) * (lowSize / dstSize) - 0.5f;
    const int2 centre = int2(round(uLow));
    const int2 maxIdx = int2(int(srcW) - 1, int(srcH) - 1);

    float3 acc = 0.f;
    float wSum = 0.f;
    [unroll] for (int dy = -1; dy <= 1; ++dy) {
      [unroll] for (int dx = -1; dx <= 1; ++dx) {
        const int2 q = clamp(centre + int2(dx, dy), int2(0, 0), maxIdx);
        const float3 pLow = gIn1[q].rgb;
        const float3 nLow = gIn2[q].rgb;
        const float3 eLow = nLow - pLow;
        const float3 diff = pLow - proxyFull;
        const float2 dxy = float2(q) - uLow;
        const float w = exp2(dot(diff, diff) * negInvSigRgb2 + dot(dxy, dxy) * negInvSigXy2);
        acc += w * eLow;
        wSum += w;
      }
    }
    if (wSum > 1e-8f) {
      residual = Sanitize3(acc / wSum);
    } else {
      residual = Sanitize3(gIn2.SampleLevel(gLin, uv, 0).rgb - gIn1.SampleLevel(gLin, uv, 0).rgb);
    }
  }

  if ((flags & 256u) != 0u) {
    if ((flags & 512u) != 0u) {
      residual *= extra0;
    } else {
      const float3 smooth = Sanitize3(gIn3.SampleLevel(gLin, uv, 0).rgb);
      const float dGate = smoothstep(0.40f, 0.75f, saturate(extra2));
      residual = extra0 * smooth + (extra1 * dGate) * (residual - smooth);
    }
  }

  float3 outC = Sanitize3(proxyFull + residual * damp);
  if ((flags & 1u) != 0u) outC = saturate(outC);
  else outC = max(outC, 0.f);
  gOut0[id.xy] = float4(outC, 1.f);
}

// 4. RimBlur: quarter-res separable cross-bilateral delta blur (radius=4, step=1 -> 16px 4K footprint).
//    flags: 2u=horizontal, 4u=copy mode (no subtraction).
//    t0 = guide, t1 = A (NR_out if mode 0, horiz blur if mode 1), t2 = B (input if mode 0), u0 = blurred delta.
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void RimBlur(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  const int2 p = int2(id.xy);
  const int2 hi = int2(int(dstW) - 1, int(dstH) - 1);
  const int2 dir = (flags & 2u) != 0u ? int2(1, 0) : int2(0, 1);
  const bool subMode = (flags & 4u) == 0u;
  const int rad = clamp(rimRadius, 1, 32);
  const int stp = max(1, rimStep);
  const float2 invDst = 1.f / float2(dstW, dstH);
  const float2 uv = (float2(p) + 0.5f) * invDst;
  const float lc = dot(Sanitize3(gIn0.SampleLevel(gLin, uv, 0).rgb), kLuma601);
  const float ss = max(1.f, float(rad) * 0.5f);
  const float negInvSs = -1.44269504f / (2.f * ss * ss);
  const float sr = max(rimSigmaR, 1e-4f);
  const float negInvSr = -1.44269504f / (2.f * sr * sr);
  float3 acc = 0.f;
  float wsum = 0.f;
  [loop] for (int k = -rad; k <= rad; k += stp) {
    const float2 tapUv = saturate(uv + float2(dir * k) * invDst);
    const float dl = dot(Sanitize3(gIn0.SampleLevel(gLin, tapUv, 0).rgb), kLuma601) - lc;
    const float w = exp2(float(k * k) * negInvSs + dl * dl * negInvSr);
    const float3 s = subMode
        ? (Sanitize3(gIn1.SampleLevel(gLin, tapUv, 0).rgb) - Sanitize3(gIn2.SampleLevel(gLin, tapUv, 0).rgb))
        : Sanitize3(gIn1[clamp(p + dir * k, int2(0, 0), hi)].rgb);
    acc += s * w;
    wsum += w;
  }
  gOut0[p] = float4(Sanitize3(acc / max(wsum, 1e-6f)), 0.f);
}

// 5. SkinPost: optional skin mask + curved-surface depth rejection + Skin Light/Detail +
//    OptiScaler-inspired 8-tap golden-angle Skin Scatter + R11 linear Skin Colours +
//    Preview Mask + optional 64x36 calibration tile output (u1).
//    flags: 1u=SDR, 2u=calibrated bounds, 4u=preview mask, 16u=curved-only w/ depth, 32u=has RimV, 64u=write cal_tex.
//    t0=W0, t1=cur, t2=RimV (optional), t3=Depth (optional), u0=spare, u1=cal_tex (64x36, optional).
float SkinDepthLin(int2 dp, uint depthInv) {
  const float d = gIn3[dp].r;
  if (!isfinite(d)) return 0.f;
  return depthInv != 0u ? d : (1.f - d);
}

[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void SkinPost(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  const int2 p = int2(id.xy);
  const int2 hi = int2(int(dstW) - 1, int(dstH) - 1);
  const float2 invDst = 1.f / float2(dstW, dstH);
  const float2 uv = (float2(p) + 0.5f) * invDst;
  const float3 orig = Sanitize3(gIn0[p].rgb);
  const float3 cur = Sanitize3(gIn1[p].rgb);

  // Full-frame 64x36 skin calibration tile write (exact 1 thread per cell, zero race).
  if ((flags & 64u) != 0u) {
    const uint calW = max(1u, mvH);
    const uint calH = max(1u, mvBaseX);
    const uint cx = (id.x * calW) / dstW;
    const uint cy = (id.y * calH) / dstH;
    if (cx < calW && cy < calH &&
        id.x == (cx * dstW + calW - 1u) / calW &&
        id.y == (cy * dstH + calH - 1u) / calH) {
      gOut1[uint2(cx, cy)] = float4(orig, 1.f);
    }
  }

  // 3x3 warm-skin mask stats on W0 at step +/-2 px (work-qc-r8 parity).
  float3 sum = 0.f;
  float lmin = 1e9f, lmax = -1e9f;
  [unroll] for (int oy = -1; oy <= 1; ++oy) {
    [unroll] for (int ox = -1; ox <= 1; ++ox) {
      const int2 q = clamp(p + int2(ox, oy) * 2, int2(0, 0), hi);
      const float3 c = Sanitize3(gIn0[q].rgb);
      sum += c;
      const float lq = dot(c, kLuma709);
      lmin = min(lmin, lq);
      lmax = max(lmax, lq);
    }
  }
  const float3 avg = sum * (1.f / 9.f);
  const float lum = dot(avg, kLuma709);
  const float texture = lmax - lmin;
  const float mx = max(avg.r, max(avg.g, avg.b));
  const float mn = min(avg.r, min(avg.g, avg.b));
  const float sat_v = (mx - mn) / max(mx, 1e-3f);
  const float hue = LfHue(avg);
  const float signed_hue = hue > 180.f ? hue - 360.f : hue;
  const float lum_conf = smoothstep(0.045f, 0.11f, lum) * (1.f - smoothstep(0.88f, 0.96f, lum));

  float skinMask;
  if ((flags & 2u) != 0u) {
    skinMask = LfBump(signed_hue, bright, contrast, 6.f) * LfBump(sat_v, sat, warm, 0.06f) * lum_conf;
  } else {
    skinMask = smoothstep(-14.f, -8.f, signed_hue) * (1.f - smoothstep(40.f, 48.f, signed_hue))
             * LfBump(sat_v, 0.18f, 0.58f, 0.07f) * lum_conf;
  }
  skinMask *= (1.f - smoothstep(0.13f, 0.28f, texture));

  // Optional depth-curvature test to reject flat walls/floors (reversed-Z & normal-Z safe).
  if ((flags & 16u) != 0u && extra2 > 1.f && extra3 > 1.f && skinMask > 0.005f) {
    const int dstep = max(1, int(mvW));
    const int dx0 = int(extra0);
    const int dy0 = int(extra1);
    const int dhiX = dx0 + int(extra2) - 1;
    const int dhiY = dy0 + int(extra3) - 1;
    const int2 dp = int2(dx0 + int(uv.x * extra2), dy0 + int(uv.y * extra3));
    float d[9];
    [unroll] for (int oy = -1; oy <= 1; ++oy) {
      [unroll] for (int ox = -1; ox <= 1; ++ox) {
        const int2 qp = clamp(dp + int2(ox, oy) * dstep, int2(dx0, dy0), int2(dhiX, dhiY));
        d[(oy + 1) * 3 + ox + 1] = SkinDepthLin(qp, mvBaseY);
      }
    }
    const float d4 = d[4];
    if (d4 <= 1e-5f) {
      skinMask = 0.f;
    } else {
      const float res = (float(dstH) / 1080.f) * (2.f / float(dstep));
      const float scale = (res * res) / d4;
      float bend = -1.f;
      [unroll] for (int k = 0; k < 4; ++k) {
        const int a = (k == 0) ? 3 : (k == 1) ? 1 : (k == 2) ? 0 : 2;
        const int b = 8 - a;
        const float ga = abs(d[a] - d4) / max(d4, 1e-5f);
        const float gb = abs(d[b] - d4) / max(d4, 1e-5f);
        if (ga < 0.03f && gb < 0.03f) {
          bend = max(bend, abs(d[a] + d[b] - 2.f * d4) * scale);
        }
      }
      if (bend >= 0.f) {
        const float flat = 1.f - smoothstep(1.5e-6f, 1.2e-5f, bend);
        skinMask *= (1.f - flat);
      }
    }
  }

  float3 outC = cur;
  const bool sdrFit = (flags & 1u) != 0u;
  const float skinLight = gain;
  const float skinDetail = damp;
  const float skinColours = keepColour;
  const float skinScatter = sharp;

  // Skin Light & Skin Detail (delta split via RimV when available, else fast 5-tap cross).
  if (skinMask > 0.005f && (abs(skinLight - 1.f) > 1e-3f || abs(skinDetail - 1.f) > 1e-3f)) {
    const float3 delta = cur - orig;
    float3 smooth;
    if ((flags & 32u) != 0u) {
      smooth = Sanitize3(gIn2.SampleLevel(gLin, uv, 0).rgb);
    } else {
      static const int2 kCross5[5] = {int2(0, 0), int2(-4, 0), int2(4, 0), int2(0, -4), int2(0, 4)};
      const float l0 = dot(orig, kLuma601);
      float3 sSum = 0.f;
      float wSum = 0.f;
      [unroll] for (int i = 0; i < 5; ++i) {
        const int2 qp = clamp(p + kCross5[i], int2(0, 0), hi);
        const float3 oq = Sanitize3(gIn0[qp].rgb);
        const float dl = dot(oq, kLuma601) - l0;
        const float w = (i == 0 ? 1.5f : 1.f) * exp2(-dl * dl * 200.f);
        sSum += (Sanitize3(gIn1[qp].rgb) - oq) * w;
        wSum += w;
      }
      smooth = sSum / max(wSum, 1e-6f);
    }
    const float gl = lerp(1.f, skinLight, skinMask);
    const float gd = lerp(1.f, skinDetail, skinMask);
    outC = max(orig + smooth * gl + (delta - smooth) * gd, 0.f);
  }

  // Skin Scatter (OptiScaler-inspired 8-tap golden-angle SSS, wider Red than Blue, keeps pores).
  [branch] if (skinScatter > 0.f && skinMask > 0.01f) {
    static const float kGoldenAngle = 2.39996323f;
    const float radPx = 10.f * (float(dstH) / 1152.f);
    const float lc = dot(outC, kLuma601);
    const float3 cc = outC - lc;
    float3 acc = outC;
    float3 wAcc = 1.f;
    [unroll] for (int i = 1; i <= 8; ++i) {
      const float fi = float(i);
      const float ang = fi * kGoldenAngle;
      const float rr = sqrt(fi * (1.f / 8.f));
      const float2 ofs = float2(cos(ang), sin(ang)) * (rr * radPx);
      const float2 tuv = saturate(uv + ofs * invDst);
      const float3 tap = Sanitize3(gIn1.SampleLevel(gLin, tuv, 0).rgb);
      const float lt = dot(tap, kLuma601);
      const float dl = lt - lc;
      const float3 dc = (tap - lt) - cc;
      const float edgeW = exp2(-dl * dl * 180.f - dot(dc, dc) * 80.f);
      const float3 chW = edgeW * exp2(-(rr * rr) * float3(0.65f, 1.40f, 3.60f));
      acc += tap * chW;
      wAcc += chW;
    }
    const float3 blurred = acc / max(wAcc, 1e-5f);
    // Preserve high-frequency pores & micro-texture (60% detail kept).
    const float3 n1 = Sanitize3(gIn1[clamp(p + int2(-1, 0), int2(0, 0), hi)].rgb);
    const float3 n2 = Sanitize3(gIn1[clamp(p + int2( 1, 0), int2(0, 0), hi)].rgb);
    const float3 n3 = Sanitize3(gIn1[clamp(p + int2(0, -1), int2(0, 0), hi)].rgb);
    const float3 n4 = Sanitize3(gIn1[clamp(p + int2(0,  1), int2(0, 0), hi)].rgb);
    const float3 highFreq = outC - 0.25f * (n1 + n2 + n3 + n4);
    const float3 sss = blurred + 0.60f * highFreq;
    outC = lerp(outC, max(sss, 0.f), saturate(skinScatter) * skinMask);
  }

  // Skin Colours (work-qc-r8 R11 linear relative chroma preservation, gamut-fit [0, 1]).
  const float skinW = (skinColours > 0.f) ? saturate(skinColours) * smoothstep(0.1f, 0.9f, skinMask) : 0.f;
  if (skinW > 0.f) {
    const float3 here_lin = (encoding == 1u) ? max(SrgbToLinear(orig), 0.f) : max(orig, 0.f);
    const float3 targ_lin = (encoding == 1u) ? max(SrgbToLinear(outC), 0.f) : max(outC, 0.f);
    const float lh = dot(here_lin, kLuma709);
    const float lt_raw = dot(targ_lin, kLuma709);
    const float lt = sdrFit ? min(lt_raw, 1.f) : lt_raw;
    const float3 co = here_lin - lh;
    const float3 ct = targ_lin - lt_raw;
    const float3 ro = co * rsqrt(lh * lh + 6.4e-5f);
    const float3 rt = ct * rsqrt(lt_raw * lt_raw + 6.4e-5f);
    const float no = length(ro);
    const float nt = length(rt);
    const float mag = clamp(nt, 0.85f * no, 1.2f * no);
    const float3 kept_rel = no > 1e-4f ? ro * (mag / no) : rt;
    const float3 dc = kept_rel * sqrt(lt * lt + 6.4e-5f);
    float scale_c = 1.f;
    const float cmin = min(dc.r, min(dc.g, dc.b));
    if (lt + cmin < 0.f) scale_c = min(scale_c, lt / max(-cmin, 1e-5f));
    if (sdrFit) {
      const float cmax = max(dc.r, max(dc.g, dc.b));
      if (lt + cmax > 1.f) scale_c = min(scale_c, (1.f - lt) / max(cmax, 1e-5f));
    }
    const float3 kept_lin = sdrFit ? clamp(lt + dc * saturate(scale_c), 0.f, 1.f) : max(lt + dc * saturate(scale_c), 0.f);
    const float3 kept_sig = (encoding == 1u) ? LinearToSrgb(kept_lin) : kept_lin;
    outC = lerp(outC, max(kept_sig, 0.f), skinW * saturate(lh / 0.015f));
  }

  outC = sdrFit ? saturate(Sanitize3(outC)) : max(Sanitize3(outC), 0.f);
  if ((flags & 4u) != 0u) {
    outC = lerp(outC, float3(1.f, 0.f, 1.f), skinMask * 0.65f);
  }
  gOut0[p] = float4(outC, 1.f);
}

float2 LoadMv(int2 q, int2 mlo, int2 mhi) {
  const float2 m = gIn3[clamp(q, mlo, mhi)].xy * float2(mvScaleX, mvScaleY);
  return (isfinite(m.x) && isfinite(m.y)) ? m : float2(0.f, 0.f);
}

// 6. ComposeFinish: fused 4px/10px moving-border rim guard + Live Flow 5-tap EdgeGuard +
//    low-light shadow denoise + Gain + Keep Colours + Near-Black/Highlight Guards +
//    single tone-scaled PrismFinish + 16x16 LDS CAS + Grade + Compare Split +
//    smooth proportional Dual-UAV HUD preserve (using TypedUAVLoad when flags & 128u).
//    t0 = W0 (.rgb = encoded input, .a = smooth HUD weight), t1 = cur, t2 = RimV, t3 = MV.
float3 ComposeAt(int2 p, int2 hi) {
  const int2 pc = clamp(p, int2(0, 0), hi);
  const float2 invDst = 1.f / float2(dstW, dstH);
  float3 here = Sanitize3(gIn0[pc].rgb);
  const float3 nrHere = Sanitize3(gIn1[pc].rgb);
  float3 delta = nrHere - here;

  // Dynamic 4px/10px two-stage moving-border rim guard (0% cost & 0% static detail subtraction when still).
  float border = 0.f;
  if ((flags & 32u) != 0u && rimGain > 0.f && mvW > 0u && mvH > 0u) {
    const float2 toMv = float2(mvW, mvH) * invDst;
    const int2 mlo = int2(mvBaseX, mvBaseY);
    const int2 mhi = mlo + int2(int(mvW) - 1, int(mvH) - 1);
    const int2 q = mlo + int2((float2(pc) + 0.5f) * toMv);
    const float2 m0 = LoadMv(q, mlo, mhi);
    const int2 r0x = int2(max(1, int(round(4.f * toMv.x))), 0);
    const int2 r0y = int2(0, max(1, int(round(4.f * toMv.y))));
    float spread = 0.f;
    spread = max(spread, length(LoadMv(q + r0x, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q - r0x, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q + r0y, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q - r0y, mlo, mhi) - m0));
    [branch] if (spread > 0.5f || dot(m0, m0) > 0.25f) {
      const int2 r1x = int2(max(2, int(round(10.f * toMv.x))), 0);
      const int2 r1y = int2(0, max(2, int(round(10.f * toMv.y))));
      spread = max(spread, length(LoadMv(q + r1x, mlo, mhi) - m0));
      spread = max(spread, length(LoadMv(q - r1x, mlo, mhi) - m0));
      spread = max(spread, length(LoadMv(q + r1y, mlo, mhi) - m0));
      spread = max(spread, length(LoadMv(q - r1y, mlo, mhi) - m0));
    }
    border = saturate((spread - 1.0f) / 3.5f);
    [branch] if (border > 0.001f) {
      static const int2 kCross[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
      float3 e = 0.f;
      [unroll] for (int i = 0; i < 5; ++i) {
        const int2 qc = clamp(pc + kCross[i], int2(0, 0), hi);
        const float3 blurQ = Sanitize3(gIn2.SampleLevel(gLin, (float2(qc) + 0.5f) * invDst, 0).rgb);
        e += (Sanitize3(gIn1[qc].rgb) - Sanitize3(gIn0[qc].rgb)) - blurQ;
      }
      delta -= (border * saturate(rimGain)) * (e * 0.2f);
    }
  }

  // Restored Live Flow 5-tap luma-similarity EdgeGuard + low-light shadow denoise.
  if ((flags & 64u) != 0u) {
    const float lHere = dot(here, kLuma601);
    const float dark = (lowLight > 0.f) ? (1.f - smoothstep(0.03f, 0.22f, lHere)) * saturate(lowLight) : 0.f;
    const float eg = saturate(extra0);
    if (eg > 0.f || dark > 0.001f) {
      static const int2 kCross5[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
      float3 hTap[5];
      float lTap[5];
      float lMin = lHere, lMax = lHere;
      hTap[0] = here;
      lTap[0] = lHere;
      [unroll] for (int i = 1; i < 5; ++i) {
        const int2 qc = clamp(pc + kCross5[i], int2(0, 0), hi);
        const float3 hq = Sanitize3(gIn0[qc].rgb);
        const float lq = dot(hq, kLuma601);
        hTap[i] = hq;
        lTap[i] = lq;
        lMin = min(lMin, lq);
        lMax = max(lMax, lq);
      }
      const float lRange = lMax - lMin;
      const bool doEg = eg > 0.f && (border > 0.001f || lRange > 0.06f);
      const bool doDark = dark > 0.001f;
      if (doEg || doDark) {
        float3 dTap[5];
        dTap[0] = delta;
        [unroll] for (int i = 1; i < 5; ++i) {
          const int2 qc = clamp(pc + kCross5[i], int2(0, 0), hi);
          dTap[i] = Sanitize3(gIn1[qc].rgb) - hTap[i];
        }
        if (doEg) {
          const float kExp = (dark > 0.f) ? lerp(120.f, 200.f, dark) : 120.f;
          const float ctrW = (border > 0.001f) ? 4.f : 6.f;
          float3 sumD = 0.f;
          float sumW = 0.f;
          [unroll] for (int i = 0; i < 5; ++i) {
            const float gap = lTap[i] - lHere;
            const float sim = exp2(-gap * gap * kExp * 1.44269504f);
            const float baseW = (i == 0) ? ctrW : 1.f;
            const float w = baseW * (1.f - eg + eg * sim) + 1e-5f;
            sumD += dTap[i] * w;
            sumW += w;
          }
          delta = sumD / sumW;
          dTap[0] = delta;
        }
        [branch] if (doDark) {
          float3 sumH = here;
          float3 sumD = delta;
          float sumW = 1.f;
          [unroll] for (int i = 1; i < 5; ++i) {
            const float gap = lTap[i] - lHere;
            const float w = exp2(-gap * gap * 288.539008f);
            sumH += hTap[i] * w;
            sumD += dTap[i] * w;
            sumW += w;
          }
          here = lerp(here, sumH / sumW, dark);
          delta = lerp(delta, sumD / sumW, dark);
        }
      }
    }
  }

  float3 sig = max(here + delta * gain, 0.f);
  if (keepColour > 0.f) {
    const float lH = dot(here, kLuma601);
    const float lT = dot(sig, kLuma601);
    const float3 scaled = here * (lT / max(lH, 1e-4f));
    const float3 added = here + (lT - lH);
    float3 kept = lerp(added, scaled, saturate(lH / 0.06f));
    const float top = max(kept.r, max(kept.g, kept.b));
    if (top > 1.f) {
      kept = lT + (kept - lT) * saturate((1.f - lT) / max(top - lT, 1e-4f));
    }
    sig = lerp(sig, max(kept, 0.f), saturate(keepColour));
  }

  float3 target;
  const bool doGuards = (flags & 64u) != 0u && (extra2 > 0.f || extra3 > 0.f);
  const bool doPrism = (flags & 16u) != 0u && extra1 > 0.f;
  if (encoding == 1u) {
    if (!doPrism && !doGuards) {
      target = sig;
    } else {
      bool needLin = doPrism;
      if (!needLin) {
        const float lHere = dot(here, kLuma709);
        const float lSig = dot(sig, kLuma709);
        const float mxSig = max(sig.r, max(sig.g, sig.b));
        needLin = !(lHere > 0.16f && lHere < 0.78f && lSig > lHere * 0.55f && mxSig <= 1.0f);
      }
      if (needLin) {
        const bool sdrFit = (flags & 1u) != 0u;
        const float3 w0_lin = max(SrgbToLinear(here), 0.f);
        float3 v_lin = max(SrgbToLinear(sig), 0.f);
        if (doGuards) {
          v_lin = AutoGuards(v_lin, w0_lin, extra2, extra3, sdrFit);
        }
        if (doPrism) {
          v_lin = PrismFinish(v_lin, saturate(extra1));
        }
        target = LinearToSrgb(max(v_lin, 0.f));
      } else {
        target = sig;
      }
    }
  } else {
    if (doGuards) {
      sig = AutoGuards(sig, here, extra2, extra3, false);
    }
    if (doPrism) {
      sig = PrismFinish(sig, saturate(extra1));
    }
    target = sig;
  }
  return Sanitize3(target);
}

groupshared float3 gCasTile[16][16];

[RootSignature(QCN_ROOT)] [numthreads(16, 16, 1)]
void ComposeFinish(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
  const int2 hi = int2(int(dstW) - 1, int(dstH) - 1);
  int2 p;
  float3 c;
  if (sharp > 0.f) {
    p = int2(gid.xy) * 14 + int2(gtid.xy) - 1;
    const float3 center = ComposeAt(clamp(p, int2(0, 0), hi), hi);
    gCasTile[gtid.y][gtid.x] = center;
    GroupMemoryBarrierWithGroupSync();
    if (gtid.x < 1u || gtid.x > 14u || gtid.y < 1u || gtid.y > 14u ||
        p.x < 0 || p.y < 0 || p.x >= int(dstW) || p.y >= int(dstH)) return;
    c = center;
    const float3 n = gCasTile[gtid.y - 1u][gtid.x];
    const float3 s = gCasTile[gtid.y + 1u][gtid.x];
    const float3 w = gCasTile[gtid.y][gtid.x - 1u];
    const float3 e = gCasTile[gtid.y][gtid.x + 1u];
    const float3 mn = min(c, min(min(n, s), min(e, w)));
    const float3 mx = max(c, max(max(n, s), max(e, w)));
    const float3 amp = sqrt(saturate(min(mn, 1.f - mx) / max(mx, 1e-4f)));
    const float3 k = amp * (-lerp(0.f, 0.2f, saturate(sharp)));
    c = (c + (n + s + e + w) * k) / (1.f + 4.f * k);
  } else {
    p = int2(gid.xy) * 16 + int2(gtid.xy);
    if (p.x >= int(dstW) || p.y >= int(dstH)) return;
    c = ComposeAt(p, hi);
  }
  if (bright != 0.f || contrast != 0.f || sat != 0.f || warm != 0.f) {
    c = Grade(c);
  }
  const float4 w0 = gIn0[p];
  if (compare > 0.f) {
    const float splitX = compare * float(dstW);
    const float px = float(p.x) + 0.5f;
    if (px < splitX - 1.f) {
      c = Sanitize3(w0.rgb);
    } else if (px < splitX + 1.f) {
      c = float3(1.f, 1.f, 1.f);
    }
  }
  c = (flags & 1u) != 0u ? saturate(Sanitize3(c)) : max(Sanitize3(c), 0.f);
  gOut0[p] = float4(c, 1.f);
  if ((flags & 8u) != 0u) {
    const float hudW = saturate(w0.a);
    if (hudW <= 0.f) {
      gOut1[p] = float4(c, 1.f);
    } else if (hudW < 0.999f) {
      if ((flags & 128u) != 0u) {
        const float3 orig = Sanitize3(gOut1[p].rgb);
        gOut1[p] = float4(lerp(c, orig, hudW), 1.f);
      } else if (hudW <= 0.25f) {
        gOut1[p] = float4(c, 1.f);
      }
    }
  }
}

// 7. CopyGuide: zero-barrier SRV->UAV copy for game-owned motion vectors (flags=0, t3) and depth (flags=1, t0).
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void CopyGuide(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  if ((flags & 1u) != 0u) {
    const float d = gIn0[id.xy].r;
    gOut0[id.xy] = float4(isfinite(d) ? d : 0.f, 0.f, 0.f, 0.f);
  } else {
    const float2 m = gIn3[id.xy].xy;
    gOut0[id.xy] = float4(isfinite(m.x) ? m.x : 0.f, isfinite(m.y) ? m.y : 0.f, 0.f, 0.f);
  }
}
