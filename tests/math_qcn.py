"""CPU mathematical invariant tests for QuantumCore-Next v0.2.0 shaders (qcn_core.hlsl)."""
import math
import sys

LUMA_601 = (0.299, 0.587, 0.114)
LUMA_709 = (0.2126729, 0.7151522, 0.0721750)
LOG2E = 1.4426950408889634


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def clamp(v, lo, hi):
    return max(lo, min(hi, v))


def sat(v):
    return clamp(v, 0.0, 1.0)


def smoothstep(e0, e1, x):
    t = sat((x - e0) / (e1 - e0))
    return t * t * (3.0 - 2.0 * t)


def prepare(r):
    r = [max(v, 0.0) for v in r]
    m = max(r)
    k = 1.0 / math.sqrt(1.0 + m * m)
    return [v * k for v in r]


def restore_from_w0(v_lin, w0_lin):
    mp = max(max(w0_lin), 0.0)
    k = 1.0 / math.sqrt(max(1.0 - mp * mp, 1e-4))
    return [max(v, 0.0) * k for v in v_lin]


def host_resolve_pixel(px, py, src_w, src_h, dst_w, dst_h, proxy_full, p_low, n_low,
                       sigma_rgb=0.016, sigma_xy=3.0, damp=1.0):
    u_x = (px + 0.5) * (src_w / dst_w) - 0.5
    u_y = (py + 0.5) * (src_h / dst_h) - 0.5
    cx, cy = int(round(u_x)), int(round(u_y))
    neg_inv_r2 = -0.5 * (1.0 / 3.0) * LOG2E / max(sigma_rgb * sigma_rgb, 1e-8)
    neg_inv_s2 = -0.5 * LOG2E / max(sigma_xy * sigma_xy, 1e-8)
    acc = [0.0, 0.0, 0.0]
    w_sum = 0.0
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            qx = clamp(cx + dx, 0, src_w - 1)
            qy = clamp(cy + dy, 0, src_h - 1)
            pl = p_low[qy][qx]
            nl = n_low[qy][qx]
            el = [nl[c] - pl[c] for c in range(3)]
            diff = [pl[c] - proxy_full[c] for c in range(3)]
            d_xy2 = (qx - u_x) ** 2 + (qy - u_y) ** 2
            w = math.pow(2.0, dot(diff, diff) * neg_inv_r2 + d_xy2 * neg_inv_s2)
            for c in range(3):
                acc[c] += w * el[c]
            w_sum += w
    if w_sum > 1e-8:
        res = [acc[c] / w_sum for c in range(3)]
        used_fallback = False
    else:
        bx = clamp(int(round(u_x)), 0, src_w - 1)
        by = clamp(int(round(u_y)), 0, src_h - 1)
        res = [n_low[by][bx][c] - p_low[by][bx][c] for c in range(3)]
        used_fallback = True
    return [proxy_full[c] + res[c] * damp for c in range(3)], used_fallback


def rim_gain_for_spread(rim_gain, spread):
    border = sat((spread - 1.25) / 3.25)
    return border * sat(rim_gain)


def balanced_range_sigma(model_scale):
    t = sat((model_scale - 0.5) / 0.5)
    return 0.020 - 0.008 * (t ** 3)


def warm_skin_weight(c):
    mx = max(c)
    mn = min(c)
    d = mx - mn
    if d < 1e-5 or c[0] < mx:
        return 0.0
    sh = 60.0 * (c[1] - c[2]) / d
    return smoothstep(-14.0, -6.0, sh) * (1.0 - smoothstep(40.0, 50.0, sh))


