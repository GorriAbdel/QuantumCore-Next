// QuantumCore-Next v0.2.0 core compute kernels (SM 6.0, DXC -WX -O3).
// Full-power COMPRESS (Prepare/Restore) + OptiScaler HostResolve + quarter-res RimBlur +
// fused 2px/5px dynamic moving-border guard, low-light shadow denoise, Prism style,
// dual-UAV crisp HUD preservation, 10x10 LDS CAS, grade, and compare split.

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
  uint  mvW;
  uint  mvH;
  uint  encoding;       // 0 linear, 1 sRGB
  uint  flags;          // 1u: SDR clamp + COMPRESS, 2u: RimBlur H, 4u: RimBlur copy,
                        // 8u: Dual-UAV HUD preserve, 16u: Prism finish,
                        // 32u: Auto moving-border rim guard, 64u: Auto low-light shadow denoise
  float gain;           // >= 1.0 excess intensity
  float damp;           // HostResolve residual multiplier (1.0 full power)
  float rimGain;        // Max moving-border rim suppression (auto 0.55)
  float compare;        // Compare split divider 0..1 (0 = off)
  float lowLight;       // Auto low-light shadow denoise max strength (0.35)
  float keepColour;     // Hue-preserving Keep Colours (0..1)
  float sharp;          // 10x10 LDS CAS sharpness (0..1)
  float bright;         // Finish power-curve brightness (-1..1)
  float contrast;       // Finish S-curve contrast (-1..1)
  float sat;            // Finish chroma-aware saturation (-1..1)
  float warm;           // Finish constant-luma warmth (-1..1)
  float negInvSigRgb2;  // -0.5 * (1/3) * log2(e) / (sigmaRgb^2)
  float negInvSigXy2;   // -0.5 * log2(e) / (sigmaXy^2)
  float rimSigmaR;      // RimBlur cross-bilateral luma sigma (0.06)
  int   rimRadius;      // RimBlur radius (4 at quarter-res = 16px at 4K)
  int   rimStep;        // RimBlur step (1)
  float mvScaleX;       // MV scale X (to output pixels in ComposeFinish)
  float mvScaleY;       // MV scale Y (to output pixels in ComposeFinish)
  uint  mvBaseX;        // MV subrect base X
  uint  mvBaseY;        // MV subrect base Y
  uint  pad0, pad1, pad2, pad3;
};

RWTexture2D<float4> gOut0 : register(u0);
RWTexture2D<float4> gOut1 : register(u1);

Texture2D<float4> gIn0 : register(t0);
Texture2D<float4> gIn1 : register(t1);
Texture2D<float4> gIn2 : register(t2);
Texture2D<float2> gMv  : register(t3);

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

// Highlight COMPRESS domain (previous-fork work-qc-r8 parity):
// Keeps NR input below 1.0 with full highlight headroom, restored algebraically after NR.
float3 Prepare(float3 r) {
  r = max(r, 0.f);
  const float m = max(r.r, max(r.g, r.b));
  return r * rsqrt(1.f + m * m);
}

float3 RestoreFromW0(float3 v_lin, float3 w0_lin) {
  const float mp = max(max(w0_lin.r, max(w0_lin.g, w0_lin.b)), 0.f);
  return max(v_lin, 0.f) * rsqrt(max(1.f - mp * mp, 1e-4f));
}

// Branchless warm-skin hue weight (exact match to work-qc-r8 WarmSkinWeight on [-14, +50] deg).
float WarmSkinWeight(float3 c, float mx, float d) {
  if (d < 1e-5f || c.r < mx) return 0.f;
  const float sh = 60.f * (c.g - c.b) / d;
  return smoothstep(-14.f, -6.f, sh) * (1.f - smoothstep(40.f, 50.f, sh));
}

