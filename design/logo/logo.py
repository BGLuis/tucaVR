#!/usr/bin/env python3
import sys

sys.dont_write_bytecode = True
"""
Brand Asset Orchestrator CLI for tucaVR.
Generates static vector assets (simbolo.svg, logo_final.svg, logo_lockup.svg),
native 60fps Lottie intro (intro.json), Horizon OS system splash (vr_splash.png),
and Android VectorDrawables (ic_launcher_foreground.xml, ic_launcher_monochrome.xml,
brand_symbol.xml, brand_logo_lockup.xml) from the unified parametric model in scene.py.
"""

import argparse
import json
import os
import shutil
import subprocess

# Ensure local imports work regardless of cwd
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_ROOT = os.path.abspath(os.path.join(SCRIPT_DIR, "..", ".."))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import scene  # noqa: E402


def load_letters_data(letters_path: str = None) -> dict:
    if not letters_path:
        letters_path = os.path.join(SCRIPT_DIR, "letters.json")

    if not os.path.exists(letters_path):
        print(f"[logo.py] letters.json missing at {letters_path}, extracting...", file=sys.stderr)
        import extract_letters

        data = extract_letters.extract_letters()
        with open(letters_path, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2, sort_keys=True)
            f.write("\n")
        return data

    with open(letters_path, "r", encoding="utf-8") as f:
        return json.load(f)


def render_svg_to_png(svg_content: str, output_path: str, width: int = 1400, height: int = 560):
    """
    Renders SVG content to PNG at exact dimensions.
    Prefers cairosvg (installed via requirements.txt).
    Falls back to rsvg-convert if cairosvg is not present.
    """
    svg_bytes = svg_content.encode("utf-8")
    png_bytes = None

    try:
        import cairosvg

        png_bytes = cairosvg.svg2png(
            bytestring=svg_bytes,
            output_width=width,
            output_height=height,
        )
    except ImportError:
        pass

    if png_bytes is None:
        try:
            p = subprocess.run(
                ["rsvg-convert", "-w", str(width), "-h", str(height)],
                input=svg_bytes,
                capture_output=True,
                check=True,
            )
            png_bytes = p.stdout
        except (subprocess.SubprocessError, FileNotFoundError) as e:
            raise RuntimeError(
                f"Failed to render PNG: neither cairosvg nor rsvg-convert is available. ({e})"
            )

    os.makedirs(os.path.dirname(os.path.abspath(output_path)), exist_ok=True)
    with open(output_path, "wb") as f:
        f.write(png_bytes)


def _write_text(path: str, content: str):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(content)


def main():
    parser = argparse.ArgumentParser(description="Generate tucaVR brand assets from parametric geometry.")
    parser.add_argument(
        "--output-dir",
        default=SCRIPT_DIR,
        help="Directory to write generated design exports (default: design/logo/)",
    )
    parser.add_argument(
        "--assets-dir",
        default=os.path.join(PROJECT_ROOT, "app", "src", "main", "assets"),
        help="Target app assets directory (default: app/src/main/assets/)",
    )
    parser.add_argument(
        "--res-drawable-dir",
        default=os.path.join(PROJECT_ROOT, "app", "src", "main", "res", "drawable"),
        help="Target Android drawable directory (default: app/src/main/res/drawable/)",
    )
    args = parser.parse_args()

    output_dir = os.path.abspath(args.output_dir)
    assets_dir = os.path.abspath(args.assets_dir)
    drawable_dir = os.path.abspath(args.res_drawable_dir)
    os.makedirs(output_dir, exist_ok=True)

    letters_data = load_letters_data()

    print("[1/8] Generating 512x512 master simbolo.svg...")
    simbolo_path = os.path.join(output_dir, "simbolo.svg")
    _write_text(simbolo_path, scene.build_simbolo_svg(pose="rest"))

    print("[2/8] Generating 778x300 horizontal logo_final.svg...")
    logo_path = os.path.join(output_dir, "logo_final.svg")
    _write_text(logo_path, scene.build_logo_final_svg(letters_data))

    print("[3/8] Generating 680x228 frameless transparent logo_lockup.svg...")
    lockup_path = os.path.join(output_dir, "logo_lockup.svg")
    _write_text(lockup_path, scene.build_logo_lockup_svg(letters_data))

    print(
        f"[4/8] Generating 1400x560 native {scene.INTRO_FPS}fps Lottie intro.json "
        f"({scene.INTRO_FRAMES} frames = {scene.INTRO_FRAMES / scene.INTRO_FPS:.1f}s)..."
    )
    intro_path = os.path.join(output_dir, "intro.json")
    lottie_data = scene.build_lottie_animation(letters_data)
    with open(intro_path, "w", encoding="utf-8") as f:
        json.dump(lottie_data, f, indent=2)
        f.write("\n")

    print("[5/8] Rendering 1400x560 Horizon OS system splash vr_splash.png...")
    splash_png_path = os.path.join(output_dir, "vr_splash.png")
    render_svg_to_png(scene.build_splash_svg(letters_data), splash_png_path, width=1400, height=560)

    # Sync runtime assets to app/src/main/assets/
    if os.path.exists(assets_dir):
        shutil.copyfile(splash_png_path, os.path.join(assets_dir, "vr_splash.png"))
        shutil.copyfile(intro_path, os.path.join(assets_dir, "intro.json"))

    # Generate Android VectorDrawables into app/src/main/res/drawable/
    generated_drawables = []
    if os.path.exists(drawable_dir):
        print("[6/8] Generating adaptive launcher icons (ic_launcher_foreground / monochrome)...")
        fg_path = os.path.join(drawable_dir, "ic_launcher_foreground.xml")
        mono_path = os.path.join(drawable_dir, "ic_launcher_monochrome.xml")
        _write_text(fg_path, scene.build_android_launcher_foreground_xml())
        _write_text(mono_path, scene.build_android_launcher_monochrome_xml())
        generated_drawables.extend([fg_path, mono_path])

        print("[7/8] Generating standalone UI symbol VectorDrawable (brand_symbol.xml)...")
        sym_xml_path = os.path.join(drawable_dir, "brand_symbol.xml")
        _write_text(sym_xml_path, scene.build_android_brand_symbol_xml())
        generated_drawables.append(sym_xml_path)

        print("[8/8] Generating frameless horizontal UI lockup VectorDrawable (brand_logo_lockup.xml)...")
        lockup_xml_path = os.path.join(drawable_dir, "brand_logo_lockup.xml")
        _write_text(lockup_xml_path, scene.build_android_brand_lockup_xml(letters_data))
        generated_drawables.append(lockup_xml_path)

    print("\n✓ Brand assets successfully generated:")
    for path in [simbolo_path, logo_path, lockup_path, intro_path, splash_png_path]:
        print(f"  - {path}")
    if os.path.exists(assets_dir):
        print(f"  - {os.path.join(assets_dir, 'vr_splash.png')}")
        print(f"  - {os.path.join(assets_dir, 'intro.json')}")
    for path in generated_drawables:
        print(f"  - {path}")


if __name__ == "__main__":
    main()