def prism_finish(rel):
    y = dot(rel, LUMA_709)
    mx0, mn0 = max(rel), min(rel)
    d0 = mx0 - mn0
    skin = warm_skin_weight(rel)
    shadow_bell = smoothstep(0.003, 0.025, y) * (1.0 - smoothstep(0.08, 0.28, y))
    mid_bell = smoothstep(0.015, 0.12, y) * (1.0 - smoothstep(0.42, 0.82, y))
    face_tame = 1.0 - 0.35 * skin * smoothstep(0.14, 0.40, y)
    lift_amt = (0.24 * mid_bell + 0.14 * shadow_bell) * face_tame
    lift = min(1.0 + lift_amt, max(1.0 / mx0, 1.0) if mx0 > 1e-5 else 1.0)
    v = [c * lift for c in rel]
    yv, mx, mn, d = y * lift, mx0 * lift, mn0 * lift, d0 * lift
    sat_v = d / max(mx, 1e-3)
    kv = 0.32 * (1.0 - 0.75 * sat_v) * sat(sat_v * 12.0) * (1.0 - 0.82 * skin) * (1.0 - smoothstep(0.58, 0.92, yv))
    g = min(1.0 + kv, yv / max(yv - mn, 1e-5))
    if mx > yv:
        g = min(g, max(1.0 - yv, 0.0) / (mx - yv))
    g = max(g, 1.0)
    return [sat(yv + (c - yv) * g) for c in v]


def keep_colours(here, target, strength=1.0):
    l_h = dot(here, LUMA_601)
    l_t = dot(target, LUMA_601)
    scaled = [here[c] * (l_t / max(l_h, 1e-4)) for c in range(3)]
    added = [here[c] + (l_t - l_h) for c in range(3)]
    t = sat(l_h / 0.06)
    kept = [added[c] * (1.0 - t) + scaled[c] * t for c in range(3)]
    top = max(kept)
    if top > 1.0:
        s = sat((1.0 - l_t) / max(top - l_t, 1e-4))
        kept = [l_t + (kept[c] - l_t) * s for c in range(3)]
    return [target[c] * (1.0 - strength) + max(kept[c], 0.0) * strength for c in range(3)]


def grade(c, bright=0.0, contrast=0.0, sat_v=0.0, warm=0.0):
    out = [sat(v) for v in c]
    if bright != 0.0:
        e = math.pow(2.0, -bright * 0.7)
        out = [math.pow(max(v, 1e-5), e) for v in out]
    if contrast > 0.0:
        out = [v + (v * v * (3.0 - 2.0 * v) - v) * (contrast * 0.85) for v in out]
    elif contrast < 0.0:
        out = [v + (0.5 + (v - 0.5) * 0.5 - v) * (-contrast) for v in out]
    if sat_v != 0.0:
        l = dot(out, LUMA_709)
        chroma = max(out) - min(out)
        g = 1.0 + sat_v * (1.0 - 0.6 * sat(chroma)) if sat_v > 0.0 else 1.0 + sat_v
        out = [l + (v - l) * g for v in out]
    if warm != 0.0:
        l0 = dot(out, LUMA_709)
        t = [out[0] * (1.0 + 0.10 * warm), out[1] * (1.0 + 0.015 * warm), out[2] * (1.0 - 0.10 * warm)]
        l1 = dot(t, LUMA_709)
        out = [v * (l0 / l1) for v in t] if l1 > 1e-4 else t
    return [sat(v) for v in out]


def test_compress_identity_and_headroom():
    samples = [
        (0.0, 0.0, 0.0),
        (0.05, 0.03, 0.02),
        (0.25, 0.50, 0.75),
        (1.0, 1.0, 1.0),
        (1.0, 0.4, 0.1),
        (4.0, 2.0, 0.5),
        (10.0, 8.0, 6.0),
    ]
    for s in samples:
        p = prepare(s)
        assert max(p) < 1.0, f"Prepare did not create headroom for {s}: {p}"
        r = restore_from_w0(p, p)
        err = max(abs(r[c] - s[c]) for c in range(3))
        assert err < 1e-5, f"COMPRESS round-trip error for {s}: {r} (err={err})"
    assert max(prepare((1.0, 1.0, 1.0))) < 0.75
    print("PASS COMPRESS Prepare/Restore identity & headroom")


