# tucaVR Brand Asset Pipeline (`design/logo/`)

This directory contains the source generators, parametric geometric model, font extraction pipeline, and committed exported assets for the **tucaVR Brand Identity**.

The brand identity centers on the **tamarutaca** (peacock mantis shrimp — *Odontodactylus scyllarus*), celebrating its rapid raptorial cavitation strike (~23 m/s) and hyperspectral stereoscopic vision.

---

## 1. Directory Structure

```text
design/logo/
├── requirements.txt         # Exact Python dependency versions (cairosvg and its deps, fonttools, pillow)
├── OFL.txt                  # SIL Open Font License v1.1 text for Baloo 2
├── README.md                # Documentation and reproduction guide (this file)
├── extract_letters.py       # Font outline extraction & optical kerning for Baloo 2 ExtraBold (weight 800)
├── letters.json             # Committed glyph outlines & optical centers for 'tucaVR' in Baloo 2 ExtraBold
├── scene.py                 # Single parametric geometric model (SVGs, Lottie 60fps & Android VectorDrawables)
├── logo.py                  # Primary orchestrator CLI generating all brand assets deterministically
├── simbolo.svg              # 512×512 master symbol
├── logo_final.svg           # 778×300 horizontal logo card with #121212 background and rx=28
├── logo_lockup.svg          # 680×228 frameless transparent horizontal lockup
├── intro.json               # 1400×560 native 60fps Lottie animation (156 frames), sea floor background
└── vr_splash.png            # 1400×560 Meta Horizon OS system splash image, opaque sea floor background
```

Associated runtime asset targets (all synced directly by `logo.py`):
- `app/src/main/assets/vr_splash.png`: Synced copy of `vr_splash.png` loaded by Meta Quest Horizon OS during cold launch via `<meta-data android:name="com.oculus.ossplash" android:value="true" />` in `AndroidManifest.xml`.
- `app/src/main/assets/intro.json`: Synced copy of `intro.json` played by `VRPresentation` once per process, after the OpenXR session gains focus.
- `app/src/main/res/drawable/ic_launcher_foreground.xml` & `ic_launcher_monochrome.xml`: Adaptive launcher icon layers optimized for small sizes within the 72dp safe circle.
- `app/src/main/res/drawable/brand_symbol.xml` & `brand_logo_lockup.xml`: Transparent Android `VectorDrawable` assets rendered in the VR UI via `VoidBrandLogo`.

Both `vr_splash.png` and `intro.json` share one opaque "sea floor" background: an elliptical radial gradient from a dark teal centre (`DEEP_TEAL` at 40 %) to pure `#000000`. It reaches black before the canvas edges, so every border pixel matches the black Horizon OS draws around the splash, and the intro panel fills its letterbox bands with the same black.

Intro timing: `intro.json` is authored as 156 frames @ 60 fps = 2.6 s. On the headset `VRPresentation` plays it at native 1x (`IntroSequenceController.PLAYBACK_SPEED`), 2.6 s at full 60 fps, then holds the final frame for 1 s (`HOLD_AFTER_END_MS`) and fades to Home. With reduced motion it shows the final frame for 0.5 s and cuts to Home.

---

## 2. Single Reproduction Command

On a clean checkout, run the single command below from the repository root to install dependencies in an isolated virtual environment and regenerate all assets. The environment lives in the gitignored `build/brand-venv/`, the one `scripts/test-brand-transition.sh` uses; a venv inside `design/logo/` would trip the suite's stray-artifact check.

```bash
python3 -m venv build/brand-venv && build/brand-venv/bin/pip install -r design/logo/requirements.txt && build/brand-venv/bin/python design/logo/logo.py
```

If dependencies from `requirements.txt` are already available in your environment, run directly:

```bash
python3 design/logo/logo.py
```

Running this command reproduces every design export, runtime asset, and Android brand drawable with **zero git diff** against committed files. `vr_splash.png` is rasterized by the system libcairo through `cairosvg`; without `cairosvg`, `logo.py` falls back to `rsvg-convert`, which produces a different PNG.

`scripts/test-brand-transition.sh` (also run by `make test` and CI) checks this reproduction, among other brand asset rules.

---

## 3. Font License Attribution

The wordmark "tucaVR" uses glyphs extracted from **Baloo 2 ExtraBold** (Weight 800), designed by Ek Type and licensed under the **SIL Open Font License, Version 1.1**.

- **Font Family:** Baloo 2
- **Designer / Copyright:** Copyright 2019 The Baloo 2 Project Authors (`https://github.com/EkType/Baloo2`)
- **License:** SIL Open Font License, Version 1.1 (`OFL.txt`)
- **Canonical Upstream Repository:** `https://github.com/google/fonts/tree/main/ofl/baloo2`

The full text of the license is included in [`OFL.txt`](OFL.txt).
