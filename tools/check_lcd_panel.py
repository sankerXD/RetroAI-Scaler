#!/usr/bin/env python3
"""
Checks the reflective LCD panel's geometry and its lag, against the shader.

Two failures this exists to catch, both of which have already happened once to
the CRT masks and cost months of nobody noticing (AGENT.md section 3):

  1. A GRID THAT IS ALSO A DIMMER. The cell matrix is normalised over one cell
     so the strength slider moves the grid and nothing else. Get the
     normalisation wrong and every notch of it is a brightness control too,
     fighting the reflective tone curve, which sets the white point on purpose.

  2. A COLOUR CAST FROM THE SUBPIXEL STRIPES. The GBC cell carries an RGB triad,
     and any triad drawn against an integer scale can beat against it. The CRT
     mask did exactly this: 12% channel imbalance at 25% strength, 29% at 50%,
     invisible in review because it was tuned at the one scale where 3 divides k.

Plus the lag, where the interesting property is not the decay rate but that it
CONVERGES: an 8-bit accumulator whose step rounds to zero freezes a few levels
short of its target and leaves a permanent smear over everything that ever
moved.

    python3 tools/check_lcd_panel.py

Exits non-zero on any failure. Mirrors the maths in AI_SCALER_FRAG_SRC and
GHOST_FRAG_SRC in app/src/main/cpp/render/gl_renderer.cpp - if one changes, this
has to change with it, which is the point.
"""
import math
import os
import re
import sys

FAILURES = []

SHADER = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                      "app", "src", "main", "cpp", "render", "gl_renderer.cpp")


