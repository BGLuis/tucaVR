import sys

sys.dont_write_bytecode = True
"""
Parametric geometric model for the tucaVR tamarutaca (mantis shrimp) and ocean wave.
Single source of truth deriving:
  - SVG vectors: simbolo.svg (512x512), logo_final.svg (778x300), logo_lockup.svg (680x228), splash SVG
  - Native 60fps Lottie intro: intro.json (1400x560, 156 frames @ 60fps = 2.600s)
  - Android VectorDrawables: ic_launcher_foreground.xml, ic_launcher_monochrome.xml,
    brand_symbol.xml, brand_logo_lockup.xml
"""

import math
import re

# --- Color Palette Tokens (Canonical Brand Palette) ---
DEEP_TEAL = "#0B4650"
CYAN_TURQUOISE = "#16B3B0"
LIGHT_AQUA = "#63D9D2"
DARK_TEAL = "#11808A"
PALE_CYAN_FOAM = "#D9F6F2"
FLAME_ORANGE = "#FF6B00"
WARM_ORANGE = "#FF8F45"
CRIMSON_RED = "#E2452B"
GOLDEN_YELLOW = "#FFC247"
EMERALD_GREEN = "#2ED3A2"
VOID_BG = "#121212"
PALE_CYAN_TEXT = "#F2FBFA"

# "Sea floor" background shared by vr_splash.png and intro.json: an elliptical
# radial gradient with the canvas' 2.5:1 aspect, centred on the 1400x560 canvas.
# Its outer radius stops short of the canvas edges so the whole border is exactly
# #000000, the colour Horizon OS draws around the splash; any other edge colour
# shows up as a visible box (commit 577596a).
SEA_FLOOR_CENTER = "#041C20"  # DEEP_TEAL at 40% so the #0B4650 symbol disk still stands out
SEA_FLOOR_EDGE = "#000000"
SEA_FLOOR_RADIUS_Y = 264.0
SEA_FLOOR_ASPECT = 1400.0 / 560.0

# Frameless horizontal lockup viewport (trimmed around symbol + wordmark in 778x300 space)
LOCKUP_OFFSET_X = 42.0
LOCKUP_OFFSET_Y = 36.0
LOCKUP_VIEWPORT_W = 680
LOCKUP_VIEWPORT_H = 228

# Intro animation timing (native 60 fps, played at 1.0x)
INTRO_FPS = 60
INTRO_FRAMES = 156  # 2.600 s @ 60 fps

# Legacy-format keyframe easing: "o" is the outgoing handle of the keyframe that
# carries it and "i" the incoming handle of the next one, i.e.
# cubic-bezier(o.x, o.y, i.x, i.y) of that segment.
EASE_OUT = {"o": {"x": [0.22], "y": [1.0]}, "i": {"x": [0.36], "y": [1.0]}}
EASE_OUT_QUART = {"o": {"x": [0.16], "y": [1.0]}, "i": {"x": [0.3], "y": [1.0]}}
EASE_IN_OUT = {"o": {"x": [0.42], "y": [0.0]}, "i": {"x": [0.58], "y": [1.0]}}
EASE_COIL = {"o": {"x": [0.45], "y": [0.0]}, "i": {"x": [0.25], "y": [1.0]}}
EASE_STRIKE = {"o": {"x": [0.12], "y": [1.0]}, "i": {"x": [0.22], "y": [1.0]}}
EASE_POP = {"o": {"x": [0.2], "y": [1.0]}, "i": {"x": [0.4], "y": [1.0]}}


def _fmt(val: float, decimals: int = 3) -> str:
    s = f"{val:.{decimals}f}".rstrip("0").rstrip(".")
    return "0" if s in ("", "-0") else s


def _fmt_pt(x: float, y: float, decimals: int = 3) -> str:
    return f"{_fmt(x, decimals)} {_fmt(y, decimals)}"


def _circle_path(cx: float, cy: float, r: float) -> str:
    k = 0.5522847498 * r
    return (
        f"M{_fmt_pt(cx, cy + r)}"
        f"C{_fmt_pt(cx + k, cy + r)} {_fmt_pt(cx + r, cy + k)} {_fmt_pt(cx + r, cy)}"
        f"C{_fmt_pt(cx + r, cy - k)} {_fmt_pt(cx + k, cy - r)} {_fmt_pt(cx, cy - r)}"
        f"C{_fmt_pt(cx - k, cy - r)} {_fmt_pt(cx - r, cy - k)} {_fmt_pt(cx - r, cy)}"
        f"C{_fmt_pt(cx - r, cy + k)} {_fmt_pt(cx - k, cy + r)} {_fmt_pt(cx, cy + r)}Z"
    )


def _ellipse_path(cx: float, cy: float, rx: float, ry: float, angle_deg: float) -> str:
    k = 0.5522847498
    rad = math.radians(angle_deg)
    ca, sa = math.cos(rad), math.sin(rad)

    def pt(x: float, y: float):
        return (cx + x * ca - y * sa, cy + x * sa + y * ca)

    p0 = pt(rx, 0)
    c1, c2, p1 = pt(rx, ry * k), pt(rx * k, ry), pt(0, ry)
    c3, c4, p2 = pt(-rx * k, ry), pt(-rx, ry * k), pt(-rx, 0)
    c5, c6, p3 = pt(-rx, -ry * k), pt(-rx * k, -ry), pt(0, -ry)
    c7, c8 = pt(rx * k, -ry), pt(rx, -ry * k)
    return (
        f"M{_fmt_pt(*p0)}"
        f"C{_fmt_pt(*c1)} {_fmt_pt(*c2)} {_fmt_pt(*p1)}"
        f"C{_fmt_pt(*c3)} {_fmt_pt(*c4)} {_fmt_pt(*p2)}"
        f"C{_fmt_pt(*c5)} {_fmt_pt(*c6)} {_fmt_pt(*p3)}"
        f"C{_fmt_pt(*c7)} {_fmt_pt(*c8)} {_fmt_pt(*p0)}Z"
    )


def _ellipse_band_path(
    cx: float, cy: float, rx: float, ry: float, angle_deg: float, half_h: float, inset: float = 0.5
) -> str:
    """Equatorial pseudopupil band strictly inscribed inside a rotated ellipse with curved ends."""
    rx_i = rx - inset
    ry_i = ry - inset
    t = math.asin(min(0.95, half_h / ry_i))
    rad = math.radians(angle_deg)
    ca, sa = math.cos(rad), math.sin(rad)

    def pt(x: float, y: float):
        return (cx + x * ca - y * sa, cy + x * sa + y * ca)

    x0, y0 = rx_i * math.cos(-t), ry_i * math.sin(-t)
    x1, y1 = rx_i * math.cos(t), ry_i * math.sin(t)
    alpha = (4.0 / 3.0) * math.tan(t / 2.0)

    r_p0 = pt(x0, y0)
    r_c1 = pt(x0 + alpha * rx_i * math.sin(t), y0 + alpha * ry_i * math.cos(t))
    r_c2 = pt(x1 + alpha * rx_i * math.sin(t), y1 - alpha * ry_i * math.cos(t))
    r_p1 = pt(x1, y1)

    l_p0 = pt(-x1, y1)
    l_c1 = pt(-x1 - alpha * rx_i * math.sin(t), y1 - alpha * ry_i * math.cos(t))
    l_c2 = pt(-x0 - alpha * rx_i * math.sin(t), y0 + alpha * ry_i * math.cos(t))
    l_p1 = pt(-x0, y0)
    return (
        f"M{_fmt_pt(*r_p0)}"
        f"C{_fmt_pt(*r_c1)} {_fmt_pt(*r_c2)} {_fmt_pt(*r_p1)}"
        f"L{_fmt_pt(*l_p0)}"
        f"C{_fmt_pt(*l_c1)} {_fmt_pt(*l_c2)} {_fmt_pt(*l_p1)}Z"
    )


def _circle_arc_path(cx: float, cy: float, r: float, start_deg: float, end_deg: float, segments: int) -> str:
    """Clockwise SVG cubic Bezier circular arc (y-down, 0 deg = 3 o'clock)."""
    step = (end_deg - start_deg) / segments
    parts = []
    for i in range(segments):
        a0 = math.radians(start_deg + i * step)
        a1 = math.radians(start_deg + (i + 1) * step)
        da = a1 - a0
        k = (4.0 / 3.0) * math.tan(da / 4.0)
        x0, y0 = cx + r * math.cos(a0), cy + r * math.sin(a0)
        x3, y3 = cx + r * math.cos(a1), cy + r * math.sin(a1)
        x1, y1 = x0 - k * r * math.sin(a0), y0 + k * r * math.cos(a0)
        x2, y2 = x3 + k * r * math.sin(a1), y3 - k * r * math.cos(a1)
        if i == 0:
            parts.append(f"M{_fmt_pt(x0, y0)}")
        parts.append(f"C{_fmt_pt(x1, y1)} {_fmt_pt(x2, y2)} {_fmt_pt(x3, y3)}")
    return "".join(parts)


