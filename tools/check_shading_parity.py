#!/usr/bin/env python3
"""
Checks that the offline HD-2D pipeline and the shipped shader are the same
thing: the depth blur pixel by pixel, and the shading constants value by value.

    python3 tools/check_shading_parity.py

WHY THIS EXISTS

Section 13.5 records a fix that was validated in numpy and had no effect
whatsoever on the device: a wide average taken from mip level 6, checked
against an edge-clamped box mean written in numpy and shipped on the strength
of it. The two were never the same operation. The lesson written down at the
time was "validation has to hit the implementation, not a model of the
implementation", and this is that lesson wired up.

It matters twice over for boxDepthField(), because that function's entire
purpose is to BE the numpy filter - hd2d.py has always modelled the shading's
depth read as _box(depth, 4), and the reason the wobble was invisible offline
for so long is that the shader was doing something else. Replacing the mip with
this only helps if "this" really is a sliding box, so that is checked here
rather than assumed.

THE CONSTANTS ARE CHECKED FOR THE SAME REASON, AND THEY HAD ALREADY DRIFTED.
hd2d.py carried OCCLUSION 0.70 / HAZE_CAP 0.30 while the shader pushed 0.55 /
0.22 - a mean shading multiplier of 0.706 against 0.784, so every offline
preview was around ten percent darker than the device, and 19.8/255 different
pixel for pixel. Both repositories described the port as "the same constants,
the same order, the same arithmetic, kept in step by hand". Keeping things in
step by hand is the part that failed, twice, so it is not done by hand now.

Needs a C++ compiler and numpy. Skips cleanly if the model repository is not
alongside, so it can sit in the build without pinning the two together.
"""
from __future__ import annotations

import ctypes
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SRC = os.path.join(ROOT, "app", "src", "main", "cpp", "common", "depth_profile.cpp")

# The reference lives with the training code, which is where the shading maths
# is authored. Kept as a path rather than a copy: two copies of a reference is
# just two things to disagree.
MODEL_REPO = os.path.join(os.path.dirname(ROOT), "RetroAI Model")

SHIM = r"""
#include <cstdint>
#include <vector>
#include "depth_profile.h"
extern "C" void box_field(const uint8_t* src, int w, int h, int r, float* dst) {
    std::vector<float> out;
    retroai::boxDepthField(src, w, h, r, out);
    for (size_t i = 0; i < out.size(); ++i) dst[i] = out[i];
}
extern "C" void row_profile(const uint8_t* src, int w, int h, int r, float* dst) {
    std::vector<float> out;
    retroai::rowDepthProfile(src, w, h, r, out);
    for (size_t i = 0; i < out.size(); ++i) dst[i] = out[i];
}
extern "C" void dynamic_shading(const uint8_t* rgb, const uint8_t* depth,
                                const uint8_t* uiMaskRg, int w, int h,
                                float relief, float occlusion,
                                float hazeCap, float hazeKnee, float* dst) {
    std::vector<float> out;
    retroai::computeDynamicShadingField(rgb, depth, uiMaskRg, w, h,
                                        relief, occlusion, hazeCap, hazeKnee, out);
    for (size_t i = 0; i < out.size(); ++i) dst[i] = out[i];
}
"""

def _ensure_numpy():
    """
    Re-exec under an interpreter that has numpy, if this one does not.

    Gradle invokes these with the system python3, which on a developer Mac
    usually has no numpy - so without this the check prints "skip", exits 0, and
    the build gate silently stops gating. A check that cannot fail is worse than
    no check, because it is also a claim that something was verified.
    """
    try:
        import numpy  # noqa: F401
        return
    except ImportError:
        pass
    import glob
    for cand in glob.glob(os.path.join(os.path.dirname(ROOT), "*", ".venv", "bin", "python")):
        if subprocess.run([cand, "-c", "import numpy"],
                          capture_output=True).returncode == 0:
            os.execv(cand, [cand] + sys.argv)
    print("skip: no interpreter with numpy found")
    raise SystemExit(0)

W, H, RADIUS = 240, 160, 4