// Prism linear-space finish (50/50 Default + Cinematic balance with skin protection, gamut-clamped).
float3 PrismFinish(float3 rel) {
  const float y = dot(rel, kLuma709);
  const float mx0 = max(rel.r, max(rel.g, rel.b));
  const float mn0 = min(rel.r, min(rel.g, rel.b));
  const float d0 = mx0 - mn0;
  const float skin = WarmSkinWeight(rel, mx0, d0);
  const float shadow_bell = smoothstep(0.003f, 0.025f, y) * (1.f - smoothstep(0.08f, 0.28f, y));
  const float mid_bell = smoothstep(0.015f, 0.12f, y) * (1.f - smoothstep(0.42f, 0.82f, y));
  const float face_tame = 1.f - 0.35f * skin * smoothstep(0.14f, 0.40f, y);
  const float lift_amt = (0.24f * mid_bell + 0.14f * shadow_bell) * face_tame;
  const float lift = min(1.f + lift_amt, mx0 > 1e-5f ? max(1.f / mx0, 1.f) : 1.f);
  const float3 v = rel * lift;
  const float yv = y * lift;
  const float mx = mx0 * lift;
  const float mn = mn0 * lift;
  const float d = d0 * lift;
  const float sat_v = d / max(mx, 1e-3f);
  const float kv = 0.32f * (1.f - 0.75f * sat_v) * saturate(sat_v * 12.f) * (1.f - 0.82f * skin)
                 * (1.f - smoothstep(0.58f, 0.92f, yv));
  float g = min(1.f + kv, yv / max(yv - mn, 1e-5f));
  if (mx > yv) g = min(g, max(1.f - yv, 0.f) / (mx - yv));
  return saturate(yv + (v - yv) * max(g, 1.f));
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

// 1. Encode: game input (t0) -> COMPRESS-prepared FP16 signal (u0.rgb) + exact HUD delta (u0.a).
[RootSignature(QCN_ROOT)] [numthreads(8, 8, 1)]
void Encode(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstW || id.y >= dstH) return;
  float3 c = Sanitize3(gIn0[id.xy].rgb);
  float hudDiff = 0.f;
  if ((flags & 8u) != 0u) {
    const float3 b = Sanitize3(gIn1[id.xy].rgb);
    const float3 hd = abs(b - c);
    hudDiff = max(hd.r, max(hd.g, hd.b));
  }
  if (encoding == 1u) {
    c = saturate(c);
    if ((flags & 1u) != 0u) {
      c = LinearToSrgb(Prepare(SrgbToLinear(c)));
    }
  } else {
    c = max(c, 0.f);
  }
  gOut0[id.xy] = float4(Sanitize3(c), isfinite(hudDiff) ? hudDiff : 0.f);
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

// 3. HostResolve: OptiScaler 3x3 joint-bilateral residual upsample using CPU-precomputed exp2 weights.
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

  float3 acc = 0.f;
  float wSum = 0.f;
  [unroll] for (int dy = -1; dy <= 1; ++dy) {
    [unroll] for (int dx = -1; dx <= 1; ++dx) {
      const int2 q = clamp(centre + int2(dx, dy), int2(0, 0), maxIdx);
      const float3 pLow = Sanitize3(gIn1[q].rgb);
      const float3 nLow = Sanitize3(gIn2[q].rgb);
      const float3 eLow = nLow - pLow;
      const float3 diff = pLow - proxyFull;
      const float2 dxy = float2(q) - uLow;
      const float w = exp2(dot(diff, diff) * negInvSigRgb2 + dot(dxy, dxy) * negInvSigXy2);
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

// 4. RimBlur: quarter-res separable cross-bilateral delta blur (radius=4, step=1 -> 16px 4K footprint).
// t0 = guide (W0), t1 = A (NR_out if mode 0, horiz blur if mode 1), t2 = B (W0 if mode 0), u0 = blurred delta.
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

float2 LoadMv(int2 q, int2 mlo, int2 mhi) {
  const float2 m = gMv[clamp(q, mlo, mhi)] * float2(mvScaleX, mvScaleY);
  return (isfinite(m.x) && isfinite(m.y)) ? m : float2(0.f, 0.f);
}

// 5. ComposeFinish: fused dynamic 2px/5px moving-border rim guard + auto low-light shadow denoise +
//    Keep Colours + COMPRESS Restore + Prism finish + 10x10 LDS CAS + Grade + Compare Split + Dual-UAV HUD preserve.
// t0 = W0 (.rgb = encoded input, .a = HUD delta), t1 = NR output, t2 = quarter-res RimBlur, t3 = MV.
float3 ComposeAt(int2 p, int2 hi) {
  const int2 pc = clamp(p, int2(0, 0), hi);
  const float2 invDst = 1.f / float2(dstW, dstH);
  float3 here = Sanitize3(gIn0[pc].rgb);
  const float3 nrHere = Sanitize3(gIn1[pc].rgb);
  float3 delta = nrHere - here;

  // Dynamic 2px/5px moving-border rim guard (0% cost & 0% static detail subtraction when still).
  if ((flags & 32u) != 0u && rimGain > 0.f && mvW > 0u && mvH > 0u) {
    const float2 toMv = float2(mvW, mvH) * invDst;
    const int2 mlo = int2(mvBaseX, mvBaseY);
    const int2 mhi = mlo + int2(int(mvW) - 1, int(mvH) - 1);
    const int2 q = mlo + int2((float2(pc) + 0.5f) * toMv);
    const float2 m0 = LoadMv(q, mlo, mhi);
    const int2 r0x = int2(max(1, int(round(2.f * toMv.x))), 0);
    const int2 r0y = int2(0, max(1, int(round(2.f * toMv.y))));
    const int2 r1x = int2(max(2, int(round(5.f * toMv.x))), 0);
    const int2 r1y = int2(0, max(2, int(round(5.f * toMv.y))));
    float spread = 0.f;
    spread = max(spread, length(LoadMv(q + r0x, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q - r0x, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q + r0y, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q - r0y, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q + r1x, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q - r1x, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q + r1y, mlo, mhi) - m0));
    spread = max(spread, length(LoadMv(q - r1y, mlo, mhi) - m0));
    const float border = saturate((spread - 1.25f) / 3.25f);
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

  // Dynamic low-light shadow denoise (0% cost & 0% softening in midtones/daylight).
  if ((flags & 64u) != 0u && lowLight > 0.f) {
    const float lHere = dot(here, kLuma601);
    const float dark = (1.f - smoothstep(0.03f, 0.22f, lHere)) * saturate(lowLight);
    [branch] if (dark > 0.001f) {
      static const int2 kCross4[4] = {int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
      float3 sumH = here;
      float3 sumD = delta;
      float sumW = 1.f;
      [unroll] for (int i = 0; i < 4; ++i) {
        const int2 qc = clamp(pc + kCross4[i], int2(0, 0), hi);
        const float3 hq = Sanitize3(gIn0[qc].rgb);
        const float gap = dot(hq, kLuma601) - lHere;
        const float w = exp2(-gap * gap * 288.539008f);
        sumH += hq * w;
        sumD += (Sanitize3(gIn1[qc].rgb) - hq) * w;
        sumW += w;
      }
      here = lerp(here, sumH / sumW, dark);
      delta = lerp(delta, sumD / sumW, dark);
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
  if (encoding == 1u) {
    const float3 w0_lin = max(SrgbToLinear(here), 0.f);
    float3 v_lin = max(SrgbToLinear(sig), 0.f);
    if ((flags & 1u) != 0u) {
      v_lin = RestoreFromW0(v_lin, w0_lin);
    }
    if ((flags & 16u) != 0u) {
      v_lin = PrismFinish(v_lin);
    }
    target = LinearToSrgb(max(v_lin, 0.f));
  } else {
    target = sig;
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
  const float4 w0 = gIn0[p];
  if (compare > 0.f) {
    const float splitX = compare * float(dstW);
    const float px = float(id.x) + 0.5f;
    if (px < splitX - 1.f) {
      float3 orig = Sanitize3(w0.rgb);
      if (encoding == 1u && (flags & 1u) != 0u) {
        const float3 ol = max(SrgbToLinear(orig), 0.f);
        orig = LinearToSrgb(RestoreFromW0(ol, ol));
      }
      c = orig;
    } else if (px < splitX + 1.f) {
      c = float3(1.f, 1.f, 1.f);
    }
  }
  c = (flags & 1u) != 0u ? saturate(Sanitize3(c)) : max(Sanitize3(c), 0.f);
  gOut0[p] = float4(c, 1.f);
  if ((flags & 8u) != 0u && w0.a <= 0.008f) {
    gOut1[p] = float4(c, 1.f);
  }
}

// 6. CopyGuide: zero-barrier SRV->UAV copy for game-owned motion vectors (flags=0, t3) and depth (flags=1, t0).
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