# --- Parametric Master Geometry (512x512 Coordinate Space, Strict Paint Order) ---
# Groups are strictly contiguous in bottom-to-top paint order so simbolo.svg and
# intro.json share identical stacking (verified by T2_R4_04).
SYMBOL_ELEMENTS = [
    # --- Disk backdrop (fundo) ---
    {
        "id": "p_00",
        "group": "fundo",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": _circle_path(256.0, 256.0, 244.0),
    },
    # --- Ocean wave arcs (onda) ---
    {
        "id": "p_01",
        "group": "onda",
        "attrs": {"stroke": CYAN_TURQUOISE, "stroke-width": "32", "stroke-linecap": "round"},
        "d_rest": _circle_arc_path(256.0, 256.0, 214.0, 110.0, 360.0, 6),
    },
    {
        "id": "p_02",
        "group": "onda",
        "attrs": {"stroke": CYAN_TURQUOISE, "stroke-width": "32", "stroke-linecap": "round"},
        "d_rest": (
            "M470 256"
            "C470 293 446 319 413 317"
            "C387 315.4 373 296 377 271"
            "C380 252 396 242 414 247"
        ),
    },
    {
        "id": "p_03",
        "group": "onda",
        "attrs": {"stroke": LIGHT_AQUA, "stroke-width": "18", "stroke-linecap": "round"},
        "d_rest": _circle_arc_path(256.0, 256.0, 176.0, 158.0, 336.0, 4),
    },
    {
        "id": "p_04",
        "group": "onda",
        "attrs": {"stroke": DARK_TEAL, "stroke-width": "12", "stroke-linecap": "round"},
        "d_rest": _circle_arc_path(256.0, 256.0, 148.0, 206.0, 326.0, 3),
    },
    # --- Foam bubbles (espuma) ---
    {
        "id": "p_05",
        "group": "espuma",
        "attrs": {"fill": PALE_CYAN_FOAM},
        "cx": 182.8,
        "cy": 457.1,
        "d_rest": _circle_path(182.8, 457.1, 24.0),
    },
    {
        "id": "p_06",
        "group": "espuma",
        "attrs": {"fill": PALE_CYAN_FOAM},
        "cx": 226.2,
        "cy": 467.9,
        "d_rest": _circle_path(226.2, 467.9, 12.0),
    },
    {
        "id": "p_07",
        "group": "espuma",
        "attrs": {"fill": PALE_CYAN_FOAM},
        "cx": 133.3,
        "cy": 431.3,
        "d_rest": _circle_path(133.3, 431.3, 9.0),
    },
    # --- Swimmerets ---
    {
        "id": "p_08",
        "group": "swimmerets",
        "attrs": {"fill": CRIMSON_RED},
        "d_rest": "M268.14 309.116C271.083 307.744 271.402 302.2 268.854 296.734C266.305 291.268 261.853 287.95 258.91 289.322C255.966 290.695 255.647 296.238 258.195 301.704C260.744 307.17 265.196 310.488 268.14 309.116Z",
    },
    {
        "id": "p_09",
        "group": "swimmerets",
        "attrs": {"fill": CRIMSON_RED},
        "d_rest": "M253.765 313.015C256.392 311.106 255.648 305.604 252.103 300.724C248.558 295.845 243.555 293.437 240.928 295.346C238.3 297.255 239.044 302.758 242.589 307.637C246.134 312.516 251.138 314.924 253.765 313.015Z",
    },
    {
        "id": "p_10",
        "group": "swimmerets",
        "attrs": {"fill": CRIMSON_RED},
        "d_rest": "M240.226 319.659C242.441 317.284 240.661 312.024 236.25 307.911C231.839 303.798 226.468 302.389 224.254 304.764C222.039 307.139 223.819 312.399 228.23 316.512C232.641 320.625 238.012 322.034 240.226 319.659Z",
    },
    {
        "id": "p_11",
        "group": "swimmerets",
        "attrs": {"fill": CRIMSON_RED},
        "d_rest": "M228.222 328.786C229.943 326.032 227.192 321.209 222.077 318.013C216.963 314.817 211.421 314.458 209.701 317.212C207.98 319.966 210.731 324.79 215.845 327.986C220.96 331.182 226.501 331.54 228.222 328.786Z",
    },
    {
        "id": "p_12",
        "group": "swimmerets",
        "attrs": {"fill": CRIMSON_RED},
        "d_rest": "M218.156 340.182C219.319 337.15 215.698 332.94 210.068 330.779C204.438 328.618 198.93 329.323 197.766 332.355C196.602 335.387 200.223 339.597 205.854 341.758C211.484 343.919 216.992 343.214 218.156 340.182Z",
    },
    # --- Pleopods ---
    {
        "id": "p_13",
        "group": "pleopods",
        "attrs": {"fill": CRIMSON_RED},
        "d_rest": "M292.328 290.081C293.023 288.36 292.192 286.402 290.472 285.707C288.751 285.011 286.793 285.843 286.098 287.563L276.028 312.486C275.333 314.206 276.164 316.165 277.885 316.86C279.605 317.555 281.564 316.724 282.259 315.003L292.328 290.081Z",
    },
    {
        "id": "p_14",
        "group": "pleopods",
        "attrs": {"fill": CRIMSON_RED},
        "d_rest": "M307.439 289.553C308.134 287.832 307.303 285.874 305.582 285.179C303.862 284.484 301.904 285.315 301.208 287.036L291.139 311.958C290.444 313.679 291.275 315.637 292.996 316.332C294.716 317.027 296.674 316.196 297.37 314.476L307.439 289.553Z",
    },
    {
        "id": "p_15",
        "group": "pleopods",
        "attrs": {"fill": CRIMSON_RED},
        "d_rest": "M322.55 289.025C323.245 287.305 322.414 285.346 320.693 284.651C318.973 283.956 317.014 284.787 316.319 286.508L306.25 311.431C305.555 313.151 306.386 315.109 308.106 315.805C309.827 316.5 311.785 315.668 312.48 313.948L322.55 289.025Z",
    },
    # --- Tail fan (telson & uropods) ---
    {
        "id": "p_16",
        "group": "tail_fan",
        "attrs": {"fill": CYAN_TURQUOISE},
        "d_rest": "M170.766 384.442C178.691 402.242 190.269 414.378 196.626 411.547C202.984 408.717 201.713 391.993 193.787 374.193C185.862 356.393 174.284 344.257 167.927 347.088C161.57 349.918 162.841 366.642 170.766 384.442Z",
    },
    {
        "id": "p_17",
        "group": "tail_fan",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": "M184.085 406.097C186.538 411.607 192.306 414.39 196.968 412.315C201.63 410.239 203.421 404.09 200.968 398.581C198.515 393.071 192.747 390.287 188.085 392.363C183.423 394.439 181.632 400.588 184.085 406.097Z",
    },
    {
        "id": "p_18",
        "group": "tail_fan",
        "attrs": {"fill": LIGHT_AQUA},
        "d_rest": "M156.329 381.474C155.649 400.947 160.736 416.929 167.69 417.172C174.645 417.415 180.834 401.826 181.514 382.353C182.194 362.88 177.108 346.898 170.153 346.655C163.198 346.412 157.009 362.001 156.329 381.474Z",
    },
    {
        "id": "p_19",
        "group": "tail_fan",
        "attrs": {"fill": WARM_ORANGE},
        "d_rest": "M158.808 406.776C158.597 412.803 162.561 417.833 167.661 418.011C172.761 418.19 177.066 413.448 177.277 407.421C177.487 401.393 173.523 396.363 168.423 396.185C163.323 396.007 159.018 400.748 158.808 406.776Z",
    },
    {
        "id": "p_20",
        "group": "tail_fan",
        "attrs": {"fill": LIGHT_AQUA},
        "d_rest": "M140.379 365.734C127.341 380.213 120.964 395.726 126.136 400.383C131.307 405.039 146.068 397.076 159.106 382.596C172.144 368.116 178.521 352.603 173.349 347.946C168.178 343.29 153.417 351.254 140.379 365.734Z",
    },
    {
        "id": "p_21",
        "group": "tail_fan",
        "attrs": {"fill": WARM_ORANGE},
        "d_rest": "M126.014 386.709C121.978 391.191 121.781 397.592 125.574 401.007C129.366 404.422 135.712 403.556 139.747 399.075C143.783 394.593 143.98 388.191 140.187 384.777C136.395 381.362 130.049 382.227 126.014 386.709Z",
    },
    {
        "id": "p_22",
        "group": "tail_fan",
        "attrs": {"fill": CYAN_TURQUOISE},
        "d_rest": "M137.219 351.337C119.153 358.637 106.621 369.784 109.228 376.236C111.835 382.688 128.593 382.002 146.659 374.703C164.725 367.403 177.257 356.256 174.65 349.804C172.043 343.352 155.285 344.038 137.219 351.337Z",
    },
    {
        "id": "p_23",
        "group": "tail_fan",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": "M115.113 363.893C109.521 366.152 106.537 371.819 108.449 376.551C110.361 381.282 116.444 383.287 122.035 381.027C127.627 378.768 130.611 373.101 128.699 368.369C126.787 363.638 120.704 361.634 115.113 363.893Z",
    },
    {
        "id": "p_24",
        "group": "tail_fan",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": "M191.186 353.013L167.334 394.111L155.919 402.182L152.985 393.749L145.016 397.777L142.412 384.041L153.802 337.909L191.186 353.013Z",
    },
    {
        "id": "p_25",
        "group": "tail_fan",
        "attrs": {"fill": LIGHT_AQUA},
        "d_rest": "M165.871 366.34C165.176 368.061 166.007 370.019 167.727 370.714C169.448 371.409 171.406 370.578 172.101 368.858C172.797 367.137 171.965 365.179 170.245 364.484C168.524 363.788 166.566 364.62 165.871 366.34Z",
    },
    {
        "id": "p_26",
        "group": "tail_fan",
        "attrs": {"fill": LIGHT_AQUA},
        "d_rest": "M156.525 362.564C155.83 364.285 156.661 366.243 158.381 366.938C160.102 367.633 162.06 366.802 162.755 365.082C163.451 363.361 162.619 361.403 160.899 360.708C159.178 360.012 157.22 360.844 156.525 362.564Z",
    },
    # --- Abdomen segments ---
    {
        "id": "p_27",
        "group": "abdomen",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": "M148.308 328.012L146.42 332.685C143.813 339.137 146.93 346.481 153.382 349.088L183.757 361.36C190.209 363.967 197.553 360.85 200.159 354.398L202.047 349.725C204.654 343.273 201.537 335.929 195.085 333.322L164.71 321.05C158.258 318.443 150.915 321.56 148.308 328.012Z",
    },
    {
        "id": "p_28",
        "group": "abdomen",
        "attrs": {"fill": CYAN_TURQUOISE},
        "d_rest": "M151.077 339.097C149.787 338.576 148.318 339.199 147.797 340.489C147.275 341.78 147.899 343.249 149.189 343.77L190.467 360.447C191.758 360.969 193.227 360.345 193.748 359.055C194.269 357.765 193.646 356.296 192.355 355.774L151.077 339.097Z",
    },
    {
        "id": "p_29",
        "group": "abdomen",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M165.179 332.111C165.735 330.734 165.07 329.168 163.694 328.612C162.317 328.056 160.751 328.721 160.195 330.097C159.638 331.473 160.303 333.04 161.68 333.596C163.056 334.152 164.623 333.487 165.179 332.111Z",
    },
    {
        "id": "p_30",
        "group": "abdomen",
        "attrs": {"fill": WARM_ORANGE},
        "d_rest": "M161.428 303.045L158.683 307.272C154.893 313.108 156.552 320.912 162.388 324.702L190.568 343.002C196.404 346.792 204.207 345.133 207.997 339.297L210.742 335.07C214.532 329.234 212.874 321.43 207.037 317.64L178.858 299.34C173.022 295.55 165.218 297.209 161.428 303.045Z",
    },
    {
        "id": "p_31",
        "group": "abdomen",
        "attrs": {"fill": CYAN_TURQUOISE},
        "d_rest": "M162.032 314.455C160.865 313.697 159.304 314.028 158.546 315.195C157.788 316.363 158.12 317.923 159.287 318.681L197.329 343.386C198.496 344.144 200.057 343.813 200.815 342.645C201.573 341.478 201.241 339.917 200.074 339.159L162.032 314.455Z",
    },
    {
        "id": "p_32",
        "group": "abdomen",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M177.384 310.402C178.192 309.157 177.838 307.492 176.593 306.684C175.348 305.875 173.684 306.229 172.875 307.474C172.067 308.719 172.42 310.384 173.665 311.192C174.91 312.001 176.575 311.647 177.384 310.402Z",
    },
    {
        "id": "p_33",
        "group": "abdomen",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": "M179.019 280.924L175.518 284.549C170.684 289.555 170.823 297.532 175.829 302.366L200.603 326.29C205.609 331.124 213.585 330.985 218.419 325.979L221.92 322.353C226.754 317.348 226.615 309.371 221.609 304.537L196.835 280.613C191.829 275.779 183.853 275.918 179.019 280.924Z",
    },
    {
        "id": "p_34",
        "group": "abdomen",
        "attrs": {"fill": CYAN_TURQUOISE},
        "d_rest": "M177.434 292.239C176.433 291.272 174.838 291.3 173.871 292.301C172.904 293.302 172.932 294.898 173.933 295.864L207.167 327.958C208.168 328.924 209.763 328.896 210.73 327.895C211.697 326.894 211.669 325.299 210.668 324.332L177.434 292.239Z",
    },
    {
        "id": "p_35",
        "group": "abdomen",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M193.428 291.336C194.46 290.268 194.43 288.566 193.362 287.535C192.294 286.504 190.592 286.533 189.561 287.601C188.53 288.669 188.56 290.371 189.627 291.402C190.695 292.433 192.397 292.404 193.428 291.336Z",
    },
    {
        "id": "p_36",
        "group": "abdomen",
        "attrs": {"fill": WARM_ORANGE},
        "d_rest": "M200.578 262.6L196.449 265.491C190.749 269.482 189.364 277.339 193.355 283.039L213.591 311.939C217.582 317.639 225.439 319.024 231.139 315.033L235.268 312.142C240.968 308.151 242.354 300.294 238.362 294.594L218.126 265.694C214.135 259.994 206.278 258.608 200.578 262.6Z",
    },
    {
        "id": "p_37",
        "group": "abdomen",
        "attrs": {"fill": CYAN_TURQUOISE},
        "d_rest": "M196.863 273.404C196.065 272.264 194.494 271.987 193.354 272.786C192.214 273.584 191.937 275.155 192.735 276.295L219.716 314.828C220.514 315.968 222.086 316.245 223.226 315.447C224.366 314.649 224.643 313.077 223.845 311.937L196.863 273.404Z",
    },
    {
        "id": "p_38",
        "group": "abdomen",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M212.857 275.742C214.073 274.89 214.368 273.214 213.517 271.998C212.665 270.782 210.989 270.487 209.773 271.338C208.557 272.19 208.261 273.866 209.113 275.082C209.964 276.298 211.64 276.593 212.857 275.742Z",
    },
    {
        "id": "p_39",
        "group": "abdomen",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": "M225.391 248.672L220.786 250.722C214.429 253.552 211.57 261 214.4 267.357L229.092 300.355C231.922 306.712 239.37 309.571 245.727 306.74L250.332 304.69C256.689 301.86 259.548 294.412 256.717 288.055L242.026 255.058C239.196 248.7 231.748 245.841 225.391 248.672Z",
    },
    {
        "id": "p_40",
        "group": "abdomen",
        "attrs": {"fill": CYAN_TURQUOISE},
        "d_rest": "M219.683 258.569C219.117 257.298 217.627 256.726 216.356 257.292C215.084 257.858 214.512 259.348 215.078 260.619L234.553 304.36C235.119 305.631 236.609 306.203 237.88 305.637C239.151 305.071 239.723 303.581 239.157 302.31L219.683 258.569Z",
    },
    {
        "id": "p_41",
        "group": "abdomen",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M235.021 264.107C236.377 263.503 236.987 261.914 236.384 260.558C235.78 259.202 234.191 258.592 232.835 259.196C231.478 259.8 230.869 261.389 231.472 262.745C232.076 264.101 233.665 264.711 235.021 264.107Z",
    },
    {
        "id": "p_42",
        "group": "abdomen",
        "attrs": {"fill": WARM_ORANGE},
        "d_rest": "M252.375 239.722L247.464 240.856C240.684 242.421 236.456 249.187 238.021 255.967L246.336 291.98C247.901 298.761 254.667 302.988 261.447 301.423L266.358 300.289C273.138 298.724 277.366 291.958 275.801 285.178L267.486 249.165C265.921 242.385 259.155 238.157 252.375 239.722Z",
    },
    {
        "id": "p_43",
        "group": "abdomen",
        "attrs": {"fill": CYAN_TURQUOISE},
        "d_rest": "M244.883 248.349C244.57 246.992 243.217 246.147 241.861 246.46C240.505 246.773 239.66 248.126 239.973 249.482L250.932 296.954C251.245 298.31 252.598 299.155 253.955 298.842C255.311 298.529 256.156 297.176 255.843 295.82L244.883 248.349Z",
    },
    {
        "id": "p_44",
        "group": "abdomen",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M258.931 256.916C260.377 256.582 261.279 255.139 260.945 253.692C260.611 252.246 259.168 251.344 257.721 251.678C256.275 252.012 255.373 253.455 255.707 254.902C256.041 256.348 257.484 257.25 258.931 256.916Z",
    },
    # --- Carapace (sculpted organic profile, arched turquoise band) ---
    {
        "id": "p_45",
        "group": "carapace",
        "attrs": {"fill": WARM_ORANGE},
        "d_rest": "M293.691 233.482L280.259 233.951C270.986 234.275 263.732 242.055 264.056 251.327L265.228 284.907C265.552 294.18 273.332 301.434 282.604 301.11L296.036 300.641C305.309 300.318 312.564 292.538 312.24 283.265L311.067 249.686C310.743 240.413 302.964 233.159 293.691 233.482Z",
    },
    {
        "id": "p_46",
        "group": "carapace",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": (
            "M291.5 229C314 228 338 229.5 356 232.2"
            "C376.5 235.3 388.5 246.2 391.2 263.5"
            "C389.4 282.4 377.5 294.2 356 298.6"
            "L294.5 305.5"
            "C285.8 280.2 284.8 254.6 291.5 229Z"
        ),
    },
    {
        "id": "p_47",
        "group": "carapace",
        "attrs": {"fill": WARM_ORANGE},
        "d_rest": (
            "M294.2 233.6C315 233 337 234.4 353.5 236.8"
            "C369 239 378.6 244.6 383.5 253.5"
            "C354 252.2 324 252.8 293.8 255.6"
            "C292.6 248.2 292.8 240.8 294.2 233.6Z"
        ),
    },
    {
        "id": "p_49",
        "group": "carapace",
        "attrs": {"stroke": CYAN_TURQUOISE, "stroke-width": "4.6", "stroke-linecap": "round"},
        "d_rest": "M297.5 257.2C326 254.2 355 254.4 381.5 257.2",
    },
    {
        "id": "p_50",
        "group": "carapace",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M315.392 277.272C317.711 277.191 319.524 275.246 319.443 272.928C319.362 270.609 317.417 268.796 315.099 268.877C312.781 268.958 310.967 270.903 311.048 273.221C311.129 275.539 313.074 277.353 315.392 277.272Z",
    },
    {
        "id": "p_51",
        "group": "carapace",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M334.125 284.182C335.98 284.117 337.43 282.561 337.366 280.707C337.301 278.852 335.745 277.401 333.89 277.466C332.036 277.531 330.585 279.087 330.65 280.941C330.715 282.796 332.27 284.247 334.125 284.182Z",
    },
    {
        "id": "p_52",
        "group": "carapace",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M350.578 273.942C352.664 273.869 354.296 272.118 354.223 270.032C354.151 267.946 352.4 266.313 350.314 266.386C348.227 266.459 346.595 268.21 346.668 270.296C346.741 272.382 348.491 274.015 350.578 273.942Z",
    },
    {
        "id": "p_53",
        "group": "carapace",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M326.163 248.738C327.786 248.682 329.055 247.32 328.999 245.698C328.942 244.075 327.581 242.805 325.958 242.862C324.335 242.919 323.066 244.28 323.122 245.903C323.179 247.526 324.54 248.795 326.163 248.738Z",
    },
    {
        "id": "p_54",
        "group": "carapace",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": "M367.749 284.269C369.371 284.212 370.641 282.851 370.584 281.228C370.527 279.605 369.166 278.336 367.543 278.392C365.921 278.449 364.651 279.81 364.708 281.433C364.764 283.056 366.126 284.325 367.749 284.269Z",
    },
    {
        "id": "p_55",
        "group": "carapace",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": "M387.5 258.4L404 263.2L387.8 269.2Z",
    },
    # --- Antennae & antennal scale ---
    {
        "id": "p_56",
        "group": "antennae",
        "attrs": {"stroke": GOLDEN_YELLOW, "stroke-width": "5.04", "stroke-linecap": "round"},
        "d_rest": "M379.905 247.282C400.156 217.437 425.431 203.106 455.731 204.289",
    },
    {
        "id": "p_57",
        "group": "antennae",
        "attrs": {"stroke": GOLDEN_YELLOW, "stroke-width": "5.04", "stroke-linecap": "round"},
        "d_rest": "M383.556 255.56C412.229 242.231 439.554 238.475 465.533 244.292",
    },
    {
        "id": "p_58",
        "group": "antennae",
        "attrs": {"fill": LIGHT_AQUA},
        "d_rest": _ellipse_path(407.5, 237.5, 19.0, 7.2, -23.0),
    },
    # --- Raptorial smasher claw (3 poses: rest, coil, strike) ---
    {
        "id": "p_60",
        "group": "garra",
        "attrs": {"stroke": CRIMSON_RED, "stroke-width": "16", "stroke-linecap": "round"},
        "d_rest": "M349.5 292L384.5 314.5",
        "d_coil": "M349.5 292L369 306",
        "d_strike": "M349.5 292L397.5 298.5",
    },
    {
        "id": "p_62",
        "group": "garra",
        "attrs": {"stroke": FLAME_ORANGE, "stroke-width": "12.5", "stroke-linecap": "round"},
        "d_rest": "M384.5 314.5L356 326",
        "d_coil": "M369 306L345 318",
        "d_strike": "M397.5 298.5L445 293",
    },
    {
        "id": "p_63",
        "group": "garra",
        "attrs": {"fill": GOLDEN_YELLOW},
        "d_rest": _circle_path(388.0, 315.2, 13.8),
        "d_coil": _circle_path(372.0, 307.5, 13.4),
        "d_strike": _circle_path(451.5, 293.0, 15.2),
    },
    {
        "id": "p_64",
        "group": "garra",
        "attrs": {"fill": FLAME_ORANGE},
        "d_rest": _circle_path(388.0, 315.2, 5.8),
        "d_coil": _circle_path(372.0, 307.5, 5.6),
        "d_strike": _circle_path(451.5, 293.0, 6.4),
    },
    # --- Left trinocular compound eye (olho_esq) ---
    {
        "id": "p_66",
        "group": "olho_esq",
        "attrs": {"stroke": WARM_ORANGE, "stroke-width": "9.6", "stroke-linecap": "round"},
        "d_rest": "M352.2 235.5L356.2 199",
    },
    {
        "id": "p_67",
        "group": "olho_esq",
        "attrs": {"fill": EMERALD_GREEN},
        "d_rest": _ellipse_path(355.5, 187.8, 20.5, 14.6, -20.0),
    },
    {
        "id": "p_68",
        "group": "olho_esq",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": _ellipse_band_path(355.5, 187.8, 20.5, 14.6, -20.0, 4.0, inset=0.5),
    },
    {
        "id": "p_69",
        "group": "olho_esq",
        "attrs": {"fill": LIGHT_AQUA},
        "d_rest": _ellipse_band_path(355.5, 187.8, 20.5, 14.6, -20.0, 1.35, inset=1.5),
    },
    {
        "id": "p_70",
        "group": "olho_esq",
        "attrs": {"fill": PALE_CYAN_FOAM},
        "d_rest": _circle_path(360.5, 178.4, 3.1),
    },
    # --- Right trinocular compound eye (olho_dir) ---
    {
        "id": "p_72",
        "group": "olho_dir",
        "attrs": {"stroke": WARM_ORANGE, "stroke-width": "9.6", "stroke-linecap": "round"},
        "d_rest": "M367.2 236.8L388.5 205.5",
    },
    {
        "id": "p_73",
        "group": "olho_dir",
        "attrs": {"fill": EMERALD_GREEN},
        "d_rest": _ellipse_path(391.2, 195.8, 20.5, 14.6, 11.0),
    },
    {
        "id": "p_74",
        "group": "olho_dir",
        "attrs": {"fill": DEEP_TEAL},
        "d_rest": _ellipse_band_path(391.2, 195.8, 20.5, 14.6, 11.0, 4.0, inset=0.5),
    },
    {
        "id": "p_75",
        "group": "olho_dir",
        "attrs": {"fill": LIGHT_AQUA},
        "d_rest": _ellipse_band_path(391.2, 195.8, 20.5, 14.6, 11.0, 1.35, inset=1.5),
    },
    {
        "id": "p_76",
        "group": "olho_dir",
        "attrs": {"fill": PALE_CYAN_FOAM},
        "d_rest": _circle_path(397.8, 189.2, 3.1),
    },
]