def test_host_resolve_exp2_and_sigma():
    w_l, h_l = 16, 16
    p_low = [[(0.1, 0.1, 0.1) if x < 8 else (0.9, 0.9, 0.9) for x in range(w_l)] for _ in range(h_l)]
    n_low = [[(0.12, 0.12, 0.12) if x < 8 else (1.20, 1.20, 1.20) for x in range(w_l)] for _ in range(h_l)]
    sig = balanced_range_sigma(0.90)
    out, fb = host_resolve_pixel(15, 16, w_l, h_l, 32, 32, (0.1, 0.1, 0.1), p_low, n_low, sigma_rgb=sig, damp=1.0)
    assert not fb
    assert abs(out[0] - 0.12) < 1e-4, f"halo bleed across edge: {out[0]} vs 0.12"
    _, fb_far = host_resolve_pixel(15, 16, w_l, h_l, 32, 32, (0.5, 0.5, 0.5), p_low, n_low, sigma_rgb=sig)
    assert fb_far, "expected clean fallback when wSum <= 1e-8"
    assert abs(balanced_range_sigma(0.50) - 0.020) < 1e-6
    assert abs(balanced_range_sigma(1.00) - 0.012) < 1e-6
    assert balanced_range_sigma(0.90) < balanced_range_sigma(0.70) < balanced_range_sigma(0.50)
    print("PASS HostResolve exp2 sharp edge, fallback & balanced sigma curve")


def test_dynamic_rim_guard_zero_static():
    assert rim_gain_for_spread(0.55, 0.0) == 0.0
    assert rim_gain_for_spread(0.55, 1.25) == 0.0
    mid = rim_gain_for_spread(0.55, 2.875)
    assert abs(mid - 0.275) < 1e-3, f"expected midpoint 0.275, got {mid}"
    assert abs(rim_gain_for_spread(0.55, 4.5) - 0.55) < 1e-6
    assert abs(rim_gain_for_spread(0.55, 16.0) - 0.55) < 1e-6
    print("PASS Dynamic 2-5px rim guard (0% static, 55% moving border)")


def test_prism_finish():
    world = (0.20, 0.35, 0.20)
    skin = (0.45, 0.28, 0.20)
    p_world = prism_finish(world)
    p_skin = prism_finish(skin)
    assert all(0.0 <= v <= 1.0 for v in p_world + p_skin)
    assert dot(p_world, LUMA_709) > dot(world, LUMA_709), "Prism did not lift midtone world"
    # World vibrance gain should exceed skin vibrance gain.
    w_sat0 = (max(world) - min(world)) / max(world)
    w_sat1 = (max(p_world) - min(p_world)) / max(p_world)
    s_sat0 = (max(skin) - min(skin)) / max(skin)
    s_sat1 = (max(p_skin) - min(p_skin)) / max(p_skin)
    assert (w_sat1 - w_sat0) > (s_sat1 - s_sat0), "Prism failed to protect skin saturation"
    print("PASS PrismFinish midtone lift, skin protection & gamut bounds")


def test_keep_colours():
    here = (0.80, 0.30, 0.20)
    kept = keep_colours(here, (0.95, 0.90, 0.85), strength=1.0)
    assert max(kept) <= 1.0 + 1e-6
    assert kept[0] > kept[1] > kept[2]
    kept_hi = keep_colours((0.90, 0.40, 0.10), (0.98, 0.98, 0.98), strength=1.0)
    assert max(kept_hi) <= 1.0 + 1e-6
    print("PASS KeepColours hue & highlight bound")


def test_finish_monotonicity_and_warmth_luma():
    base = (0.45, 0.40, 0.35)
    assert dot(grade(base, bright=-0.5), LUMA_709) < dot(grade(base), LUMA_709) < dot(grade(base, bright=0.5), LUMA_709)
    assert grade((0.25, 0.25, 0.25), contrast=0.6)[0] < 0.25
    assert grade((0.75, 0.75, 0.75), contrast=0.6)[0] > 0.75
    s_neg = grade((0.7, 0.3, 0.2), sat_v=-1.0)
    assert abs(max(s_neg) - min(s_neg)) < 1e-6
    l_orig = dot(base, LUMA_709)
    for w in (-0.8, -0.3, 0.3, 0.8):
        assert abs(dot(grade(base, warm=w), LUMA_709) - l_orig) < 1e-3
    print("PASS Finish monotonicity & constant-luma Warmth")


if __name__ == "__main__":
    test_compress_identity_and_headroom()
    test_host_resolve_exp2_and_sigma()
    test_dynamic_rim_guard_zero_static()
    test_prism_finish()
    test_keep_colours()
    test_finish_monotonicity_and_warmth_luma()
    print("ALL QCN v0.2.0 CPU MATH TESTS PASSED")
    sys.exit(0)
