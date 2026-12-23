// QuantumCore-Next core compute kernels (SM 6.0, DXC -WX -O3).
// Verbatim-ported math from OptiScaler Superior (HostResolve) and Live Flow (RimBlur, RimFix, Compose, Finish).
// Zero legacy QC +/-64px blur zones, zero +/-16px EdgeProbe rings, zero lagging mask warps.

#define QCN_ROOT \
  "RootConstants(num32BitConstants=32, b0), " \
  "DescriptorTable(UAV(u0, numDescriptors=1)), " \
  "DescriptorTable(SRV(t0, numDescriptors=4)), " \
  "StaticSampler(s0, filter=FILTER_MIN_MAG_LINEAR_MIP_POINT, " \
  "addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP)"

cbuffer QcnCB : register(b0) {
  uint  srcW;
  uint  srcH;
  uint  dstW;
  uint  dstH;
  uint  mvW;
  uint  mvH;
  uint  encoding;    // 0 linear, 1 sRGB, 2 PQ SDR
  uint  flags;       // bit 0: output SDR clamp, bit 1: horizontal pass (RimBlur), bit 2: mode (RimBlur 0=A-B, 1=A)
  float gain;        // Compose excess gain (>= 1.0 when native intensity == 1.0)
  float damp;        // HostResolve pass damping (1.0 pass 1, 0.88 pass 2, 0.80 pass 3)
  float rimGain;     // RimFix halo gain (0..1)
  float edgeGuard;   // Compose 2x2 edge-guided weight (0..1)
  float lowLight;    // Compose low-light 3x3 edge-aware denoise (0..1)
  float keepColour;  // Compose hue-preserving Keep Colours (0..1)
  float sharp;       // Finish CAS sharpness (0..1)
  float bright;      // Finish power-curve brightness (-1..1)
  float contrast;    // Finish S-curve contrast (-1..1)
  float sat;         // Finish chroma-aware saturation (-1..1)
  float warm;        // Finish constant-luma warmth (-1..1)
  float sigmaRgb;    // HostResolve joint-bilateral RGB sigma (default 0.015)
  float sigmaXy;     // HostResolve joint-bilateral spatial sigma (default 3.0)
  float rimSigmaR;   // RimBlur cross-bilateral luma sigma (default 0.06)
  int   rimRadius;   // RimBlur radius (default 16)
  int   rimStep;     // RimBlur step (default 2)
  float mvScaleX;    // Raw MV scale X (to output pixels)
  float mvScaleY;    // Raw MV scale Y (to output pixels)
  uint  mvBaseX;     // Raw MV subrect base X
  uint  mvBaseY;     // Raw MV subrect base Y
  uint  pad0, pad1, pad2, pad3;
};

RWTexture2D<float4> gOut0 : register(u0);

Texture2D<float4> gIn0 : register(t0);
Texture2D<float4> gIn1 : register(t1);
Texture2D<float4> gIn2 : register(t2);
Texture2D<float2> gMv  : register(t3);

SamplerState gLin : register(s0);

static const float3 kLuma601 = float3(0.299f, 0.587f, 0.114f);
static const float3 kLuma709 = float3(0.2126f, 0.7152f, 0.0722f);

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