def hex_to_rgb(hex_str: str) -> list:
    if hex_str == "black":
        return [0.0, 0.0, 0.0, 1.0]
    if hex_str == "white":
        return [1.0, 1.0, 1.0, 1.0]
    hex_clean = hex_str.lstrip("#")
    if len(hex_clean) == 3:
        hex_clean = "".join(c * 2 for c in hex_clean)
    r = int(hex_clean[0:2], 16) / 255.0
    g = int(hex_clean[2:4], 16) / 255.0
    b = int(hex_clean[4:6], 16) / 255.0
    return [round(r, 4), round(g, 4), round(b, 4), 1.0]


def parse_svg_path(d: str) -> list:
    """Parse absolute SVG path string into list of Lottie bezier contours {v, i, o, c}."""
    tokens = re.findall(r"([A-Za-z]|[-+]?(?:\d*\.\d+|\d+)(?:[eE][-+]?\d+)?)", d)
    idx = 0
    subpaths = []
    curr_x, curr_y = 0.0, 0.0
    v, in_t, out_t = [], [], []
    closed = False
    last_cmd = "M"

    while idx < len(tokens):
        cmd = tokens[idx]
        if cmd.isalpha():
            idx += 1
        else:
            cmd = last_cmd

        if cmd == "M":
            if v:
                subpaths.append({"v": v, "i": in_t, "o": out_t, "c": closed})
                v, in_t, out_t = [], [], []
                closed = False
            curr_x, curr_y = float(tokens[idx]), float(tokens[idx + 1])
            idx += 2
            v.append([round(curr_x, 3), round(curr_y, 3)])
            in_t.append([0.0, 0.0])
            out_t.append([0.0, 0.0])
            last_cmd = "L"
        elif cmd == "L":
            x, y = float(tokens[idx]), float(tokens[idx + 1])
            idx += 2
            curr_x, curr_y = x, y
            v.append([round(curr_x, 3), round(curr_y, 3)])
            in_t.append([0.0, 0.0])
            out_t.append([0.0, 0.0])
            last_cmd = "L"
        elif cmd == "H":
            curr_x = float(tokens[idx])
            idx += 1
            v.append([round(curr_x, 3), round(curr_y, 3)])
            in_t.append([0.0, 0.0])
            out_t.append([0.0, 0.0])
            last_cmd = "H"
        elif cmd == "V":
            curr_y = float(tokens[idx])
            idx += 1
            v.append([round(curr_x, 3), round(curr_y, 3)])
            in_t.append([0.0, 0.0])
            out_t.append([0.0, 0.0])
            last_cmd = "V"
        elif cmd == "C":
            x1, y1 = float(tokens[idx]), float(tokens[idx + 1])
            x2, y2 = float(tokens[idx + 2]), float(tokens[idx + 3])
            x3, y3 = float(tokens[idx + 4]), float(tokens[idx + 5])
            idx += 6
            out_t[-1] = [round(x1 - curr_x, 3), round(y1 - curr_y, 3)]
            curr_x, curr_y = x3, y3
            v.append([round(curr_x, 3), round(curr_y, 3)])
            in_t.append([round(x2 - curr_x, 3), round(y2 - curr_y, 3)])
            out_t.append([0.0, 0.0])
            last_cmd = "C"
        elif cmd == "Z":
            closed = True
            if len(v) > 1 and v[-1] == v[0]:
                v.pop()
                last_in = in_t.pop()
                out_t.pop()
                in_t[0] = last_in
            last_cmd = "Z"

    if v:
        subpaths.append({"v": v, "i": in_t, "o": out_t, "c": closed})
    return subpaths