# Shader uniform -> hd2d.py constant. Only the ones the shading maths reads;
# the strengths are user-facing and live in the engine preset, not here.
CONSTANTS = {
    "uRelief": "RELIEF",
    "uOcclusion": "OCCLUSION",
    "uHazeCap": "HAZE_CAP",
    "uHazeKnee": "HAZE_KNEE",
    "uDofCentre": "DOF_CENTRE",
    "uDofBand": "DOF_BAND",
    "uDofRadius": "DOF_RADIUS",
    "uBloomThreshold": "BLOOM_THRESHOLD",
    "uBloomRadius": "BLOOM_RADIUS",
}
RENDERER = os.path.join(ROOT, "app", "src", "main", "cpp", "render", "gl_renderer.cpp")


def shader_constants():
    """
    The literals the renderer pushes, read from the glUniform1f calls.

    Deliberately parsed out of the source rather than duplicated here: a table
    of "what the shader uses" maintained next to the check is one more copy to
    fall out of step, which is the whole defect being guarded against.
    """
    import re
    text = open(RENDERER).read()
    found = {}
    for uni, _ in CONSTANTS.items():
        # glUniform1f(uni_.foo, 0.55f);  - the member name is the uniform's
        # without the leading u and lower-cased first letter.
        member = uni[1].lower() + uni[2:]
        m = re.search(r"glUniform1f\(uni_\." + member + r",\s*([0-9.]+)f\)", text)
        if m:
            found[uni] = float(m.group(1))
            continue
        # Not every constant is pushed at a call site any more. The bloom's
        # threshold and radius are consumed by the prepass that computes the
        # bleed, not by the composite that samples the result, so they live as
        # named constants instead - "kBloomRadius" for "uBloomRadius".
        m = re.search(r"constexpr float k" + uni[1:] + r"\s*=\s*([0-9.]+)f", text)
        if m:
            found[uni] = float(m.group(1))
    return found