float3 Grade(float3 c) {
  c = saturate(Sanitize3(c));
  if (bright != 0.f) {
    c = pow(max(c, 1e-5f), exp2(-bright * 0.7f));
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

// 1. Encode: game input (t0) -> sanitized NR working signal (u0, FP16).
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void Encode(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  float3 c = Sanitize3(gIn0[id.xy].rgb);
  if (encoding == 0u) c = max(c, 0.f);
  else c = saturate(c);
  gOut0[id.xy] = float4(c, 1.f);
}

// 2. Shrink: area-box downsample full-res FP16 (t0) -> scaled pass input (u0).
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void Shrink(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  const float2 scale = float2(srcW, srcH) / float2(dstW, dstH);
  const float2 p0 = float2(id.xy) * scale;
  const float2 p1 = float2(id.xy + 1u) * scale;
  const int2 lo = clamp(int2(floor(p0)), int2(0, 0), int2(int(srcW) - 1, int(srcH) - 1));
  const int2 hi = clamp(int2(ceil(p1)) - 1, lo, int2(int(srcW) - 1, int(srcH) - 1));
  float3 sum = 0.f;
  float wsum = 0.f;
  for (int y = lo.y; y <= hi.y; ++y) {
    const float wy = max(0.f, min(p1.y, float(y + 1)) - max(p0.y, float(y)));
    for (int x = lo.x; x <= hi.x; ++x) {
      const float wx = max(0.f, min(p1.x, float(x + 1)) - max(p0.x, float(x)));
      const float w = wx * wy;
      sum += Sanitize3(gIn0[int2(x, y)].rgb) * w;
      wsum += w;
    }
  }
  gOut0[id.xy] = float4(wsum > 1e-6f ? (sum / wsum) : Sanitize3(gIn0[lo].rgb), 1.f);
}

// 3. HostResolve: OptiScaler Superior 3x3 Joint-Bilateral Residual Upsample (DLSS_NR_Low_Frequency_Full_Frame_Calibration.md).
// t0 = Proxy_full, t1 = Proxy_low, t2 = NR_low, u0 = full-res reconstructed output.
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void HostResolve(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  const float3 proxyFull = Sanitize3(gIn0[id.xy].rgb);
  const float2 lowSize = float2(srcW, srcH);
  const float2 dstSize = float2(dstW, dstH);
  const float2 uLow = (float2(id.xy) + 0.5f) * (lowSize / dstSize) - 0.5f;
  const int2 centre = int2(round(uLow));
  const int2 maxIdx = int2(int(srcW) - 1, int(srcH) - 1);
  const float invSigRgb2 = 1.f / max(sigmaRgb * sigmaRgb, 1e-8f);
  const float invSigXy2  = 1.f / max(sigmaXy * sigmaXy, 1e-8f);

  float3 acc = 0.f;
  float wSum = 0.f;
  [unroll] for (int dy = -1; dy <= 1; ++dy) {
    [unroll] for (int dx = -1; dx <= 1; ++dx) {
      const int2 q = clamp(centre + int2(dx, dy), int2(0, 0), maxIdx);
      const float3 pLow = Sanitize3(gIn1[q].rgb);
      const float3 nLow = Sanitize3(gIn2[q].rgb);
      const float3 eLow = nLow - pLow;
      const float3 diff = pLow - proxyFull;
      const float dRgb2 = dot(diff, diff) * (1.f / 3.f);
      const float2 dxy = float2(q) - uLow;
      const float dXy2 = dot(dxy, dxy);
      const float w = exp(-0.5f * (dRgb2 * invSigRgb2 + dXy2 * invSigXy2));
      acc += w * eLow;
      wSum += w;
    }
  }
  float3 residual;
  if (wSum > 1e-8f) {
    residual = acc / wSum;
  } else {
    const float2 uv = (float2(id.xy) + 0.5f) / dstSize;
    residual = Sanitize3(gIn2.SampleLevel(gLin, uv, 0).rgb) - Sanitize3(gIn1.SampleLevel(gLin, uv, 0).rgb);
  }
  float3 outC = Sanitize3(proxyFull + residual * damp);
  if ((flags & 1u) != 0u) outC = saturate(outC);
  else outC = max(outC, 0.f);
  gOut0[id.xy] = float4(outC, 1.f);
}

// 4. RimBlur: Live Flow 18_0x6ec80 separable cross-bilateral delta blur (supports half-res dstW x dstH, radius=8, step=1).
// t0 = guide (NR_in, full-res), t1 = A (NR_out if mode 0, horiz blur if mode 1), t2 = B (NR_in if mode 0), u0 = blurred delta.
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
  const float invSs = 1.f / (2.f * ss * ss);
  const float sr = max(rimSigmaR, 1e-4f);
  const float invSr = 1.f / (2.f * sr * sr);
  float3 acc = 0.f;
  float wsum = 0.f;
  [loop] for (int k = -rad; k <= rad; k += stp) {
    const float2 tapUv = saturate(uv + float2(dir * k) * invDst);
    const float dl = dot(Sanitize3(gIn0.SampleLevel(gLin, tapUv, 0).rgb), kLuma601) - lc;
    const float w = exp(-float(k * k) * invSs - dl * dl * invSr);
    const float3 s = subMode
        ? (Sanitize3(gIn1.SampleLevel(gLin, tapUv, 0).rgb) - Sanitize3(gIn2.SampleLevel(gLin, tapUv, 0).rgb))
        : Sanitize3(gIn1[clamp(p + dir * k, int2(0, 0), hi)].rgb);
    acc += s * w;
    wsum += w;
  }
  gOut0[p] = float4(Sanitize3(acc / max(wsum, 1e-6f)), 0.f);
}

float2 LoadMv(int2 q, int2 mlo, int2 mhi) {
  const float2 m = gMv[clamp(q, mlo, mhi)] * float2(mvScaleX, mvScaleY);
  return (isfinite(m.x) && isfinite(m.y)) ? m : float2(0.f, 0.f);
}

// 5. RimFix: Live Flow 19_0x6f150 motion-border 2-ring (5px/12px) rim suppression with 5-tap isotropic cross.
// t0 = NR_in, t1 = NR_out, t2 = RimBlur output (full or half-res), t3 = raw MV, u0 = clean delta.
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void RimFix(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  const int2 p = int2(id.xy);
  const int2 hi = int2(int(dstW) - 1, int(dstH) - 1);
  const float2 invDst = 1.f / float2(dstW, dstH);
  const float3 d = Sanitize3(gIn1[p].rgb) - Sanitize3(gIn0[p].rgb);
  if (rimGain <= 0.f) {
    gOut0[p] = float4(d, 0.f);
    return;
  }
  static const int2 kCross[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
  float3 e = 0.f;
  [unroll] for (int i = 0; i < 5; ++i) {
    const int2 q = clamp(p + kCross[i], int2(0, 0), hi);
    const float3 blurQ = Sanitize3(gIn2.SampleLevel(gLin, (float2(q) + 0.5f) * invDst, 0).rgb);
    e += (Sanitize3(gIn1[q].rgb) - Sanitize3(gIn0[q].rgb)) - blurQ;
  }
  float g = saturate(rimGain);
  if (mvW > 0u && mvH > 0u) {
    const float2 toMv = float2(mvW, mvH) * invDst;
    const int2 mlo = int2(mvBaseX, mvBaseY);
    const int2 mhi = mlo + int2(int(mvW) - 1, int(mvH) - 1);
    const int2 q = mlo + int2((float2(p) + 0.5f) * toMv);
    const float2 m0 = LoadMv(q, mlo, mhi);
    float spread = 0.f;
    [unroll] for (int ring = 0; ring < 2; ++ring) {
      const float2 r = (ring == 0 ? 5.f : 12.f) * toMv;
      const int2 rx = int2(max(1, int(round(r.x))), 0);
      const int2 ry = int2(0, max(1, int(round(r.y))));
      spread = max(spread, length(LoadMv(q + rx, mlo, mhi) - m0));
      spread = max(spread, length(LoadMv(q - rx, mlo, mhi) - m0));
      spread = max(spread, length(LoadMv(q + ry, mlo, mhi) - m0));
      spread = max(spread, length(LoadMv(q - ry, mlo, mhi) - m0));
    }
    const float border = saturate((spread - 0.75f) / 3.25f);
    g = lerp(g, min(1.f, g + 0.65f), border);
  }
  gOut0[p] = float4(Sanitize3(d - g * (e * 0.2f)), 0.f);
}

// 6. ComposeFinish: fused Live Flow 04_0x510e0 (5-tap edge-guided composite, low-light 3x3 denoise, Keep Colours)
//    + 21_0x707c0 (10x10 LDS-cached CAS sharpness with headroom scaling + constant-luma BT.709 grade).
// t0 = encoded original input (W0), t1 = clean delta (from RimFix), u0 = final output.
float3 ComposeAt(int2 p, int2 hi) {
  float3 here = Sanitize3(gIn0[clamp(p, int2(0, 0), hi)].rgb);
  const float lHere = dot(here, kLuma601);
  float dark = 0.f;
  if (lowLight > 0.f) {
    dark = (1.f - smoothstep(0.04f, 0.30f, lHere)) * saturate(lowLight);
    if (dark > 0.f) {
      float3 sum = here;
      float sumW = 1.f;
      [unroll] for (int dy = -1; dy <= 1; ++dy) {
        [unroll] for (int dx = -1; dx <= 1; ++dx) {
          if (dx == 0 && dy == 0) continue;
          const float3 there = Sanitize3(gIn0[clamp(p + int2(dx, dy), int2(0, 0), hi)].rgb);
          const float gap = dot(there, kLuma601) - lHere;
          const float w = exp(-gap * gap * 200.f);
          sum += there * w;
          sumW += w;
        }
      }
      here = lerp(here, sum / sumW, dark);
    }
  }
  const float lH = dot(here, kLuma601);
  float3 delta;
  if (edgeGuard <= 0.f && dark <= 0.f) {
    delta = Sanitize3(gIn1[clamp(p, int2(0, 0), hi)].rgb);
  } else {
    static const int2 kCross[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
    const float kExp = (dark > 0.f) ? lerp(120.f, 200.f, dark) : 120.f;
    float3 sumD = 0.f;
    float sumW = 0.f;
    [unroll] for (int i = 0; i < 5; ++i) {
      const int2 q = clamp(p + kCross[i], int2(0, 0), hi);
      const float gap = dot(Sanitize3(gIn0[q].rgb), kLuma601) - lH;
      const float sim = exp(-gap * gap * kExp);
      const float baseW = (i == 0) ? 4.f : 1.f;
      const float w = baseW * (1.f - edgeGuard + edgeGuard * sim) + 1e-5f;
      sumD += Sanitize3(gIn1[q].rgb) * w;
      sumW += w;
    }
    delta = sumD / sumW;
  }
  float3 target = max(here + delta * gain, 0.f);
  if (keepColour > 0.f) {
    const float lT = dot(target, kLuma601);
    const float3 scaled = here * (lT / max(lH, 1e-4f));
    const float3 added = here + (lT - lH);
    float3 kept = lerp(added, scaled, saturate(lH / 0.06f));
    const float top = max(kept.r, max(kept.g, kept.b));
    if (top > 1.f) {
      kept = lT + (kept - lT) * saturate((1.f - lT) / max(top - lT, 1e-4f));
    }
    target = lerp(target, max(kept, 0.f), saturate(keepColour));
  }
  return Sanitize3(target);
}

groupshared float3 gCasTile[10][10];

[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void ComposeFinish(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID) {
  const int2 p = int2(id.xy);
  const int2 hi = int2(int(dstW) - 1, int(dstH) - 1);
  float3 c;
  if (sharp > 0.f) {
    // Uniform CB branch: all threads in group enter barrier safely before bounds early-out.
    const float3 center = ComposeAt(p, hi);
    gCasTile[gtid.y + 1][gtid.x + 1] = center;
    if (gtid.x == 0) gCasTile[gtid.y + 1][0] = ComposeAt(p + int2(-1, 0), hi);
    if (gtid.x == 7) gCasTile[gtid.y + 1][9] = ComposeAt(p + int2( 1, 0), hi);
    if (gtid.y == 0) gCasTile[0][gtid.x + 1] = ComposeAt(p + int2(0, -1), hi);
    if (gtid.y == 7) gCasTile[9][gtid.x + 1] = ComposeAt(p + int2(0,  1), hi);
    GroupMemoryBarrierWithGroupSync();
    if (id.x >= dstW || id.y >= dstH) return;
    c = center;
    const float3 n = gCasTile[gtid.y][gtid.x + 1];
    const float3 s = gCasTile[gtid.y + 2][gtid.x + 1];
    const float3 w = gCasTile[gtid.y + 1][gtid.x];
    const float3 e = gCasTile[gtid.y + 1][gtid.x + 2];
    const float3 mn = min(c, min(min(n, s), min(e, w)));
    const float3 mx = max(c, max(max(n, s), max(e, w)));
    const float3 amp = sqrt(saturate(min(mn, 1.f - mx) / max(mx, 1e-4f)));
    const float3 k = amp * (-lerp(0.f, 0.2f, saturate(sharp)));
    c = (c + (n + s + e + w) * k) / (1.f + 4.f * k);
  } else {
    if (id.x >= dstW || id.y >= dstH) return;
    c = ComposeAt(p, hi);
  }
  if (bright != 0.f || contrast != 0.f || sat != 0.f || warm != 0.f) {
    c = Grade(c);
  }
  c = (flags & 1u) != 0u ? saturate(Sanitize3(c)) : max(Sanitize3(c), 0.f);
  gOut0[p] = float4(c, 1.f);
}

// 7. CopyGuide: zero-barrier SRV->UAV copy for game-owned motion vectors (flags=0, t3) and depth (flags=1, t0).
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void CopyGuide(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  if ((flags & 1u) != 0u) {
    const float d = gIn0[id.xy].r;
    gOut0[id.xy] = float4(isfinite(d) ? d : 0.f, 0.f, 0.f, 0.f);
  } else {
    const float2 m = gMv[id.xy];
    gOut0[id.xy] = float4(isfinite(m.x) ? m.x : 0.f, isfinite(m.y) ? m.y : 0.f, 0.f, 0.f);
  }
}