def transform_svg_d(d: str, scale: float, tx: float, ty: float, decimals: int = 4) -> str:
    """Scale and translate an absolute SVG path string with bounded decimal precision."""
    tokens = re.findall(r"([A-Za-z]|[-+]?(?:\d*\.\d+|\d+)(?:[eE][-+]?\d+)?)", d)
    idx = 0
    out = []
    last_cmd = "M"
    while idx < len(tokens):
        cmd = tokens[idx]
        if cmd.isalpha():
            idx += 1
        else:
            cmd = last_cmd
        if cmd in ("M", "L"):
            x = float(tokens[idx]) * scale + tx
            y = float(tokens[idx + 1]) * scale + ty
            idx += 2
            out.append(f"{cmd}{_fmt(x, decimals)} {_fmt(y, decimals)}")
            last_cmd = "L"
        elif cmd == "H":
            x = float(tokens[idx]) * scale + tx
            idx += 1
            out.append(f"H{_fmt(x, decimals)}")
            last_cmd = "H"
        elif cmd == "V":
            y = float(tokens[idx]) * scale + ty
            idx += 1
            out.append(f"V{_fmt(y, decimals)}")
            last_cmd = "V"
        elif cmd == "C":
            coords = []
            for p in range(3):
                coords.append(_fmt(float(tokens[idx + p * 2]) * scale + tx, decimals))
                coords.append(_fmt(float(tokens[idx + p * 2 + 1]) * scale + ty, decimals))
            idx += 6
            out.append("C" + " ".join(coords))
            last_cmd = "C"
        elif cmd == "Z":
            out.append("Z")
            last_cmd = "Z"
    return "".join(out)


def _abs_to_rel_compact(d: str, dx: float = 0.0, dy: float = 0.0, decimals: int = 1) -> str:
    """Convert an absolute SVG path to compact relative commands for Android VectorDrawable."""
    tokens = re.findall(r"([A-Za-z]|[-+]?(?:\d*\.\d+|\d+)(?:[eE][-+]?\d+)?)", d)
    idx, out, last_cmd = 0, [], "M"
    cx, cy, sx, sy = 0.0, 0.0, 0.0, 0.0

    def join_nums(nums):
        res = ""
        for i, n in enumerate(nums):
            s = _fmt(n, decimals)
            if i > 0 and not s.startswith("-"):
                res += " "
            res += s
        return res

    while idx < len(tokens):
        cmd = tokens[idx]
        if cmd.isalpha():
            idx += 1
        else:
            cmd = last_cmd
        if cmd == "M":
            x = round(float(tokens[idx]) + dx, decimals)
            y = round(float(tokens[idx + 1]) + dy, decimals)
            idx += 2
            out.append("M" + join_nums([x, y]))
            cx, cy, sx, sy = x, y, x, y
            last_cmd = "L"
        elif cmd == "L":
            x = round(float(tokens[idx]) + dx, decimals)
            y = round(float(tokens[idx + 1]) + dy, decimals)
            idx += 2
            out.append("l" + join_nums([x - cx, y - cy]))
            cx, cy = x, y
            last_cmd = "L"
        elif cmd == "H":
            x = round(float(tokens[idx]) + dx, decimals)
            idx += 1
            out.append("h" + _fmt(x - cx, decimals))
            cx = x
            last_cmd = "H"
        elif cmd == "V":
            y = round(float(tokens[idx]) + dy, decimals)
            idx += 1
            out.append("v" + _fmt(y - cy, decimals))
            cy = y
            last_cmd = "V"
        elif cmd == "C":
            vals = []
            for p in range(3):
                px = round(float(tokens[idx + p * 2]) + dx, decimals)
                py = round(float(tokens[idx + p * 2 + 1]) + dy, decimals)
                vals.extend([px - cx, py - cy])
            cx = round(float(tokens[idx + 4]) + dx, decimals)
            cy = round(float(tokens[idx + 5]) + dy, decimals)
            idx += 6
            out.append("c" + join_nums(vals))
            last_cmd = "C"
        elif cmd == "Z":
            out.append("z")
            cx, cy = sx, sy
            last_cmd = "Z"
    return "".join(out)


def _path_bbox(d: str):
    """Return (min_x, min_y, max_x, max_y) of all points/handles in an absolute path."""
    tokens = re.findall(r"[A-Za-z]|[-+]?(?:\d*\.\d+|\d+)(?:[eE][-+]?\d+)?", d)
    xs, ys = [], []
    cmd, i = None, 0
    while i < len(tokens):
        if tokens[i].isalpha():
            cmd = tokens[i]
            i += 1
            if cmd in "Zz":
                continue
        if cmd == "H":
            xs.append(float(tokens[i]))
            i += 1
        elif cmd == "V":
            ys.append(float(tokens[i]))
            i += 1
        else:
            xs.append(float(tokens[i]))
            ys.append(float(tokens[i + 1]))
            i += 2
    return min(xs), min(ys), max(xs), max(ys)


def _is_small_icon_element(elem: dict, min_detail_units: float = 9.0) -> bool:
    """Filter out micro-details that blur at 32-48dp (golden antennae, tiny spots < 9 units)."""
    attrs = elem["attrs"]
    if attrs.get("stroke", "").upper() == GOLDEN_YELLOW:
        return False
    if elem["group"] == "espuma":
        # Omit tiny outer foam drops on small launcher icons where they blur below 2px
        return elem["id"] == "p_05"
    min_x, min_y, max_x, max_y = _path_bbox(elem["d_rest"])
    if max(max_x - min_x, max_y - min_y) < min_detail_units:
        return False
    return True


# ---------------------------------------------------------------------------
# SVG Emitters
# ---------------------------------------------------------------------------


def build_simbolo_svg(pose: str = "rest") -> str:
    pose_key = f"d_{pose}"
    lines = [
        '<svg width="512" height="512" viewBox="0 0 512 512" fill="none" xmlns="http://www.w3.org/2000/svg">'
    ]
    for elem in SYMBOL_ELEMENTS:
        d = elem.get(pose_key, elem["d_rest"])
        attr_joined = " ".join(f'{k}="{v}"' for k, v in elem["attrs"].items())
        lines.append(f'<path d="{d}" {attr_joined}/>' if attr_joined else f'<path d="{d}"/>')
    lines.append("</svg>")
    return "\n".join(lines) + "\n"