def shader_constants():
    """
    Reads the panel's constants out of the shader instead of restating them.

    Restating them is how "the offline pipeline and the shipped shader are kept
    in step by hand" turned into a 10% brightness difference nobody had noticed
    (AGENT.md 13). A check holding its own copy of the numbers passes happily
    while the thing it checks has moved.
    """
    with open(SHADER, encoding="utf-8") as fh:
        text = fh.read()

    def pair(name):
        m = re.search(rf"float {name}\s*=\s*gbc \? ([0-9.]+) : ([0-9.]+);", text)
        if not m:
            raise SystemExit(f"check_lcd_panel: cannot find '{name}' in {SHADER}")
        return float(m.group(1)), float(m.group(2))

    fill_x_gbc, fill_x_gb = pair("fillX")
    fill_y_gbc, fill_y_gb = pair("fillY")

    m = re.search(r"float gap = mix\(1\.0, gbc \? ([0-9.]+) : ([0-9.]+), s\);", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the gap level")
    gap_gbc, gap_gb = float(m.group(1)), float(m.group(2))

    m = re.search(r"float sp = gbc \? ([0-9.]+) \* s \* smoothstep\(([0-9.]+), ([0-9.]+), k\)", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the subpixel strength")
    sp_max, sp_lo, sp_hi = (float(g) for g in m.groups())

    # The normaliser is taken as an EXPRESSION, not recomputed here.
    #
    # Recomputing it from the fill and gap is what a first version did, and it
    # meant the one check that exists to catch "the grid is also a dimmer"
    # could not catch it: the check derived the right normaliser no matter what
    # the shader divided by, and a deliberately broken shader passed. What is
    # verified has to be what the shader actually evaluates.
    m = re.search(r"grid /= max\((.+?), 1e-3\);", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the grid normaliser")
    norm_expr = m.group(1)

    knots = re.findall(r"vec3 c[0-3] = vec3\(([-0-9., ]+)\);", text)
    if len(knots) < 4:
        raise SystemExit("check_lcd_panel: cannot find the DMG ramp knots")
    ramp = [tuple(float(v) for v in k.split(",")) for k in knots[:4]]

    m = re.search(r"return vec3\(dot\(c, vec3\(([-0-9., ]+)\)\),\s*"
                  r"dot\(c, vec3\(([-0-9., ]+)\)\),\s*"
                  r"dot\(c, vec3\(([-0-9., ]+)\)\)\);", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the GBC colour matrix")
    gbc_rows = [tuple(float(v) for v in g.split(",")) for g in m.groups()]

    m = re.search(r"lin \*= mix\(([0-9.]+), ([0-9.]+), glare\);", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the panel level")
    level = (float(m.group(1)), float(m.group(2)))

    m = re.search(r"if \(gbc\) lin \*= ([0-9.]+);", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the colour-filter loss")
    filter_loss = float(m.group(1))

    m = re.search(r"lin = max\(lin, vec3\(([0-9.]+) \* pow\(L, 1\.5\)\)\);", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the black lift")
    black_lift = float(m.group(1))

    # There must be no additive bright region. Two were tried and both were
    # rejected on the device (a centre highlight read as a smudge, a lit
    # perimeter as a white frame around dark games), so this asserts the
    # ABSENCE of one - a check that would otherwise only ever be written after
    # the third attempt.
    stray = re.search(r"lin \+= vec3\(", text)

    # Taken as an expression for the same reason the grid normaliser is: this
    # decides how bright the panel reads, and a check holding its own copy of
    # it would be verifying a formula that nothing runs.
    m = re.search(r"float L = clamp\((.+?), 0\.0, 1\.0\);", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the illumination term")
    light_expr = m.group(1)

    m = re.search(r"lin \*= 1\.0 - ([0-9.]+) \* dot\(vig, vig\) \* glare;", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the bezel vignette")
    vignette = float(m.group(1))

    return {
        "has_additive_light": stray is not None,
        "vignette": vignette,
        "level": level,
        "filter_loss": filter_loss,
        "black_lift": black_lift,
        "light_expr": light_expr,
        "fill": {True: (fill_x_gbc, fill_y_gbc), False: (fill_x_gb, fill_y_gb)},
        "gap": {True: gap_gbc, False: gap_gb},
        "sp": (sp_max, sp_lo, sp_hi),
        "norm_expr": norm_expr,
        "ramp": ramp,
        "gbc_rows": gbc_rows,
    }


C = shader_constants()

# GLSL mix() is the only call in the normaliser; everything else is arithmetic
# both languages spell the same way.
_MIX = re.compile(r"mix\(([^(),]+),([^(),]+),([^(),]+)\)")


def eval_glsl(expr, env):
    while True:
        expanded = _MIX.sub(r"((\1) + ((\2) - (\1)) * (\3))", expr)
        if expanded == expr:
            break
        expr = expanded
    return eval(expr, {"__builtins__": {}}, env)  # our own source, no input


def grid_norm(gbc, gap, sp):
    fill_x, fill_y = C["fill"][gbc]
    return eval_glsl(C["norm_expr"],
                     {"gap": gap, "sp": sp, "fillX": fill_x, "fillY": fill_y})


def check(name, ok, detail=""):
    print(f"{'ok  ' if ok else 'FAIL'}  {name}{('  ' + detail) if detail else ''}")
    if not ok:
        FAILURES.append(name)


def band_cover(x0, w, lo, hi):
    """Fraction of the window [x0, x0+w] inside the band [lo, hi], period 1."""
    x1 = x0 + w
    c = max(0.0, min(x1, hi) - max(x0, lo))
    c += max(0.0, min(x1, hi + 1.0) - max(x0, lo + 1.0))
    return c / max(w, 1e-6)


def smoothstep(a, b, x):
    t = min(max((x - a) / (b - a), 0.0), 1.0)
    return t * t * (3.0 - 2.0 * t)


def cell_samples(k, gbc, strength):
    """
    Every screen pixel covering one game pixel, as the shader sees it.

    A game pixel is k screen pixels wide, so screen pixel j sits at
    gx = (j+0.5)/k with a window of w = 1/k - which the shader folds to
    x0 = fract(gx - 0.5*w) = j/k.
    """
    fill_x, fill_y = C["fill"][gbc]
    lo_x, hi_x = 0.5 - 0.5 * fill_x, 0.5 + 0.5 * fill_x
    lo_y, hi_y = 0.5 - 0.5 * fill_y, 0.5 + 0.5 * fill_y
    w = min(1.0 / k, 1.0)
    gap = 1.0 + (C["gap"][gbc] - 1.0) * strength
    sp_max, sp_lo, sp_hi = C["sp"]
    sp = sp_max * strength * smoothstep(sp_lo, sp_hi, k) if gbc else 0.0
    norm = grid_norm(gbc, gap, sp)

    out = []
    for jy in range(k):
        cov_y = band_cover(jy / k, w, lo_y, hi_y)
        for jx in range(k):
            cov_x = band_cover(jx / k, w, lo_x, hi_x)
            cov_c = [cov_x, cov_x, cov_x]
            if sp > 0.001:
                sub = fill_x / 3.0
                bands = [band_cover(jx / k, w, lo_x, lo_x + sub),
                         band_cover(jx / k, w, lo_x + sub, lo_x + 2.0 * sub),
                         band_cover(jx / k, w, lo_x + 2.0 * sub, hi_x)]
                cov_c = [c + (b - c) * sp for c, b in zip(cov_c, bands)]
            out.append([(gap + (1.0 - gap) * (c * cov_y)) / max(norm, 1e-3)
                        for c in cov_c])
    return out


def crt_constants():
    """The CRT mask's own numbers, read from the same shader."""
    with open(SHADER, encoding="utf-8") as fh:
        text = fh.read()
    m = re.search(r"const float CHROMA = ([0-9.]+);", text)
    if not m:
        raise SystemExit("check_lcd_panel: cannot find the CRT chroma dial")
    if not re.search(r"float light = 1\.0 \+ s \* \(1\.0 / duty - 1\.0\);", text):
        raise SystemExit("check_lcd_panel: the CRT mask is not the mean-1 pair")
    # The pixel-grid construction is the fix; assert it is still what runs.
    if not re.search(r"float j = mod\(floor\(fract\(g\.x\) \* k\) \+ shift, k\);", text):
        raise SystemExit("check_lcd_panel: the CRT mask is not on the pixel grid")
    return {"chroma": float(m.group(1))}


CRT = crt_constants()


def crt_samples(k, mask_type, s):
    """
    One game pixel of the CRT mask, column by column, as the shader computes it.

    No area weighting anywhere: k is a whole number, so every column is
    unambiguously one phosphor or a guard. That is the property the moire fix
    rests on, so the model has to have it too or it is checking something else.
    """
    chroma = CRT["chroma"]
    half = int(k * 0.5 + 0.5)
    b1 = int(k / 3.0 + 0.5)
    b2 = int(2.0 * k / 3.0 + 0.5)
    lit_n = max(1, b1 - 1)
    duty = 3.0 * lit_n / k
    dark = 1.0 - s
    light = 1.0 + s * (1.0 / duty - 1.0)
    lit_rows = max(1, int(k * 0.5 + 0.5))

    if k < 3:
        return [[1.0, 1.0, 1.0]]      # no triad fits; the mask draws nothing

    out = []
    # Two game rows for the staggered masks, so both shift phases are measured
    # together - a mask that is balanced on one row and not the other is still
    # a colour cast, just a slower one.
    for row in range(2 if mask_type in (2, 3) else 1):
        shift = 0 if row % 2 == 0 else half
        for jy in range(k):
            for jx in range(k):
                j = (jx + shift) % k
                c = 0 if j < b1 else (1 if j < b2 else 2)
                start = 0 if j < b1 else (b1 if j < b2 else b2)
                lit = 1.0 if (j - start) < lit_n else 0.0
                own = [0.0, 0.0, 0.0]
                if lit:
                    own[c] = 1.0
                sel = [lit + (o * 3.0 - lit) * chroma for o in own]
                m = [dark + (light - dark) * v for v in sel]
                if mask_type == 2:
                    sy = s * 0.4
                    v = (1.0 + sy * (k / lit_rows - 1.0)) if jy < lit_rows else (1.0 - sy)
                    m = [x * v for x in m]
                out.append(m)
    return out


def check_crt():
    """
    The CRT masks, which had no coverage at all until the moire report.

    Two things went unmeasured and both were real. The pair dark = 1-s,
    light = 1+0.6s has a mean of 1 - 0.467s, so the mask dimmed the picture by
    up to 47% - measured at 31% on the device. And the three stripes filled the
    triad edge to edge, which made the mask a pure CHROMA modulation: its
    luminance sum was constant, so the only thing it could do at a stripe width
    of 1.7 screen pixels was beat.
    """
    for name, mt in (("aperture", 1), ("shadow", 2), ("slot", 3)):
        worst_level, worst_imbalance, worst_peak = 0.0, 0.0, 0.0
        for k in range(1, 13):
            for s in (0.15, 0.30, 0.55, 0.80, 1.0):
                px = crt_samples(k, mt, s)
                n = len(px)
                means = [sum(p[c] for p in px) / n for c in range(3)]
                worst_level = max(worst_level, abs(sum(means) / 3.0 - 1.0))
                worst_imbalance = max(worst_imbalance, max(means) - min(means))
                if s <= 0.6:
                    worst_peak = max(worst_peak, max(max(p) for p in px))
        check(f"{name} keeps the picture's brightness at every scale",
              worst_level < 1e-9, f"worst drift {worst_level:.2e}")
        check(f"{name} stays channel balanced at every scale",
              worst_imbalance < 1e-9, f"worst imbalance {worst_imbalance:.2e}")
        # An energy-conserving mask MUST boost what it leaves lit, so at full
        # strength it clips highlights - that is the slider's job to trade, and
        # the old mask avoided it only by dimming the whole picture instead.
        # What must not happen is clipping at the strengths people actually use.
        check(f"{name} does not blow out highlights in normal use",
              worst_peak < 2.6, f"peak {worst_peak:.2f}x at s<=0.6")

    # The point of the whole change: at the scales this app actually runs, the
    # mask must modulate BRIGHTNESS, not just colour. A mask whose luminance is
    # flat has nothing the eye can resolve and everything it can beat with.
    for k, label in ((4, "PS1/MD"), (5, "GBA"), (6, "GBC"), (7, "GB at 1080p")):
        px = crt_samples(k, 1, 0.55)
        luma = [0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2] for p in px]
        swing = (max(luma) - min(luma)) / (sum(luma) / len(luma))
        check(f"aperture has a visible luminance grille at k={k} ({label})",
              swing > 0.25, f"luma swing {swing * 100:.0f}%")


def check_geometry():
    # The picture is drawn at a whole multiple of the native resolution
    # (section 3), so these are every scale that can actually occur.
    for gbc in (False, True):
        name = "GBC" if gbc else "GB"
        worst_level, worst_imbalance = 0.0, 0.0
        for k in range(1, 9):
            for strength in (0.15, 0.30, 0.55, 0.80, 1.0):
                px = cell_samples(k, gbc, strength)
                n = len(px)
                means = [sum(p[c] for p in px) / n for c in range(3)]
                # A white field must come out of the grid at the level it went
                # in at. The subpixel tint is energy neutral per channel, so the
                # mean of the product is the mean of the grid.
                worst_level = max(worst_level, abs(sum(means) / 3.0 - 1.0))
                worst_imbalance = max(worst_imbalance, max(means) - min(means))
        check(f"{name} cell grid is not a dimmer at any scale",
              worst_level < 1e-6, f"worst drift {worst_level:.2e}")
        check(f"{name} panel adds no colour cast at any scale",
              worst_imbalance < 1e-6, f"worst imbalance {worst_imbalance:.2e}")

    # Below three output pixels per game pixel there is no triad to resolve -
    # one screen pixel spans more than a whole stripe, so what would survive is
    # not a triad but a fixed warm/cool split of every game pixel. The honest
    # answer is no stripes at all, which is where the k fade takes it.
    for k in (1, 2):
        px = cell_samples(k, True, 1.0)
        spread = max(max(p) - min(p) for p in px)
        check(f"GBC subpixels are not drawn at k={k}",
              spread < 1e-9, f"per-pixel channel spread {spread:.2e}")

    # ...and above it they must actually be there, or the code is dead.
    px = cell_samples(6, True, 1.0)
    spread = max(max(p) - min(p) for p in px)
    check("GBC subpixels are resolved at k=6", spread > 0.2, f"spread {spread:.2f}")


def dmg_ramp(t):
    c0, c1, c2, c3 = C["ramp"]
    s = min(max(t, 0.0), 1.0) * 3.0
    def mix(a, b, u):
        u = min(max(u, 0.0), 1.0)
        return tuple(x + (y - x) * u for x, y in zip(a, b))
    c = mix(c0, c1, s)
    c = mix(c, c2, s - 1.0)
    return mix(c, c3, s - 2.0)


def check_palette():
    # The four DMG shades, as the ramp's knots. Quantising to them would be
    # more faithful to the hardware and would throw away every intermediate
    # value the upscaler produced - so they set the ramp instead.
    knots = {0.0: "#0f380f", 1 / 3: "#306230", 2 / 3: "#8bac0f", 1.0: "#9bbc0f"}
    worst = 0.0
    for t, hex_code in knots.items():
        want = tuple((int(hex_code[1 + 2 * i:3 + 2 * i], 16) / 255.0) ** 2.2
                     for i in range(3))
        got = dmg_ramp(t)
        worst = max(worst, max(abs(a - b) for a, b in zip(want, got)))
    check("DMG ramp passes through all four shades", worst < 5e-4,
          f"worst error {worst:.2e}")

    lumas = [0.299 * r + 0.587 * g + 0.114 * b
             for r, g, b in (dmg_ramp(i / 64.0) for i in range(65))]
    rising = all(b >= a - 1e-9 for a, b in zip(lumas, lumas[1:]))
    check("DMG ramp is monotonic", rising)

    # The GBC matrix undoes the compensation its artists worked in. Every row
    # has to sum to 1 or white picks up a tint, which is the one error that
    # would show on a title screen before anything else.
    #
    # This is also the check that catches the matrix being transposed. The
    # original is written out by ROW in its source comments and consumed by
    # COLUMN by the GLSL mat4 constructor - the two readings are different
    # matrices, and only the one whose rows sum to 1 is the right one.
    worst = max(abs(sum(r) - 1.0) for r in C["gbc_rows"])
    check("GBC colour matrix keeps white white", worst < 1e-9,
          f"worst row sum error {worst:.2e}")


def panel_white(gbc, glare, at_edge=False):
    """
    What a full-white game frame comes out as, in sRGB.

    The grid is left out on purpose: it is normalised to a mean of 1 over a
    cell (checked separately), so it moves no level. What is measured here is
    the tone chain alone.

    at_edge picks the darkest corner (the bezel's shading) rather than the
    middle, which is the only place on the panel that differs at all.
    """
    lin = list(dmg_ramp(1.0)) if not gbc else [c * 0.91 for c in (1.0, 1.0, 1.0)]

    L = min(max(eval_glsl(C["light_expr"], {"glare": glare}), 0.0), 1.0)

    lin = [max(v, C["black_lift"] * L ** 1.5) for v in lin]
    gam = max(1.0 - 0.45 * L ** 1.2, 0.55)
    lin = [v ** gam for v in lin]
    cast = (0.985, 1.0, 0.955) if gbc else (0.97, 1.0, 0.94)
    lin = [v * (1.0 + (c - 1.0) * L) for v, c in zip(lin, cast)]

    lo, hi = C["level"]
    lin = [v * (lo + (hi - lo) * glare) for v in lin]
    if gbc:
        lin = [v * C["filter_loss"] for v in lin]
    # dot(vig, vig) reaches 2 in the corners, 0 in the middle.
    lin = [v * (1.0 - C["vignette"] * (2.0 if at_edge else 0.0) * glare) for v in lin]

    return [min(max(v, 0.0), 1.0) ** (1 / 2.2) for v in lin]


def check_level():
    """
    The panel must never look like a backlit screen.

    The first version keyed the black lift, the tone curve and the colour cast
    off the light level and then painted the result at full display brightness.
    Turning the light down changed the CONTRAST and not the BRIGHTNESS, which
    is backwards - a reflective panel returns a fraction of what falls on it,
    and that gap is most of why a Game Boy looks like a Game Boy. On device it
    read as "still too bright at 8%".
    """
    # No bright region anywhere on the panel, at any setting.
    #
    # This is the third attempt at the illumination and the first two both
    # failed the same way: a centre gaussian read as a smudge on the glass, a
    # lit perimeter as a white frame around dark games. Neither was caught by
    # any measurement - both were caught by looking at the device - so what is
    # pinned here is the shape of the model rather than a number.
    check("no additive light patch anywhere on the panel",
          not C["has_additive_light"])

    for gbc in (False, True):
        name = "GBC" if gbc else "GB"
        # The bottom of the slider is what someone picks for a dim room, and it
        # has to actually be dim.
        dim = max(panel_white(gbc, 0.08))
        check(f"{name} at 8% ambient is a dim panel", dim < 0.55,
              f"peak channel {dim:.3f} sRGB")

        # Even in full sun it stays under display white or the illusion is gone.
        hot = max(panel_white(gbc, 1.0))
        check(f"{name} never reaches display white", hot < 0.98,
              f"peak channel {hot:.3f} sRGB")

        # And the slider has to move brightness, monotonically, over its whole
        # travel - that is the property that was missing.
        levels = [max(panel_white(gbc, g / 20.0)) for g in range(21)]
        rising = all(b > a for a, b in zip(levels, levels[1:]))
        check(f"{name} ambient slider raises the level throughout", rising,
              f"{levels[0]:.3f} -> {levels[-1]:.3f} sRGB")

        # The bezel's shading is the only spatial variation left. It has to
        # stay well under the threshold where it becomes a shape of its own -
        # which is exactly what the lit perimeter crossed.
        middle = max(panel_white(gbc, 1.0, at_edge=False))
        corner = max(panel_white(gbc, 1.0, at_edge=True))
        spread = (middle - corner) / max(middle, 1e-6)
        check(f"{name} bezel shading stays subtle", spread < 0.12,
              f"corner is {spread * 100:.1f}% below the middle")


def ghost_step(prev, src, rise, fall):
    d = src - prev
    rate = rise if d >= 0.0 else fall
    nxt = prev + d * rate
    return src if abs(d) * rate <= 0.6 / 255.0 else nxt


def taus(ghost):
    tau_rise = 160.0 * ghost ** 1.5
    return tau_rise, tau_rise * 0.30


def rates(ghost, dt_ms=16.7):
    tau_rise, tau_fall = taus(ghost)
    rise = 1.0 - math.exp(-dt_ms / tau_rise) if tau_rise > 0.5 else 1.0
    fall = 1.0 - math.exp(-dt_ms / tau_fall) if tau_fall > 0.5 else 1.0
    return rise, fall


def quantise(v):
    return round(min(max(v, 0.0), 1.0) * 255.0) / 255.0


def check_ghost():
    # Going brighter is the slow direction on a twisted-nematic cell - it is
    # driven dark and relaxes light - which is what puts the trail BEHIND a
    # moving sprite instead of around it. Symmetric rates are motion blur, not
    # Game Boy ghosting, no matter how they are tuned.
    #
    # Asserted on the TIME CONSTANTS, which are the model. The per-frame rates
    # both saturate towards 1 as the panel gets fast, so their ratio compresses
    # at the bottom of the slider without the model having changed.
    for ghost in (0.25, 0.5, 0.75, 1.0):
        rise, fall = rates(ghost)
        tr, tf = taus(ghost)
        check(f"ghost {ghost:.2f}: brightening lags darkening",
              tf < tr * 0.5 and rise < fall,
              f"tau {tr:.0f}/{tf:.0f}ms, rate {rise:.3f}/{fall:.3f}")

    # No part of the slider may be inert. Below one frame there is nothing to
    # see, and a control whose first quarter does nothing reads as broken.
    tr, _ = taus(0.25)
    check("the bottom of the ghost slider still lags a frame", tr > 16.7,
          f"tau {tr:.1f}ms at 25%")

    # The convergence test, run through the same 8-bit quantisation the RGBA8
    # history imposes, against the nearest value that history can actually
    # hold. Without the snap this settles several levels short and stops - and
    # with the snap keyed to the DISTANCE rather than the step, it still does,
    # at the slow end where the step is smallest.
    for ghost in (0.25, 0.5, 0.75, 1.0):
        rise, fall = rates(ghost)
        for src, start in ((1.0, 0.0), (0.0, 1.0), (0.5, 0.2), (0.2, 0.5)):
            v = start
            for _ in range(600):
                v = quantise(ghost_step(v, src, rise, fall))
            check(f"ghost {ghost:.2f}: {start} -> {src} converges exactly",
                  abs(v - quantise(src)) < 1e-9, f"settled at {v:.5f}")

    # It must approach from one side. An accumulator that overshoots turns a
    # trail into a ring around moving objects.
    rise, fall = rates(1.0)
    v, over = 0.0, False
    for _ in range(400):
        v = quantise(ghost_step(v, 1.0, rise, fall))
        over = over or v > 1.0 + 1e-9
    check("ghost does not overshoot", not over)

    # A slider at zero has to be free, not merely fast: the pass is skipped
    # entirely, so this is the value that decides whether it runs at all.
    check("ghost 0 is an instant panel", rates(0.0) == (1.0, 1.0))


def main():
    check_crt()
    check_geometry()
    check_palette()
    check_level()
    check_ghost()
    print()
    if FAILURES:
        print(f"{len(FAILURES)} check(s) failed:")
        for f in FAILURES:
            print(f"  - {f}")
        return 1
    print("LCD panel checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
