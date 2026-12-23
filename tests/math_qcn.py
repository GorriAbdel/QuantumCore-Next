"""CPU mathematical invariant tests for QuantumCore-Next shaders (qcn_core.hlsl)."""
import math
import sys

LUMA_601 = (0.299, 0.587, 0.114)
LUMA_709 = (0.2126, 0.7152, 0.0722)


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def clamp(v, lo, hi):
    return max(lo, min(hi, v))


def sat(v):
    return clamp(v, 0.0, 1.0)


def host_resolve_pixel(px, py, src_w, src_h, dst_w, dst_h, proxy_full, p_low, n_low,
                       sigma_rgb=0.015, sigma_xy=3.0, damp=1.0):
    u_x = (px + 0.5) * (src_w / dst_w) - 0.5
    u_y = (py + 0.5) * (src_h / dst_h) - 0.5
    cx, cy = int(round(u_x)), int(round(u_y))
    inv_r2 = 1.0 / max(sigma_rgb * sigma_rgb, 1e-8)
    inv_s2 = 1.0 / max(sigma_xy * sigma_xy, 1e-8)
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
            d_rgb2 = dot(diff, diff) / 3.0
            d_xy2 = (qx - u_x) ** 2 + (qy - u_y) ** 2
            w = math.exp(-0.5 * (d_rgb2 * inv_r2 + d_xy2 * inv_s2))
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
    border = sat((spread - 0.75) / 3.25)
    g = sat(rim_gain)
    hi = min(1.0, g + 0.65)
    return g * (1.0 - border) + hi * border


def superior_range_sigma(model_scale):
    t = sat((model_scale - 0.5) / 0.5)
    return 0.015 - 0.012 * (t ** 3)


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


def test_host_resolve_sharp_edge_and_fallback():
    # Step edge at x = 8 in 16x16 low-res: dark (0.1) left with residual +0.02, bright (0.9) right with residual +0.30.
    w_l, h_l = 16, 16
    p_low = [[(0.1, 0.1, 0.1) if x < 8 else (0.9, 0.9, 0.9) for x in range(w_l)] for _ in range(h_l)]
    n_low = [[(0.12, 0.12, 0.12) if x < 8 else (1.20, 1.20, 1.20) for x in range(w_l)] for _ in range(h_l)]
    # Full-res pixel right on the dark side of the edge.
    out, fb = host_resolve_pixel(15, 16, w_l, h_l, 32, 32, (0.1, 0.1, 0.1), p_low, n_low, damp=0.88)
    assert not fb
    expected = 0.1 + 0.02 * 0.88
    assert abs(out[0] - expected) < 1e-4, f"halo bleed across edge: {out[0]} vs {expected}"
    # Fallback when full-res pixel is far from all low-res values (wSum underflows to 0).
    _, fb_far = host_resolve_pixel(15, 16, w_l, h_l, 32, 32, (0.5, 0.5, 0.5), p_low, n_low)
    assert fb_far, "expected clean fallback when wSum <= 1e-8"
    print("PASS HostResolve sharp edge & fallback")


def test_rim_fix_motion_border():
    g_static = rim_gain_for_spread(0.30, 0.0)
    g_sub = rim_gain_for_spread(0.30, 0.74)
    g_mid = rim_gain_for_spread(0.30, 2.375)
    g_edge = rim_gain_for_spread(0.30, 4.0)
    g_fast = rim_gain_for_spread(0.30, 16.0)
    assert abs(g_static - 0.30) < 1e-6
    assert abs(g_sub - 0.30) < 1e-6
    assert abs(g_mid - 0.625) < 1e-3
    assert abs(g_edge - 0.95) < 1e-6
    assert abs(g_fast - 0.95) < 1e-6
    assert rim_gain_for_spread(0.80, 8.0) == 1.0
    print("PASS RimFix motion-border gating")


def test_superior_range_sigma():
    assert abs(superior_range_sigma(0.50) - 0.015) < 1e-6
    assert abs(superior_range_sigma(0.70) - 0.014232) < 1e-6
    assert abs(superior_range_sigma(0.90) - 0.008856) < 1e-6
    assert abs(superior_range_sigma(1.00) - 0.003) < 1e-6
    assert superior_range_sigma(0.90) < superior_range_sigma(0.70) < superior_range_sigma(0.50)
    print("PASS Superior cubic rangeSigma curve")


def test_keep_colours():
    here = (0.80, 0.30, 0.20)
    target_gray_shifted = (0.95, 0.90, 0.85)
    kept = keep_colours(here, target_gray_shifted, strength=1.0)
    assert max(kept) <= 1.0 + 1e-6, f"KeepColours clipped > 1.0: {kept}"
    # Hue ordering R > G > B must remain preserved.
    assert kept[0] > kept[1] > kept[2], f"Hue broken: {kept}"
    # Extreme highlight boost must still stay <= 1.0.
    kept_hi = keep_colours((0.90, 0.40, 0.10), (0.98, 0.98, 0.98), strength=1.0)
    assert max(kept_hi) <= 1.0 + 1e-6, f"KeepColours overflowed: {kept_hi}"
    print("PASS KeepColours hue & highlight bound")


def test_finish_monotonicity_and_warmth_luma():
    base = (0.45, 0.40, 0.35)
    b_lo = dot(grade(base, bright=-0.5), LUMA_709)
    b_md = dot(grade(base, bright=0.0), LUMA_709)
    b_hi = dot(grade(base, bright=0.5), LUMA_709)
    assert b_lo < b_md < b_hi, f"Brightness non-monotonic: {b_lo}, {b_md}, {b_hi}"

    dark_pt = grade((0.25, 0.25, 0.25), contrast=0.6)[0]
    mid_pt = grade((0.25, 0.25, 0.25), contrast=0.0)[0]
    hi_dark = grade((0.75, 0.75, 0.75), contrast=0.6)[0]
    hi_mid = grade((0.75, 0.75, 0.75), contrast=0.0)[0]
    assert dark_pt < mid_pt and hi_dark > hi_mid, "Contrast S-curve invalid"

    s_neg = grade((0.7, 0.3, 0.2), sat_v=-1.0)
    assert abs(max(s_neg) - min(s_neg)) < 1e-6, f"sat=-1 not monochrome: {s_neg}"
    s_pos = grade((0.7, 0.3, 0.2), sat_v=0.6)
    assert (max(s_pos) - min(s_pos)) > (0.7 - 0.3), "sat>0 did not boost chroma"

    l_orig = dot(base, LUMA_709)
    for w in (-0.8, -0.3, 0.3, 0.8):
        gw = grade(base, warm=w)
        l_w = dot(gw, LUMA_709)
        assert abs(l_w - l_orig) < 1e-3, f"Warmth shifted luma for w={w}: {l_w} vs {l_orig}"
    print("PASS Finish monotonicity & constant-luma Warmth")


if __name__ == "__main__":
    test_host_resolve_sharp_edge_and_fallback()
    test_rim_fix_motion_border()
    test_superior_range_sigma()
    test_keep_colours()
    test_finish_monotonicity_and_warmth_luma()
    print("ALL QCN CPU MATH TESTS PASSED")
    sys.exit(0)