def _emit_horizontal_lockup_paths(
    letters_data: dict,
    tx_offset: float = 0.0,
    ty_offset: float = 0.0,
    small_optimized: bool = False,
) -> list:
    lines = []
    scale = 220.0 / 512.0
    tx = 44.0 + tx_offset
    ty = 40.0 + ty_offset

    for elem in SYMBOL_ELEMENTS:
        if small_optimized and not _is_small_icon_element(elem):
            continue
        d = transform_svg_d(elem["d_rest"], scale, tx, ty)
        attrs = dict(elem["attrs"])
        if "stroke-width" in attrs:
            attrs["stroke-width"] = _fmt(float(attrs["stroke-width"]) * scale, 4)
        attr_joined = " ".join(f'{k}="{v}"' for k, v in attrs.items())
        lines.append(f'<path d="{d}" {attr_joined}/>' if attr_joined else f'<path d="{d}"/>')

    tuca_path = "".join(
        transform_svg_d(letters_data["letters"][c]["svg_path"], 1.0, tx_offset, ty_offset)
        for c in ["t", "u", "c", "a"]
    )
    vr_path = "".join(
        transform_svg_d(letters_data["letters"][c]["svg_path"], 1.0, tx_offset, ty_offset)
        for c in ["V", "R"]
    )
    lines.append(f'<path d="{tuca_path}" fill="{PALE_CYAN_TEXT}"/>')
    lines.append(f'<path d="{vr_path}" fill="{FLAME_ORANGE}"/>')
    return lines


def build_logo_final_svg(letters_data: dict) -> str:
    lines = [
        '<svg width="778" height="300" viewBox="0 0 778 300" fill="none" xmlns="http://www.w3.org/2000/svg">',
        f'<rect width="778" height="300" rx="28" fill="{VOID_BG}"/>',
    ]
    lines.extend(_emit_horizontal_lockup_paths(letters_data))
    lines.append("</svg>")
    return "\n".join(lines) + "\n"


def build_logo_lockup_svg(letters_data: dict) -> str:
    """Frameless transparent horizontal lockup (680x228) for embedding on any dark surface."""
    lines = [
        f'<svg width="{LOCKUP_VIEWPORT_W}" height="{LOCKUP_VIEWPORT_H}" '
        f'viewBox="0 0 {LOCKUP_VIEWPORT_W} {LOCKUP_VIEWPORT_H}" fill="none" xmlns="http://www.w3.org/2000/svg">'
    ]
    lines.extend(_emit_horizontal_lockup_paths(letters_data, -LOCKUP_OFFSET_X, -LOCKUP_OFFSET_Y))
    lines.append("</svg>")
    return "\n".join(lines) + "\n"


def build_splash_svg(letters_data: dict) -> str:
    lines = [
        '<svg width="1400" height="560" viewBox="0 0 1400 560" fill="none" xmlns="http://www.w3.org/2000/svg">',
        "<defs>",
        f'<radialGradient id="seaFloor" gradientUnits="userSpaceOnUse" cx="0" cy="0" r="{SEA_FLOOR_RADIUS_Y:g}" '
        f'gradientTransform="matrix({SEA_FLOOR_ASPECT:g} 0 0 1 700 280)">',
        f'<stop offset="0" stop-color="{SEA_FLOOR_CENTER}"/>',
        f'<stop offset="1" stop-color="{SEA_FLOOR_EDGE}"/>',
        "</radialGradient>",
        "</defs>",
        '<rect width="1400" height="560" fill="url(#seaFloor)"/>',
        # Center 778x300 horizontal logo in 1400x560 canvas: tx=(1400-778)/2=311, ty=(560-300)/2=130
        '<g transform="translate(311, 130)">',
    ]
    lines.extend(_emit_horizontal_lockup_paths(letters_data))
    lines.append("</g>")
    lines.append("</svg>")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# Android VectorDrawable Emitters
# ---------------------------------------------------------------------------


def _emit_android_path(indent: str, d: str, attrs: dict, comment: str = None) -> list:
    out = []
    if comment:
        out.append(f"{indent}<!-- {comment} -->")
    out.append(f"{indent}<path")
    out.append(f'{indent}    android:pathData="{d}"')
    if "fill" in attrs and attrs["fill"] != "none":
        out.append(f'{indent}    android:fillColor="{attrs["fill"]}"')
    else:
        out.append(f'{indent}    android:fillColor="#00000000"')
    if "stroke" in attrs:
        out.append(f'{indent}    android:strokeColor="{attrs["stroke"]}"')
        out.append(f'{indent}    android:strokeWidth="{attrs["stroke-width"]}"')
        if "stroke-linecap" in attrs:
            out.append(f'{indent}    android:strokeLineCap="{attrs["stroke-linecap"]}"')
        if "stroke-linejoin" in attrs:
            out.append(f'{indent}    android:strokeLineJoin="{attrs["stroke-linejoin"]}"')
    out[-1] += " />"
    return out


def build_android_launcher_foreground_xml() -> str:
    """
    Generate app/src/main/res/drawable/ic_launcher_foreground.xml.
    108x108 viewport with artwork centered strictly within the 72dp safe zone [18..90],
    omitting golden antennae and micro-spots < 9 master units, and keeping every path < 400 chars.
    """
    lines = [
        '<?xml version="1.0" encoding="utf-8"?>',
        "<!--",
        "  Adaptive launcher foreground vector for tucaVR (mantis shrimp symbol).",
        "  Generated by design/logo/logo.py from design/logo/scene.py — do not edit by hand.",
        "  Viewport 108x108 with artwork strictly centered within the 72dp safe circle.",
        "-->",
        '<vector xmlns:android="http://schemas.android.com/apk/res/android"',
        '    android:width="108dp"',
        '    android:height="108dp"',
        '    android:viewportWidth="108"',
        '    android:viewportHeight="108">',
        "    <group",
        '        android:scaleX="0.125"',
        '        android:scaleY="0.125"',
        '        android:translateX="22"',
        '        android:translateY="22">',
    ]
    for elem in SYMBOL_ELEMENTS:
        if not _is_small_icon_element(elem):
            continue
        d_rounded = transform_svg_d(elem["d_rest"], 1.0, 0.0, 0.0, decimals=1)
        lines.extend(_emit_android_path("        ", d_rounded, elem["attrs"], f'{elem["id"]} ({elem["group"]})'))
    lines.append("    </group>")
    lines.append("</vector>")
    return "\n".join(lines) + "\n"


def build_android_launcher_monochrome_xml() -> str:
    """
    Generate app/src/main/res/drawable/ic_launcher_monochrome.xml.
    Single-color #FFFFFF stencil for Android 13+ themed icons using negative-space cutouts.
    """
    lines = [
        '<?xml version="1.0" encoding="utf-8"?>',
        "<!--",
        "  Monochrome stencil layer for Android 13+ themed icons.",
        "  Generated by design/logo/logo.py from design/logo/scene.py — do not edit by hand.",
        "  Viewport 108x108 with artwork strictly centered within the 72dp safe circle.",
        "-->",
        '<vector xmlns:android="http://schemas.android.com/apk/res/android"',
        '    android:width="108dp"',
        '    android:height="108dp"',
        '    android:viewportWidth="108"',
        '    android:viewportHeight="108">',
        "    <group",
        '        android:scaleX="0.125"',
        '        android:scaleY="0.125"',
        '        android:translateX="22"',
        '        android:translateY="22">',
    ]
    for elem in SYMBOL_ELEMENTS:
        if elem["group"] == "fundo":
            continue
        if not _is_small_icon_element(elem):
            continue
        # Omit dark interior bands/spots so negative space preserves silhouette clarity
        if elem["attrs"].get("fill", "").upper() == DEEP_TEAL:
            continue
        mono_attrs = {}
        if "fill" in elem["attrs"] and elem["attrs"]["fill"] != "none":
            mono_attrs["fill"] = "#FFFFFF"
        if "stroke" in elem["attrs"]:
            mono_attrs["stroke"] = "#FFFFFF"
            mono_attrs["stroke-width"] = elem["attrs"]["stroke-width"]
            if "stroke-linecap" in elem["attrs"]:
                mono_attrs["stroke-linecap"] = elem["attrs"]["stroke-linecap"]
            if "stroke-linejoin" in elem["attrs"]:
                mono_attrs["stroke-linejoin"] = elem["attrs"]["stroke-linejoin"]
        d_rounded = transform_svg_d(elem["d_rest"], 1.0, 0.0, 0.0, decimals=1)
        lines.extend(_emit_android_path("        ", d_rounded, mono_attrs, f'{elem["id"]} ({elem["group"]})'))
    lines.append("    </group>")
    lines.append("</vector>")
    return "\n".join(lines) + "\n"


def build_android_brand_symbol_xml() -> str:
    """Generate app/src/main/res/drawable/brand_symbol.xml (transparent 48dp UI symbol)."""
    lines = [
        '<?xml version="1.0" encoding="utf-8"?>',
        "<!--",
        "  Standalone tucaVR tamarutaca brand symbol for in-app VR UI.",
        "  Generated by design/logo/logo.py from design/logo/scene.py — do not edit by hand.",
        "-->",
        '<vector xmlns:android="http://schemas.android.com/apk/res/android"',
        '    android:width="48dp"',
        '    android:height="48dp"',
        '    android:viewportWidth="512"',
        '    android:viewportHeight="512">',
    ]
    for elem in SYMBOL_ELEMENTS:
        if not _is_small_icon_element(elem):
            continue
        d_rounded = transform_svg_d(elem["d_rest"], 1.0, 0.0, 0.0, decimals=1)
        lines.extend(_emit_android_path("    ", d_rounded, elem["attrs"], f'{elem["id"]} ({elem["group"]})'))
    lines.append("</vector>")
    return "\n".join(lines) + "\n"


def build_android_brand_lockup_xml(letters_data: dict) -> str:
    """
    Generate app/src/main/res/drawable/brand_logo_lockup.xml.
    Frameless transparent horizontal lockup (680x228 viewport) optimized for VR UI panels
    (SidebarView, SettingsScreen). Compact relative glyph paths keep every <path> below
    Android Lint's 800-char VectorPath threshold.
    """
    scale = 220.0 / 512.0
    sym_tx = 44.0 - LOCKUP_OFFSET_X
    sym_ty = 40.0 - LOCKUP_OFFSET_Y
    lines = [
        '<?xml version="1.0" encoding="utf-8"?>',
        "<!--",
        "  Frameless horizontal brand lockup (tamarutaca symbol + tucaVR wordmark) for in-app VR UI.",
        "  Generated by design/logo/logo.py from design/logo/scene.py — do not edit by hand.",
        "-->",
        '<vector xmlns:android="http://schemas.android.com/apk/res/android"',
        '    android:width="143dp"',
        '    android:height="48dp"',
        f'    android:viewportWidth="{LOCKUP_VIEWPORT_W}"',
        f'    android:viewportHeight="{LOCKUP_VIEWPORT_H}">',
        "    <group",
        f'        android:scaleX="{_fmt(scale, 6)}"',
        f'        android:scaleY="{_fmt(scale, 6)}"',
        f'        android:translateX="{_fmt(sym_tx, 2)}"',
        f'        android:translateY="{_fmt(sym_ty, 2)}">',
    ]
    for elem in SYMBOL_ELEMENTS:
        if not _is_small_icon_element(elem):
            continue
        d_rounded = transform_svg_d(elem["d_rest"], 1.0, 0.0, 0.0, decimals=1)
        lines.extend(_emit_android_path("        ", d_rounded, elem["attrs"], f'{elem["id"]} ({elem["group"]})'))
    lines.append("    </group>")

    for char in ["t", "u", "c", "a", "V", "R"]:
        ch_data = letters_data["letters"][char]
        color = PALE_CYAN_TEXT if char in ("t", "u", "c", "a") else FLAME_ORANGE
        d_compact = _abs_to_rel_compact(
            ch_data["svg_path"], dx=-LOCKUP_OFFSET_X, dy=-LOCKUP_OFFSET_Y, decimals=1
        )
        lines.extend(_emit_android_path("    ", d_compact, {"fill": color}, f"wordmark '{char}'"))

    lines.append("</vector>")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# Lottie Helpers & Native 60fps Intro Animation (156 frames @ 60fps = 2.600s)
