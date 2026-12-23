"""CPU mathematical invariant tests for QuantumCore-Next v0.3.0 shaders (qcn_core.hlsl)."""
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


def hud_weight(hud_diff):
    return sat((hud_diff - 0.006) / 0.044)


def host_resolve_pixel(px, py, src_w, src_h, dst_w, dst_h, proxy_full, p_low, n_low,
                       sigma_rgb=0.016, sigma_xy=3.0, damp=1.0, split=False,
                       smooth=None, pass_light=1.0, pass_detail=1.0, density=1.0):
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
    if split and smooth is not None:
        d_gate = smoothstep(0.40, 0.75, sat(density))
        res = [pass_light * smooth[c] + (pass_detail * d_gate) * (res[c] - smooth[c]) for c in range(3)]
    return [proxy_full[c] + res[c] * damp for c in range(3)], used_fallback


def rim_gain_for_spread(rim_gain, spread):
    border = sat((spread - 1.0) / 3.5)
    return border * sat(rim_gain)


def balanced_range_sigma(model_scale):
    t = sat((model_scale - 0.5) / 0.5)
    return 0.020 - 0.008 * (t ** 3)


def lf_hue(c):
    mx, mn = max(c), min(c)
    d = mx - mn
    if d < 1e-5:
        return 0.0
    if mx == c[0]:
        h = (c[1] - c[2]) / d
    elif mx == c[1]:
        h = 2.0 + (c[2] - c[0]) / d
    else:
        h = 4.0 + (c[0] - c[1]) / d
    h *= 60.0
    return h + 360.0 if h < 0.0 else h


def skin_mask(c):
    lum = dot(c, LUMA_709)
    mx, mn = max(c), min(c)
    sat_v = (mx - mn) / max(mx, 1e-3)
    h = lf_hue(c)
    sh = h - 360.0 if h > 180.0 else h
    lum_conf = smoothstep(0.045, 0.11, lum) * (1.0 - smoothstep(0.88, 0.96, lum))
    sat_conf = smoothstep(0.11, 0.18, sat_v) * (1.0 - smoothstep(0.58, 0.65, sat_v))
    return smoothstep(-14.0, -8.0, sh) * (1.0 - smoothstep(40.0, 48.0, sh)) * sat_conf * lum_conf


def warm_skin_weight(c):
    mx, mn = max(c), min(c)
    d = mx - mn
    if d < 1e-5 or c[0] < mx:
        return 0.0
    sh = 60.0 * (c[1] - c[2]) / d
    return smoothstep(-14.0, -6.0, sh) * (1.0 - smoothstep(40.0, 50.0, sh))


def fit_sdr(c, white=1.0):
    y = dot(c, LUMA_709)
    Y = clamp(y, 0.0, white)
    d = [v - y for v in c]
    lo, hi = min(d), max(d)
    k = 1.0
    if lo < -Y:
        k = min(k, Y / max(-lo, 1e-5))
    if hi > white - Y:
        k = min(k, (white - Y) / max(hi, 1e-5))
    return [clamp(Y + v * sat(k), 0.0, white) for v in d]


def auto_guards(res, game, g_nb=0.85, g_hi=0.50):
    game = [max(v, 0.0) for v in game]
    res = list(res)
    yg = dot(game, LUMA_709)
    yr = dot(res, LUMA_709)
    if g_nb > 0.0 and yg > 0.02:
        t = (1.0 - smoothstep(0.08, 0.25, yr / yg)) * sat(g_nb)
        res = [res[c] * (1.0 - t) + (game[c] * (max(yr, 0.0) / yg)) * t for c in range(3)]
        yr = dot(res, LUMA_709)
    if g_hi > 0.0 and yr > 1e-6:
        lowest = yg * math.pow(2.0, -(0.5 + (0.05 - 0.5) * sat(g_hi)))
        if yr < lowest:
            y = yr + (lowest - yr) * smoothstep(0.60, 0.92, yg)
            res = [v * (y / yr) for v in res]
    return fit_sdr([max(v, 0.0) for v in res], 1.0)


def prism_finish(rel, t=1.0):
    if t <= 0.0:
        return rel
    y = dot(rel, LUMA_709)
    mx0, mn0 = max(rel), min(rel)
    d0 = mx0 - mn0
    skin = warm_skin_weight(rel)
    shadow_bell = smoothstep(0.003, 0.025, y) * (1.0 - smoothstep(0.08, 0.28, y))
    mid_bell = smoothstep(0.015, 0.12, y) * (1.0 - smoothstep(0.42, 0.82, y))
    face_tame = 1.0 - 0.35 * skin * smoothstep(0.14, 0.40, y)
    lift_amt = t * (0.24 * mid_bell + 0.14 * shadow_bell) * face_tame
    lift = min(1.0 + lift_amt, max(1.0 / mx0, 1.0) if mx0 > 1e-5 else 1.0)
    v = [c * lift for c in rel]
    yv, mx, mn, d = y * lift, mx0 * lift, mn0 * lift, d0 * lift
    sat_v = d / max(mx, 1e-3)
    kv = t * 0.32 * (1.0 - 0.75 * sat_v) * sat(sat_v * 12.0) * (1.0 - 0.82 * skin) * (1.0 - smoothstep(0.58, 0.92, yv))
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
        out = [math.pow(v, e) if v > 0.0 else 0.0 for v in out]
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