def main() -> int:
    _ensure_numpy()
    import numpy as np
    if not os.path.isdir(MODEL_REPO):
        print(f"skip: no model repository at {MODEL_REPO}")
        return 0
    sys.path.insert(0, MODEL_REPO)
    try:
        from retroai.hd2d import _box
    except ImportError as e:
        print(f"skip: cannot import the reference ({e})")
        return 0

    with tempfile.TemporaryDirectory() as tmp:
        shim = os.path.join(tmp, "shim.cpp")
        with open(shim, "w") as f:
            f.write(SHIM)
        lib = os.path.join(tmp, "libdepth.so")
        cmd = ["c++", "-std=c++17", "-O2", "-shared", "-fPIC",
               f"-I{os.path.dirname(SRC)}", SRC, shim, "-o", lib]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print("FAIL could not compile depth_profile.cpp for the host")
            print(r.stderr.strip())
            return 1

        dll = ctypes.CDLL(lib)
        dll.box_field.argtypes = [ctypes.POINTER(ctypes.c_uint8), ctypes.c_int,
                                  ctypes.c_int, ctypes.c_int,
                                  ctypes.POINTER(ctypes.c_float)]

        rng = np.random.default_rng(0)
        worst = 0.0
        # Noise finds disagreement anywhere; the ramp and the step are the two
        # shapes the edge handling can get wrong without noise noticing, since
        # a clamped and a zero-padded border differ most where the border is
        # not near the mean.
        cases = {
            "uniform noise": rng.integers(0, 256, (H, W), dtype=np.uint8),
            "vertical ramp": np.tile(np.linspace(0, 255, H, dtype=np.uint8)[:, None], (1, W)),
            "bright edges": np.pad(np.zeros((H - 20, W - 20), np.uint8), 10,
                                   constant_values=255),
            "flat mid": np.full((H, W), 128, np.uint8),
        }
        for name, src in cases.items():
            out = np.zeros(H * W, np.float32)
            dll.box_field(src.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)),
                          W, H, RADIUS,
                          out.ctypes.data_as(ctypes.POINTER(ctypes.c_float)))
            want = _box(src.astype("float32") / 255.0, RADIUS)
            err = float(np.abs(out.reshape(H, W) - want).max())
            worst = max(worst, err)
            status = "ok  " if err < 1e-5 else "FAIL"
            print(f"{status}  {name:<16} max |C++ - numpy| = {err:.2e}")

    if worst >= 1e-5:
        print(f"\nFAILED: worst disagreement {worst:.2e}, tolerance 1e-5")
        return 1
    print(f"boxDepthField matches hd2d._box to {worst:.1e}\n")

    from retroai import hd2d

    # Pixel-by-pixel parity check for computeDynamicShadingField vs hd2d.shading_field
    with tempfile.TemporaryDirectory() as tmp2:
        shim = os.path.join(tmp2, "shim.cpp")
        with open(shim, "w") as f:
            f.write(SHIM)
        lib = os.path.join(tmp2, "libdepth.so")
        cmd = ["c++", "-std=c++17", "-O2", "-shared", "-fPIC",
               f"-I{os.path.dirname(SRC)}", SRC, shim, "-o", lib]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print("FAIL could not compile depth_profile.cpp for dynamic_shading parity")
            print(r.stderr.strip())
            return 1
        dll2 = ctypes.CDLL(lib)
        dll2.dynamic_shading.argtypes = [
            ctypes.POINTER(ctypes.c_uint8), ctypes.POINTER(ctypes.c_uint8),
            ctypes.POINTER(ctypes.c_uint8), ctypes.c_int, ctypes.c_int,
            ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float,
            ctypes.POINTER(ctypes.c_float),
        ]

        rng2 = np.random.default_rng(7)
        rgb1 = rng2.integers(20, 230, (H, W, 3), dtype=np.uint8)
        dep1 = np.full((H, W), 20, dtype=np.uint8)
        dep1[60:130, 70:170] = 190
        ui1 = np.zeros((H, W, 2), dtype=np.uint8)

        rgb2 = rng2.integers(30, 200, (H, W, 3), dtype=np.uint8)
        rgb2[10:50, 170:225] = 250
        dep2 = np.tile(np.linspace(40, 210, H, dtype=np.uint8)[:, None], (1, W))
        dep2[70:110, 90:140] = 230
        ui2 = np.zeros((H, W, 2), dtype=np.uint8)
        ui2[125:, :, 0] = 255

        worst_dyn = 0.0
        for label, r_u8, d_u8, u_u8 in (
            ("silhouette_sky", rgb1, dep1, ui1),
            ("sloped_room_ui", rgb2, dep2, ui2),
        ):
            out = np.zeros(H * W, np.float32)
            dll2.dynamic_shading(
                r_u8.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)),
                d_u8.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)),
                u_u8.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)),
                W, H,
                float(hd2d.RELIEF), float(hd2d.OCCLUSION),
                float(hd2d.HAZE_CAP), float(hd2d.HAZE_KNEE),
                out.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            )
            want = hd2d.shading_field(
                r_u8.astype("float32") / 255.0,
                d_u8.astype("float32") / 255.0,
                u_u8[..., 0].astype("float32") / 255.0,
            )
            err = float(np.abs(out.reshape(H, W) - want).max())
            worst_dyn = max(worst_dyn, err)
            status = "ok  " if err < 1e-3 else "FAIL"
            print(f"{status}  {label:<16} max |C++ - numpy| = {err:.2e}")
        if worst_dyn >= 1e-3:
            print(f"\nFAILED: dynamic_shading disagreement {worst_dyn:.2e}, tolerance 1e-3")
            return 1
        print(f"computeDynamicShadingField matches hd2d.shading_field to {worst_dyn:.1e}\n")

    shader = shader_constants()
    bad = []
    for uni, name in sorted(CONSTANTS.items()):
        if uni not in shader:
            # NOT a skip. A constant this table names but the parser cannot
            # find means the renderer moved and the check silently stopped
            # covering it - which is the exact moment it stops being worth
            # anything. Measured: replacing the bloom ring with a prepass took
            # two constants out of glUniform1f calls, and this printed "skip"
            # twice and exited 0, reporting that everything agreed.
            print(f"FAIL  {uni:<16} not found in gl_renderer.cpp - the parser "
                  f"is out of date, not the constant")
            bad.append(uni)
            continue
        theirs = getattr(hd2d, name, None)
        if theirs is None:
            print(f"skip  {uni:<16} no hd2d.{name}")
            continue
        ok = abs(shader[uni] - float(theirs)) < 1e-6
        print(f"{'ok  ' if ok else 'FAIL'}  {uni:<16} shader {shader[uni]:<8g} "
              f"hd2d.{name} {theirs:g}")
        if not ok:
            bad.append(uni)
    if bad:
        print(f"\nFAILED: {len(bad)} constant(s) differ between the shader and "
              f"hd2d.py, or could not be read out of the shader at all. The "
              f"shader ships, so it wins - fix hd2d.py, or teach "
              f"shader_constants() where the value moved to.")
        return 1
    print(f"\n{len(CONSTANTS)} shading constants agree")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