# ---------------------------------------------------------------------------


def make_lottie_shape_item(nm: str, contour: dict) -> dict:
    return {
        "ty": "sh",
        "nm": nm,
        "ks": {
            "a": 0,
            "k": {
                "c": contour["c"],
                "i": contour["i"],
                "o": contour["o"],
                "v": contour["v"],
            },
        },
    }


def make_lottie_claw_morph_item(nm: str, contour_rest: dict, contour_coil: dict, contour_strike: dict) -> dict:
    """Three-pose claw morph: rest -> coil (66-76) -> strike (76-82) -> hold (82-85) -> rest (85-98)."""
    k_rest = {"c": contour_rest["c"], "i": contour_rest["i"], "o": contour_rest["o"], "v": contour_rest["v"]}
    k_coil = {"c": contour_coil["c"], "i": contour_coil["i"], "o": contour_coil["o"], "v": contour_coil["v"]}
    k_strike = {"c": contour_strike["c"], "i": contour_strike["i"], "o": contour_strike["o"], "v": contour_strike["v"]}
    keyframes = [
        {"t": 0, "s": [k_rest], "e": [k_rest]},
        {"t": 66, "s": [k_rest], "e": [k_coil], **EASE_COIL},
        {"t": 76, "s": [k_coil], "e": [k_strike], **EASE_STRIKE},
        {"t": 82, "s": [k_strike], "e": [k_strike]},
        {"t": 85, "s": [k_strike], "e": [k_rest], **EASE_OUT},
        {"t": 98, "s": [k_rest], "e": [k_rest]},
        {"t": INTRO_FRAMES, "s": [k_rest]},
    ]
    return {
        "ty": "sh",
        "nm": nm,
        "ks": {"a": 1, "k": keyframes},
    }


def make_lottie_fill(nm: str, hex_color: str, opacity: float = 100.0) -> dict:
    return {
        "ty": "fl",
        "nm": nm,
        "c": {"a": 0, "k": hex_to_rgb(hex_color)},
        "o": {"a": 0, "k": opacity},
        "r": 1,
    }


def make_lottie_stroke(
    nm: str, hex_color: str, width: float, linecap: str = "round", linejoin: str = "round", opacity: float = 100.0
) -> dict:
    lc = 2 if linecap == "round" else (3 if linecap == "square" else 1)
    lj = 2 if linejoin == "round" else (3 if linejoin == "bevel" else 1)
    return {
        "ty": "st",
        "nm": nm,
        "c": {"a": 0, "k": hex_to_rgb(hex_color)},
        "o": {"a": 0, "k": opacity},
        "w": {"a": 0, "k": width},
        "lc": lc,
        "lj": lj,
    }


def make_lottie_transform(
    anchor=None,
    pos=None,
    scale=None,
    rot=0.0,
    opacity=100.0,
    pos_kf=None,
    scale_kf=None,
    rot_kf=None,
    op_kf=None,
) -> dict:
    anchor = anchor or [0.0, 0.0]
    pos = pos or [0.0, 0.0]
    scale = scale or [100.0, 100.0]
    tr = {"ty": "tr"}
    tr["a"] = {"a": 0, "k": [float(anchor[0]), float(anchor[1]), 0.0]}
    tr["p"] = {"a": 1, "k": pos_kf} if pos_kf else {"a": 0, "k": [float(pos[0]), float(pos[1]), 0.0]}
    tr["s"] = {"a": 1, "k": scale_kf} if scale_kf else {"a": 0, "k": [float(scale[0]), float(scale[1]), 100.0]}
    tr["r"] = {"a": 1, "k": rot_kf} if rot_kf else {"a": 0, "k": float(rot)}
    tr["o"] = {"a": 1, "k": op_kf} if op_kf else {"a": 0, "k": float(opacity)}
    return tr


def _build_element_group(elem: dict, morph_claw: bool = False) -> dict:
    attrs = elem["attrs"]
    p_items = []
    if morph_claw and "d_strike" in elem and "d_coil" in elem:
        c_rest = parse_svg_path(elem["d_rest"])
        c_coil = parse_svg_path(elem["d_coil"])
        c_strike = parse_svg_path(elem["d_strike"])
        if len(c_rest[0]["v"]) == len(c_coil[0]["v"]) == len(c_strike[0]["v"]):
            p_items.append(make_lottie_claw_morph_item(f'Claw_{elem["id"]}', c_rest[0], c_coil[0], c_strike[0]))
        else:
            p_items.append(make_lottie_shape_item(f'Claw_{elem["id"]}', c_rest[0]))
    else:
        for c_i, contour in enumerate(parse_svg_path(elem["d_rest"])):
            p_items.append(make_lottie_shape_item(f'Path_{elem["id"]}_{c_i}', contour))

    if "fill" in attrs and attrs["fill"] != "none":
        p_items.append(make_lottie_fill(f'Fill_{elem["id"]}', attrs["fill"]))
    if "stroke" in attrs:
        p_items.append(
            make_lottie_stroke(
                f'Stroke_{elem["id"]}',
                attrs["stroke"],
                float(attrs["stroke-width"]),
                attrs.get("stroke-linecap", "round"),
                attrs.get("stroke-linejoin", "round"),
            )
        )
    p_items.append(make_lottie_transform())
    return {"ty": "gr", "nm": f'{elem["id"]}_{elem["group"]}', "it": p_items}