def test_direct_sdr_and_hud_weight():
    assert hud_weight(0.0) == 0.0
    assert hud_weight(1.0 / 255.0) == 0.0, "1-LSB noise must stay opaque scene"
    mid = hud_weight(0.028)
    assert 0.45 < mid < 0.55, f"expected smooth midpoint HUD weight, got {mid}"
    assert hud_weight(0.06) == 1.0
    print("PASS Direct SDR identity & smooth deadzoned HUD weight")


def test_host_resolve_exp2_and_split():
    w_l, h_l = 16, 16
    p_low = [[(0.1, 0.1, 0.1) if x < 8 else (0.9, 0.9, 0.9) for x in range(w_l)] for _ in range(h_l)]
    n_low = [[(0.12, 0.12, 0.12) if x < 8 else (1.20, 1.20, 1.20) for x in range(w_l)] for _ in range(h_l)]
    sig = balanced_range_sigma(0.90)
    out, fb = host_resolve_pixel(15, 16, w_l, h_l, 32, 32, (0.1, 0.1, 0.1), p_low, n_low, sigma_rgb=sig)
    assert not fb and abs(out[0] - 0.12) < 1e-4
    out_sp, _ = host_resolve_pixel(15, 16, w_l, h_l, 32, 32, (0.1, 0.1, 0.1), p_low, n_low,
                                   sigma_rgb=sig, split=True, smooth=(0.01, 0.01, 0.01),
                                   pass_light=1.5, pass_detail=0.0, density=0.81)
    assert abs(out_sp[0] - 0.115) < 1e-4, f"expected 0.1+1.5*0.01=0.115, got {out_sp[0]}"
    assert abs(balanced_range_sigma(0.50) - 0.020) < 1e-6
    assert abs(balanced_range_sigma(1.00) - 0.012) < 1e-6
    print("PASS HostResolve exp2 edge preservation & Lighting/Detail split")


def test_dynamic_4_10_rim_guard():
    assert rim_gain_for_spread(0.55, 0.0) == 0.0
    assert rim_gain_for_spread(0.55, 1.0) == 0.0
    assert abs(rim_gain_for_spread(0.55, 2.75) - 0.275) < 1e-3
    assert abs(rim_gain_for_spread(0.55, 4.5) - 0.55) < 1e-6
    print("PASS Dynamic 4-10px rim guard (0% static, 55% moving border)")


def test_skin_mask_and_isolation():
    assert skin_mask((0.72, 0.52, 0.40)) > 0.90, "expected warm skin pixel to match"
    assert skin_mask((0.15, 0.45, 0.80)) == 0.0, "blue sky must have 0 skin mask"
    assert skin_mask((0.20, 0.55, 0.18)) == 0.0, "green foliage must have 0 skin mask"
    assert skin_mask((0.50, 0.50, 0.50)) == 0.0, "neutral grey must have 0 skin mask"
    print("PASS SkinPost warm-skin mask isolation")


def test_auto_guards_and_prism():
    g_hi = auto_guards((0.40, 0.40, 0.40), (0.95, 0.95, 0.95), g_nb=0.85, g_hi=0.50)
    assert dot(g_hi, LUMA_709) > 0.70, f"Highlight guard failed to protect white: {g_hi}"
    g_nb = auto_guards((0.01, 0.05, 0.01), (0.40, 0.30, 0.20), g_nb=0.85, g_hi=0.50)
    assert g_nb[0] > g_nb[2], "Near-black guard failed to restore game hue"
    p_full = prism_finish((0.20, 0.35, 0.20), 1.0)
    p_half = prism_finish((0.20, 0.35, 0.20), 0.5)
    assert dot(p_full, LUMA_709) > dot(p_half, LUMA_709) > dot((0.20, 0.35, 0.20), LUMA_709)
    print("PASS AutoGuards (Near-Black/Highlight) & tone-scaled PrismFinish")


def test_keep_colours_and_grade():
    kept = keep_colours((0.80, 0.30, 0.20), (0.95, 0.90, 0.85), 1.0)
    assert max(kept) <= 1.0 + 1e-6 and kept[0] > kept[1] > kept[2]
    base = (0.45, 0.40, 0.35)
    assert dot(grade(base, bright=-0.5), LUMA_709) < dot(grade(base), LUMA_709) < dot(grade(base, bright=0.5), LUMA_709)
    assert grade((0.0, 0.0, 0.0), bright=0.5) == [0.0, 0.0, 0.0], "Pure black must stay 0"
    l_orig = dot(base, LUMA_709)
    for w in (-0.8, 0.8):
        assert abs(dot(grade(base, warm=w), LUMA_709) - l_orig) < 1e-3
    print("PASS KeepColours, pure-black Grade & constant-luma Warmth")


if __name__ == "__main__":
    test_direct_sdr_and_hud_weight()
    test_host_resolve_exp2_and_split()
    test_dynamic_4_10_rim_guard()
    test_skin_mask_and_isolation()
    test_auto_guards_and_prism()
    test_keep_colours_and_grade()
    print("ALL QCN v0.3.0 CPU MATH TESTS PASSED")
    sys.exit(0)