def build_lottie_animation(letters_data: dict) -> dict:
    """
    Build the native 60fps 156-frame (2.600 s) Lottie intro JSON at 1400x560.
    Sea Floor is static on every frame; at frame 0 nothing else is visible.
    Choreography:
      - f0: Static Sea Floor backdrop only
      - f1-42: Disk blooms (86% -> 100%), 4 wave arcs draw with staggered trim paths,
        3 foam bubbles pop individually with elastic overshoot
      - f26-66: Tamarutaca emerges from the wave curl; compound eyes scan independently
        and lock on; antennae settle with elastic sway
      - f66-104: Coil anticipation (66-76), explosive raptorial strike (76-82),
        layered cavitation VFX (impact flash + primary/secondary shockwave rings +
        3 radiating micro-bubbles, 82-104), and claw recoil to rest (85-98)
      - f94-138: Symbol glides left [700,280] -> [465,280]; 'tuca' cascades in
        per-letter (100-131), 'VR' punches in with energetic orange pop (114-138)
      - f138-156: Static lock matching logo_final.svg and vr_splash.png identically
    """
    layers = []

    # ------------------------------------------------------------------
    # Layer 1: Wordmark Layer (tucaVR) — per-letter staggered reveal
    # ------------------------------------------------------------------
    wm_shapes = []
    letter_schedule = [
        ("t", 100, 122, PALE_CYAN_TEXT, False),
        ("u", 103, 125, PALE_CYAN_TEXT, False),
        ("c", 106, 128, PALE_CYAN_TEXT, False),
        ("a", 109, 131, PALE_CYAN_TEXT, False),
        ("V", 114, 136, FLAME_ORANGE, True),
        ("R", 118, 138, FLAME_ORANGE, True),
    ]
    for char, t_start, t_end, color, is_vr in letter_schedule:
        ch_data = letters_data["letters"][char]
        cx, cy = float(ch_data["cx"]), float(ch_data["cy"])
        items = [make_lottie_shape_item(f"{char}_{idx}", contour) for idx, contour in enumerate(ch_data["contours"])]
        items.append(make_lottie_fill(f"{char} Fill", color))
        if is_vr:
            t_peak = t_end - 5
            pos_kf = [
                {"t": 0, "s": [cx - 6.0, cy + 14.0, 0.0], "e": [cx - 6.0, cy + 14.0, 0.0]},
                {"t": t_start, "s": [cx - 6.0, cy + 14.0, 0.0], "e": [cx, cy, 0.0], **EASE_OUT_QUART},
                {"t": t_end, "s": [cx, cy, 0.0], "e": [cx, cy, 0.0]},
                {"t": INTRO_FRAMES, "s": [cx, cy, 0.0]},
            ]
            scale_kf = [
                {"t": 0, "s": [86.0, 86.0, 100.0], "e": [86.0, 86.0, 100.0]},
                {"t": t_start, "s": [86.0, 86.0, 100.0], "e": [104.0, 104.0, 100.0], **EASE_POP},
                {"t": t_peak, "s": [104.0, 104.0, 100.0], "e": [100.0, 100.0, 100.0], **EASE_OUT},
                {"t": t_end, "s": [100.0, 100.0, 100.0], "e": [100.0, 100.0, 100.0]},
                {"t": INTRO_FRAMES, "s": [100.0, 100.0, 100.0]},
            ]
        else:
            pos_kf = [
                {"t": 0, "s": [cx, cy + 18.0, 0.0], "e": [cx, cy + 18.0, 0.0]},
                {"t": t_start, "s": [cx, cy + 18.0, 0.0], "e": [cx, cy, 0.0], **EASE_OUT_QUART},
                {"t": t_end, "s": [cx, cy, 0.0], "e": [cx, cy, 0.0]},
                {"t": INTRO_FRAMES, "s": [cx, cy, 0.0]},
            ]
            scale_kf = None

        op_kf = [
            {"t": 0, "s": [0.0], "e": [0.0]},
            {"t": t_start, "s": [0.0], "e": [100.0], **EASE_OUT},
            {"t": t_start + 12, "s": [100.0], "e": [100.0]},
            {"t": INTRO_FRAMES, "s": [100.0]},
        ]
        items.append(
            make_lottie_transform(anchor=[cx, cy], pos_kf=pos_kf, scale_kf=scale_kf, op_kf=op_kf)
        )
        wm_shapes.append({"ty": "gr", "nm": f"letter_{char}", "it": items})

    layers.append(
        {
            "ddd": 0,
            "ind": 2,
            "ty": 4,
            "nm": "Wordmark (tucaVR)",
            "sr": 1,
            "st": 0,
            "ip": 96,
            "op": INTRO_FRAMES,
            "ks": {
                "a": {"a": 0, "k": [0, 0, 0]},
                "p": {"a": 0, "k": [311.0, 130.0, 0.0]},
                "s": {"a": 0, "k": [100, 100, 100]},
                "r": {"a": 0, "k": 0},
                "o": {"a": 0, "k": 100},
            },
            "shapes": wm_shapes,
        }
    )

    # ------------------------------------------------------------------
    # Layers 2-5: Layered Cavitation Impact VFX (frames 82-104)
    # Impact point at frame 82: body lunge (+6, -2) + strike club (451.5, 293.0)
    # -> (457.5, 291.0) in 512 space -> (786.6, 295.0) in 1400x560 canvas.
    # ------------------------------------------------------------------
    impact_x = round(700.0 + (457.5 - 256.0) * (220.0 / 512.0), 1)
    impact_y = round(280.0 + (291.0 - 256.0) * (220.0 / 512.0), 1)

    # 2a. Core Impact Flash (f82-89)
    layers.append(
        {
            "ddd": 0,
            "ind": 3,
            "ty": 4,
            "nm": "Cavitation Flash",
            "sr": 1,
            "st": 82,
            "ip": 82,
            "op": 90,
            "ks": {
                "a": {"a": 0, "k": [0, 0, 0]},
                "p": {"a": 0, "k": [impact_x, impact_y, 0.0]},
                "s": {
                    "a": 1,
                    "k": [
                        {"t": 82, "s": [35.0, 35.0, 100.0], "e": [155.0, 155.0, 100.0], **EASE_STRIKE},
                        {"t": 89, "s": [155.0, 155.0, 100.0]},
                    ],
                },
                "r": {"a": 0, "k": 0},
                "o": {
                    "a": 1,
                    "k": [
                        {"t": 82, "s": [95.0], "e": [0.0], **EASE_OUT},
                        {"t": 89, "s": [0.0]},
                    ],
                },
            },
            "shapes": [
                {"ty": "el", "nm": "Flash Disc", "p": {"a": 0, "k": [0, 0]}, "s": {"a": 0, "k": [22, 22]}},
                make_lottie_fill("Flash Fill", PALE_CYAN_FOAM),
                make_lottie_transform(),
            ],
        }
    )

    # 2b. Primary Cavitation Shockwave Ring (f82-98)
    layers.append(
        {
            "ddd": 0,
            "ind": 4,
            "ty": 4,
            "nm": "Cavitation Ring Primary",
            "sr": 1,
            "st": 82,
            "ip": 82,
            "op": 99,
            "ks": {
                "a": {"a": 0, "k": [0, 0, 0]},
                "p": {"a": 0, "k": [impact_x, impact_y, 0.0]},
                "s": {
                    "a": 1,
                    "k": [
                        {"t": 82, "s": [22.0, 22.0, 100.0], "e": [260.0, 260.0, 100.0], **EASE_STRIKE},
                        {"t": 98, "s": [260.0, 260.0, 100.0]},
                    ],
                },
                "r": {"a": 0, "k": 0},
                "o": {
                    "a": 1,
                    "k": [
                        {"t": 82, "s": [100.0], "e": [0.0], **EASE_OUT},
                        {"t": 98, "s": [0.0]},
                    ],
                },
            },
            "shapes": [
                {"ty": "el", "nm": "Primary Ring", "p": {"a": 0, "k": [0, 0]}, "s": {"a": 0, "k": [26, 26]}},
                make_lottie_stroke("Primary Ring Stroke", PALE_CYAN_FOAM, 5.5),
                make_lottie_transform(),
            ],
        }
    )

    # 2c. Secondary Harmonic Ring (f85-104)
    layers.append(
        {
            "ddd": 0,
            "ind": 5,
            "ty": 4,
            "nm": "Cavitation Ring Secondary",
            "sr": 1,
            "st": 85,
            "ip": 85,
            "op": 105,
            "ks": {
                "a": {"a": 0, "k": [0, 0, 0]},
                "p": {"a": 0, "k": [impact_x, impact_y, 0.0]},
                "s": {
                    "a": 1,
                    "k": [
                        {"t": 85, "s": [18.0, 18.0, 100.0], "e": [315.0, 315.0, 100.0], **EASE_OUT_QUART},
                        {"t": 104, "s": [315.0, 315.0, 100.0]},
                    ],
                },
                "r": {"a": 0, "k": 0},
                "o": {
                    "a": 1,
                    "k": [
                        {"t": 85, "s": [75.0], "e": [0.0], **EASE_OUT},
                        {"t": 104, "s": [0.0]},
                    ],
                },
            },
            "shapes": [
                {"ty": "el", "nm": "Secondary Ring", "p": {"a": 0, "k": [0, 0]}, "s": {"a": 0, "k": [26, 26]}},
                make_lottie_stroke("Secondary Ring Stroke", LIGHT_AQUA, 3.2),
                make_lottie_transform(),
            ],
        }
    )

    # 2d. Radiating Micro-Cavitation Bubbles (f83-102)
    micro_bubbles = []
    bubble_specs = [
        ("Bubble_NE", 83, 100, 38.0, -26.0, 7.5, PALE_CYAN_FOAM),
        ("Bubble_E", 84, 102, 50.0, 4.0, 6.0, LIGHT_AQUA),
        ("Bubble_SE", 83, 101, 34.0, 30.0, 5.5, PALE_CYAN_FOAM),
    ]
    for nm, t0, t1, dx, dy, diam, col in bubble_specs:
        b_pos = [
            {"t": t0, "s": [0.0, 0.0, 0.0], "e": [dx, dy, 0.0], **EASE_STRIKE},
            {"t": t1, "s": [dx, dy, 0.0]},
        ]
        b_scale = [
            {"t": t0, "s": [40.0, 40.0, 100.0], "e": [110.0, 110.0, 100.0], **EASE_POP},
            {"t": t0 + 6, "s": [110.0, 110.0, 100.0], "e": [30.0, 30.0, 100.0], **EASE_OUT},
            {"t": t1, "s": [30.0, 30.0, 100.0]},
        ]
        b_op = [
            {"t": t0, "s": [95.0], "e": [95.0]},
            {"t": t0 + 8, "s": [95.0], "e": [0.0], **EASE_OUT},
            {"t": t1, "s": [0.0]},
        ]
        micro_bubbles.append(
            {
                "ty": "gr",
                "nm": nm,
                "it": [
                    {"ty": "el", "nm": f"{nm}_el", "p": {"a": 0, "k": [0, 0]}, "s": {"a": 0, "k": [diam, diam]}},
                    make_lottie_fill(f"{nm}_fl", col),
                    make_lottie_transform(pos_kf=b_pos, scale_kf=b_scale, op_kf=b_op),
                ],
            }
        )
    layers.append(
        {
            "ddd": 0,
            "ind": 6,
            "ty": 4,
            "nm": "Cavitation Micro Bubbles",
            "sr": 1,
            "st": 83,
            "ip": 83,
            "op": 103,
            "ks": {
                "a": {"a": 0, "k": [0, 0, 0]},
                "p": {"a": 0, "k": [impact_x, impact_y, 0.0]},
                "s": {"a": 0, "k": [100, 100, 100]},
                "r": {"a": 0, "k": 0},
                "o": {"a": 0, "k": 100},
            },
            "shapes": micro_bubbles,
        }
    )

    # ------------------------------------------------------------------
    # Layer 6: Main Symbol (Mantis & Wave)
    # Glides from center [700, 280] to left anchor [465, 280] during f94-130.
    # ------------------------------------------------------------------
    sym_pos_kf = [
        {"t": 0, "s": [700.0, 280.0, 0.0], "e": [700.0, 280.0, 0.0]},
        {"t": 94, "s": [700.0, 280.0, 0.0], "e": [465.0, 280.0, 0.0], **EASE_OUT_QUART},
        {"t": 130, "s": [465.0, 280.0, 0.0], "e": [465.0, 280.0, 0.0]},
        {"t": INTRO_FRAMES, "s": [465.0, 280.0, 0.0]},
    ]
    scale_factor = (220.0 / 512.0) * 100.0
    sym_scale = [scale_factor, scale_factor, 100.0]

    sym_shapes = []

    # 1. Disk backdrop (fundo) — blooms smoothly f1-22
    disk_elem = SYMBOL_ELEMENTS[0]
    disk_items = [
        make_lottie_shape_item("Disk Path", parse_svg_path(disk_elem["d_rest"])[0]),
        make_lottie_fill("Disk Fill", disk_elem["attrs"]["fill"]),
        make_lottie_transform(
            anchor=[256.0, 256.0],
            pos=[256.0, 256.0],
            scale_kf=[
                {"t": 0, "s": [86.0, 86.0, 100.0], "e": [86.0, 86.0, 100.0]},
                {"t": 1, "s": [86.0, 86.0, 100.0], "e": [100.0, 100.0, 100.0], **EASE_OUT_QUART},
                {"t": 24, "s": [100.0, 100.0, 100.0], "e": [100.0, 100.0, 100.0]},
                {"t": INTRO_FRAMES, "s": [100.0, 100.0, 100.0]},
            ],
            op_kf=[
                {"t": 0, "s": [0.0], "e": [0.0]},
                {"t": 1, "s": [0.0], "e": [100.0], **EASE_OUT},
                {"t": 20, "s": [100.0], "e": [100.0]},
                {"t": INTRO_FRAMES, "s": [100.0]},
            ],
        ),
    ]
    sym_shapes.append({"ty": "gr", "nm": "fundo", "it": disk_items})

    # 2. Wave arcs (onda) — staggered trim paths
    wave_timings = [
        (1, 4, 32),   # p_01 outer cyan sweep
        (2, 24, 40),  # p_02 seamless inner curl continuing from p_01
        (3, 10, 36),  # p_03 bright aqua arc
        (4, 16, 40),  # p_04 deep teal harmonic arc
    ]
    for idx, t0, t1 in wave_timings:
        elem = SYMBOL_ELEMENTS[idx]
        attrs = elem["attrs"]
        wave_items = [
            make_lottie_shape_item(f"WaveArc_{idx}_{c_idx}", contour)
            for c_idx, contour in enumerate(parse_svg_path(elem["d_rest"]))
        ]
        wave_items.append(
            make_lottie_stroke(
                "Wave Stroke",
                attrs["stroke"],
                float(attrs["stroke-width"]),
                attrs.get("stroke-linecap", "round"),
                attrs.get("stroke-linejoin", "round"),
            )
        )
        wave_items.append(
            {
                "ty": "tm",
                "nm": "Wave Trim Path",
                "s": {"a": 0, "k": 0.0},
                "e": {
                    "a": 1,
                    "k": [
                        {"t": 0, "s": [0.0], "e": [0.0]},
                        {"t": t0, "s": [0.0], "e": [100.0], **EASE_OUT_QUART},
                        {"t": t1, "s": [100.0], "e": [100.0]},
                        {"t": INTRO_FRAMES, "s": [100.0]},
                    ],
                },
                "o": {"a": 0, "k": 0.0},
                "m": 1,
            }
        )
        wave_items.append(make_lottie_transform())
        sym_shapes.append({"ty": "gr", "nm": f"onda_{idx}", "it": wave_items})

    # 3. Foam bubbles (espuma) — individual elastic pop (f28-42)
    foam_timings = [(5, 28, 34, 38), (6, 31, 37, 41), (7, 34, 39, 42)]
    for idx, t0, t_peak, t1 in foam_timings:
        elem = SYMBOL_ELEMENTS[idx]
        cx, cy = elem["cx"], elem["cy"]
        foam_scale_kf = [
            {"t": 0, "s": [0.0, 0.0, 100.0], "e": [0.0, 0.0, 100.0]},
            {"t": t0, "s": [0.0, 0.0, 100.0], "e": [118.0, 118.0, 100.0], **EASE_POP},
            {"t": t_peak, "s": [118.0, 118.0, 100.0], "e": [100.0, 100.0, 100.0], **EASE_OUT},
            {"t": t1, "s": [100.0, 100.0, 100.0], "e": [100.0, 100.0, 100.0]},
            {"t": INTRO_FRAMES, "s": [100.0, 100.0, 100.0]},
        ]
        foam_items = [
            make_lottie_shape_item(f"Bubble_{idx}", parse_svg_path(elem["d_rest"])[0]),
            make_lottie_fill("Bubble Fill", PALE_CYAN_FOAM),
            make_lottie_transform(anchor=[cx, cy], pos=[cx, cy], scale_kf=foam_scale_kf),
        ]
        sym_shapes.append({"ty": "gr", "nm": f"espuma_{idx}", "it": foam_items})

    # 4. Tamarutaca body — articulated contiguous anatomical groups in SVG paint order
    # Whole-body emergence (f26-54) + coil pullback (f66-76) + lunge (f76-82) + settle (f85-98)
    body_pivot = [280.0, 275.0]
    body_pos_kf = [
        {"t": 0, "s": [body_pivot[0] - 36.0, body_pivot[1] + 24.0, 0.0], "e": [body_pivot[0] - 36.0, body_pivot[1] + 24.0, 0.0]},
        {"t": 26, "s": [body_pivot[0] - 36.0, body_pivot[1] + 24.0, 0.0], "e": [body_pivot[0], body_pivot[1], 0.0], **EASE_OUT_QUART},
        {"t": 54, "s": [body_pivot[0], body_pivot[1], 0.0], "e": [body_pivot[0], body_pivot[1], 0.0]},
        {"t": 66, "s": [body_pivot[0], body_pivot[1], 0.0], "e": [body_pivot[0] - 6.0, body_pivot[1] + 3.0, 0.0], **EASE_COIL},
        {"t": 76, "s": [body_pivot[0] - 6.0, body_pivot[1] + 3.0, 0.0], "e": [body_pivot[0] + 6.0, body_pivot[1] - 2.0, 0.0], **EASE_STRIKE},
        {"t": 82, "s": [body_pivot[0] + 6.0, body_pivot[1] - 2.0, 0.0], "e": [body_pivot[0] + 6.0, body_pivot[1] - 2.0, 0.0]},
        {"t": 85, "s": [body_pivot[0] + 6.0, body_pivot[1] - 2.0, 0.0], "e": [body_pivot[0], body_pivot[1], 0.0], **EASE_OUT},
        {"t": 98, "s": [body_pivot[0], body_pivot[1], 0.0], "e": [body_pivot[0], body_pivot[1], 0.0]},
        {"t": INTRO_FRAMES, "s": [body_pivot[0], body_pivot[1], 0.0]},
    ]
    body_rot_kf = [
        {"t": 0, "s": [8.0], "e": [8.0]},
        {"t": 26, "s": [8.0], "e": [0.0], **EASE_OUT_QUART},
        {"t": 54, "s": [0.0], "e": [0.0]},
        {"t": 66, "s": [0.0], "e": [-3.0], **EASE_COIL},
        {"t": 76, "s": [-3.0], "e": [2.0], **EASE_STRIKE},
        {"t": 82, "s": [2.0], "e": [2.0]},
        {"t": 85, "s": [2.0], "e": [0.0], **EASE_OUT},
        {"t": 98, "s": [0.0], "e": [0.0]},
        {"t": INTRO_FRAMES, "s": [0.0]},
    ]
    body_op_kf = [
        {"t": 0, "s": [0.0], "e": [0.0]},
        {"t": 26, "s": [0.0], "e": [100.0], **EASE_OUT},
        {"t": 48, "s": [100.0], "e": [100.0]},
        {"t": INTRO_FRAMES, "s": [100.0]},
    ]

    # Per-group articulated transforms (all settle to exact rest pose before lock)
    group_transforms = {
        "tail_fan": make_lottie_transform(
            anchor=[170.0, 355.0],
            pos=[170.0, 355.0],
            rot_kf=[
                {"t": 0, "s": [0.0], "e": [0.0]},
                {"t": 34, "s": [0.0], "e": [-7.0], **EASE_IN_OUT},
                {"t": 48, "s": [-7.0], "e": [2.5], **EASE_IN_OUT},
                {"t": 60, "s": [2.5], "e": [0.0], **EASE_OUT},
                {"t": 66, "s": [0.0], "e": [-5.0], **EASE_COIL},
                {"t": 76, "s": [-5.0], "e": [4.0], **EASE_STRIKE},
                {"t": 84, "s": [4.0], "e": [0.0], **EASE_OUT},
                {"t": 98, "s": [0.0], "e": [0.0]},
                {"t": INTRO_FRAMES, "s": [0.0]},
            ],
        ),
        "antennae": make_lottie_transform(
            anchor=[381.0, 250.0],
            pos=[381.0, 250.0],
            rot_kf=[
                {"t": 0, "s": [-7.0], "e": [-7.0]},
                {"t": 40, "s": [-7.0], "e": [3.0], **EASE_OUT},
                {"t": 54, "s": [3.0], "e": [0.0], **EASE_OUT},
                {"t": 66, "s": [0.0], "e": [-6.0], **EASE_COIL},
                {"t": 76, "s": [-6.0], "e": [7.5], **EASE_STRIKE},
                {"t": 84, "s": [7.5], "e": [-2.5], **EASE_OUT},
                {"t": 94, "s": [-2.5], "e": [0.0], **EASE_OUT},
                {"t": 104, "s": [0.0], "e": [0.0]},
                {"t": INTRO_FRAMES, "s": [0.0]},
            ],
        ),
        "olho_esq": make_lottie_transform(
            anchor=[352.2, 235.5],
            pos=[352.2, 235.5],
            rot_kf=[
                {"t": 0, "s": [0.0], "e": [0.0]},
                {"t": 44, "s": [0.0], "e": [-11.0], **EASE_IN_OUT},
                {"t": 56, "s": [-11.0], "e": [7.0], **EASE_IN_OUT},
                {"t": 66, "s": [7.0], "e": [4.0], **EASE_COIL},
                {"t": 76, "s": [4.0], "e": [8.0], **EASE_STRIKE},
                {"t": 84, "s": [8.0], "e": [0.0], **EASE_OUT},
                {"t": 98, "s": [0.0], "e": [0.0]},
                {"t": INTRO_FRAMES, "s": [0.0]},
            ],
        ),
        "olho_dir": make_lottie_transform(
            anchor=[367.2, 236.8],
            pos=[367.2, 236.8],
            rot_kf=[
                {"t": 0, "s": [0.0], "e": [0.0]},
                {"t": 47, "s": [0.0], "e": [10.0], **EASE_IN_OUT},
                {"t": 59, "s": [10.0], "e": [-6.0], **EASE_IN_OUT},
                {"t": 67, "s": [-6.0], "e": [5.0], **EASE_COIL},
                {"t": 76, "s": [5.0], "e": [9.0], **EASE_STRIKE},
                {"t": 85, "s": [9.0], "e": [0.0], **EASE_OUT},
                {"t": 99, "s": [0.0], "e": [0.0]},
                {"t": INTRO_FRAMES, "s": [0.0]},
            ],
        ),
    }

    # Partition body elements (indices 8..) into contiguous anatomical groups
    ordered_groups = []
    for elem in SYMBOL_ELEMENTS[8:]:
        g = elem["group"]
        if not ordered_groups or ordered_groups[-1][0] != g:
            ordered_groups.append((g, []))
        ordered_groups[-1][1].append(elem)

    body_groups = []
    for g_name, g_elems in ordered_groups:
        children = [_build_element_group(el, morph_claw=(g_name == "garra")) for el in g_elems]
        children.reverse()
        children.append(group_transforms.get(g_name, make_lottie_transform()))
        body_groups.append({"ty": "gr", "nm": f"part_{g_name}", "it": children})

    # Lottie draws shape arrays from last to first -> reverse so first ends up on top
    body_groups.reverse()
    body_groups.append(
        make_lottie_transform(
            anchor=body_pivot,
            pos_kf=body_pos_kf,
            rot_kf=body_rot_kf,
            op_kf=body_op_kf,
        )
    )
    sym_shapes.append({"ty": "gr", "nm": "tamarutaca", "it": body_groups})
    sym_shapes.reverse()

    layers.append(
        {
            "ddd": 0,
            "ind": 7,
            "ty": 4,
            "nm": "Symbol (Mantis & Wave)",
            "sr": 1,
            "st": 0,
            "ip": 0,
            "op": INTRO_FRAMES,
            "ks": {
                "a": {"a": 0, "k": [256.0, 256.0, 0.0]},
                "p": {"a": 1, "k": sym_pos_kf},
                "s": {"a": 0, "k": sym_scale},
                "r": {"a": 0, "k": 0},
                "o": {"a": 0, "k": 100},
            },
            "shapes": sym_shapes,
        }
    )

    # ------------------------------------------------------------------
    # Layer 7 (bottom): Static opaque Sea Floor radial-gradient background
    # ------------------------------------------------------------------
    center_rgb = hex_to_rgb(SEA_FLOOR_CENTER)[:3]
    edge_rgb = hex_to_rgb(SEA_FLOOR_EDGE)[:3]
    layers.append(
        {
            "ddd": 0,
            "ind": 8,
            "ty": 4,
            "nm": "Sea Floor",
            "sr": 1,
            "st": 0,
            "ip": 0,
            "op": INTRO_FRAMES,
            "ks": {
                "a": {"a": 0, "k": [0, 0, 0]},
                "p": {"a": 0, "k": [700.0, 280.0, 0.0]},
                "s": {"a": 0, "k": [SEA_FLOOR_ASPECT * 100.0, 100.0, 100.0]},
                "r": {"a": 0, "k": 0},
                "o": {"a": 0, "k": 100},
            },
            "shapes": [
                {
                    "ty": "rc",
                    "nm": "Sea Floor Rect",
                    "p": {"a": 0, "k": [0.0, 0.0]},
                    "s": {"a": 0, "k": [1400.0 / SEA_FLOOR_ASPECT, 560.0]},
                    "r": {"a": 0, "k": 0},
                },
                {
                    "ty": "gf",
                    "nm": "Sea Floor Gradient",
                    "o": {"a": 0, "k": 100},
                    "r": 1,
                    "g": {"p": 2, "k": {"a": 0, "k": [0.0, *center_rgb, 1.0, *edge_rgb]}},
                    "t": 2,
                    "s": {"a": 0, "k": [0.0, 0.0]},
                    "e": {"a": 0, "k": [SEA_FLOOR_RADIUS_Y, 0.0]},
                },
                make_lottie_transform(),
            ],
        }
    )

    return {
        "v": "5.5.2",
        "fr": INTRO_FPS,
        "ip": 0,
        "op": INTRO_FRAMES,
        "w": 1400,
        "h": 560,
        "nm": "tucaVR Intro",
        "ddd": 0,
        "assets": [],
        "layers": layers,
    }
