# Hardware Validation Checklist (Meta Quest 3)

This checklist tracks physical hardware validation on the **Meta Quest 3** (Qualcomm Snapdragon XR2 Gen 2) for features implemented under feature flags or marked as *"never validated on real headset"* across Phases 0.3–0.5.

It serves as the execution standard for **Phase 0.6 §2 (T2.1)** and tracks the sub-issues **#41 through #47** under parent Epic **#34**.

---

## 🛠️ Global Execution & Diagnostic Tooling

Before and during any validation session on physical hardware, use the following tools:

1. **Frame Capture (Visual Validation):**
   ```bash
   ./scripts/capture-screen.sh
   # Or via manual broadcast:
   adb shell am broadcast -a com.tucavr.debug.CAPTURE_FRAME --es capture_path /sdcard/vr-frame-capture.ppm
   ```
   Extracts both eye framebuffers (`.left.ppm` and `.right.ppm`) directly from the OpenXR swapchain into `captures/` on the host PC (see `docs/DEBUGGING.md` §8).

2. **Performance HUD & Telemetry ("Stats for Nerds"):**
   - Enable via **Settings > Advanced > Technical Statistics** (the `FeatureFlags.Flag.DEBUG_STATS_PANEL` toggle; there is no ADB broadcast for it).
   - Real-time readouts exported by `native/src/debug_stats.h`:
     - `smoothed_gpu_time_ms` (target: the `QualityController` budget, `frame_interval × 0.85`: $\le 11.8\text{ ms}$ at 72 Hz, $\le 9.4\text{ ms}$ at 90 Hz)
     - `draw_call_count`
     - `video_fps`, `output_fps`, `decoded_fps`
     - `stutter_count`, `freeze_count`
   - CSV telemetry recording: enable via `FeatureFlags.Flag.DEBUG_STATS_EXPORT` (see `docs/DEBUGGING.md` §6).

3. **Automated Diagnostic Bundle:**
   ```bash
   ./scripts/collect-debug.sh --bugreport
   ```
   Captures device manifest, logcat, telemetry CSVs, and crash reports (`docs/DEBUGGING.md` §7).

---

## Headless session notes (2026-11-01)

Results below marked *headless* come from adb automation with the headset on a table: `debug.oculus.guardian_pause=1`, `vrpowermanager.prox_close`, preferences written with `run-as`, captures through `CAPTURE_FRAME`. They cover what telemetry and swapchain captures can prove. They do not replace a wearer: head motion, comfort, perceived quality and the composited passthrough are out of reach.

- A/B numbers use the Void environment with `debug.oculus.gpuLevel=4` and `cpuLevel=4`. With free clocks or a 3D environment, the same configuration ranged from 1.5 to 10 ms between launches, because of clock changes, `QualityController` scale and refresh changes, and the table pose.
- `output_fps` is the video cadence (30 fps on these clips), so the FPS criteria below were checked against `smoothed_fps` and the compositor's `VrApi FPS=` line.
- The Quest sleeps after about 10 minutes without a wearer, even with `prox_close` sent every 45 s, which caps headless sessions.
- Vulkan validation layers were not enabled in this session.


## Headless session notes (2026-12-12)

Same method as the 2026-11-01 session, firmware `53145330037100520`, with three additions. Compositor screenshots (`adb shell am startservice -n com.oculus.metacam/.capture.CaptureService -a TAKE_SCREENSHOT`, saved to `/sdcard/Oculus/Screenshots`) show the composited output, passthrough and direct layers included. Compositor recordings (`-a START_INTERNAL_CAPTURE_TO_DISK` / `STOP_INTERNAL_CAPTURE_TO_DISK`, 1920×1080 at about 30 fps with the app's stereo audio, saved to `/sdcard/Oculus/VideoShots`) allowed frame timing and binaural audio measurements. `screen_off_timeout` was raised to 2 h for the 35-minute run and restored afterwards.

The room was dark, so tracking ran in 3DoF the whole time (`Mode=...,3DoF` in the tracking log); positional results are out of reach. The app's `main` log buffer is 256 KiB, so long runs were also logged by a continuous `adb logcat` on the host.

The results come from four debug APKs, none of them a commit of this branch:

- **Build A:** `09d5335` plus two debug-only changes later committed with #43: the adb camera offset also turns the audio listener, and the audio decoder logs its channel layout. No rendering change.
- **Build B:** build A plus an intermediate cube-shader edit that turned out wrong; its projection captures are not used.
- **Build C:** build A plus the final cube-shader fix (#46), the AmbiX fix (#43) and the second screen (#48–#50): the branch's code before review fixes.
- **Build D:** build C without the AmbiX fix, with `-PenableVulkanValidation=true`.

Each block's follow-up names the builds it used.

## Headless session notes (2026-12-24)

Same method and firmware (`53145330037100520`) as the 2026-12-12 session, nobody wearing the headset. The room was lit this time, so tracking ran in 6DoF. Input came from the `SIMULATE_INPUT` broadcast of #391, which replaces the aim pose, buttons or hand joints at the top of `UpdateInteraction` and leaves the hit test, touch, grab, save and hand filter as the production code. It proves the app's logic, not that a real hand is tracked well or is comfortable. The numeric head pose came from `LOG_HEAD_POSE`.

- **Build E:** `develop` at `d50b24c`.
- **Build F:** build E plus #390 (`a3b7508`), #391 (`7eeef83`) and #392 (`121ab33`), merged locally.
- **Build G:** build E plus #390 (`a3b7508`), #391 (`20207bd`) and #392 (`9a4f31a`), merged locally.
- **Build H:** build G plus #393 (`25ac367`).

Passthrough was checked through the app swapchain only, so no picture of the room was taken: the composite over the real feed was not looked at in this session.

Results that belong to no single block:

- **Screen placement per environment (T4.1, build G):** a grip drag with the thumbstick moved and enlarged the main screen in Space (x 0.00 → −0.56 m, width 3.81 → 4.77 m). Going to Cinema and back restored each environment's own placement, and a placement set in Cinema survived restarts of the app.
- **Two screens moved by grip (#49, builds F and G):** dragging or resizing either screen left the other where it was (second screen 3.01 → 3.61 m wide and 0.78 m sideways; main screen 6.60 → 6.00 m wide and 0.73 m sideways). The second screen showed a median of 30.0 new frames per second from a 30 fps clip, with the main 1080p video playing. The laser picks the nearest screen, so a second screen dragged behind the main one can only be grabbed by the part that sticks out.
- **Default place of the second screen in Cinema:** it should open 0.15 m clear of the main screen (`PlaceSecondScreen`), but the ±4 m limit on a screen's position holds its centre at x = 4 m. With this headset's saved 6 m wide main screen the two overlapped by 0.5 m. With Cinema's own default (8 m wide, `EnvironmentRegistry.kt`) the same code gives a 4 m second screen and a 2 m overlap; that case is computed, not run.
- **SDR and HDR ramps (#46, build G):** the gray ramp captured at 34, 70, 106, 142, 178, 214, 251 and the PQ ramp at 25, 75, 150, 215, 244, 254, within 1 code value of the 2026-12-12 levels. The PQ step that captured at 252 then was not separated from its 254 neighbour by this measurement.

---

## Block 1: Foveated Rendering (`XR_FB_foveation`) — Sub-issue #41

Validates fixed foveated rendering via the Vulkan pipeline (`vr_player_app_vulkan.cpp::ApplyFoveation`) to decide whether `FeatureFlags.Flag.FOVEATED_RENDERING` should default to `true`.

### Session Metadata
- **Date:** 2026-11-01 (headless, nobody wearing the headset)
- **Build Commit:** `af128b6` (debug APK)
- **Quest Firmware:** `52641960031600520` (Horizon OS API 160 build)
- **Tester / Device Serial:** Claude Code over adb / `2G97C5ZH9201LH`

### Debug Switch & Setup
- **Feature Flag:** Set `FOVEATED_RENDERING` in Settings or `FeatureFlags.kt`.
- **Test Asset:** 4K video clip ($3840 \times 2160$ at 60 fps or 72 fps).
- **Logcat Filter:**
  ```bash
  adb logcat -s VRPlayerAppVK:I VRPlayerAppVK:W VRPlayerAppVK:E
  ```

### Objective Pass Criteria
1. **Level Switching Without Crash:**
   - App transitions through all 5 foveation levels (`Off`, `Low`, `Medium`, `High`, `Auto`) without crashing or producing Vulkan validation layer warnings/errors.
2. **Framerate Stability:**
   - Framerate (`output_fps`) remains $\ge 72\text{ FPS}$ continuously during level changes.
3. **Foveal Region Quality:**
   - Zero visible pixelation, tearing, or rendering artifacts in the central foveal cone ($< 15^\circ$ eccentricity) on 4K playback.
4. **GPU Timing:**
   - `smoothed_gpu_time_ms` at `High` foveation is strictly less than or equal to `smoothed_gpu_time_ms` with foveation `Off`.

### Results & Metrics
*Headless, Void, Sphere360 with the 4K clip, pinned clocks, n = 3 launches per level:*

- `Off`  GPU Time: 1.24 ms | FPS: 90
- `Low`  GPU Time: 1.24 ms | FPS: 90
- `Med`  GPU Time: 1.24 ms | FPS: 90
- `High` GPU Time: 1.24 ms | FPS: 90
- `Auto` GPU Time: 1.24 ms | FPS: 90 (the runtime reports level 1)
- **Finding:** the runtime reports each level (`VrApi Fov=`), but nothing changes: compositor `App` stays at 1.56–1.62 ms and `GPU%` at 0.23–0.24 on every level, and a High capture matches an Off capture (SSIM 0.9997). `CreateEyeSwapchains` chains no `XrSwapchainCreateInfoFoveationFB`, and there is no fragment density map in the render pass, so foveation has no effect on the Vulkan path.
- **Not run:** changing the level during playback (prefs are read at launch), Vulkan validation, foveal quality by eye.
- **Status:** [ ] PASSED | [x] FAILED (Issue: #232)
- **Decided Flag Default (`FOVEATED_RENDERING`):** [ ] `true` | [x] `false` until that is fixed

---

## Block 2: Passthrough, Chroma Key & Packed Alpha — Sub-issue #42

Validates `XR_FB_passthrough`, background keying, and packed transparency to decide defaults for `FeatureFlags.Flag.PASSTHROUGH` and `FeatureFlags.Flag.CHROMA_KEY`.

### Session Metadata
- **Date:** 2026-11-01 (headless, nobody wearing the headset)
- **Build Commit:** `af128b6` (debug APK)
- **Quest Firmware:** `52641960031600520` (Horizon OS API 160 build)
- **Tester / Device Serial:** Claude Code over adb / `2G97C5ZH9201LH`

### Debug Switch & Setup
- **Passthrough Toggle:** Settings UI or ADB environment switch:
  ```bash
  adb shell am broadcast -a com.tucavr.debug.SET_ENVIRONMENT --es environment_id passthrough
  ```
- **Test Clips:**
  - Standard 2D/3D clip for spatial anchoring.
  - Video with solid green (#00FF00) and blue (#0000FF) backdrop for Chroma Key.
  - HereSphere / DeoVR packed alpha clip (side-by-side RGB + Alpha mask).

### Objective Pass Criteria
1. **Spatial Anchoring Stability:**
   - The virtual screen quad stays anchored in physical space for $\ge 5\text{ minutes}$ with angular drift $< 1.0^\circ$ and positional drift $< 2.0\text{ cm}$ relative to room geometry.
2. **Chroma Key Boundary Precision:**
   - Chroma keying eliminates green/blue backgrounds with zero visible colored fringe or halo around high-contrast edges (verified by `scripts/capture-screen.sh`).
3. **Packed Alpha Cutout:**
   - Packed alpha clip separates transparency cleanly; transparent pixels blend into real-world passthrough feed without rendering black or white borders.

### Results & Metrics
- **Anchoring Drift after 5 min:** not run (needs a wearer) cm / deg
- **Chroma Key Artifacts:** [x] None detected | [ ] Fringing observed. *Headless, synthetic green and blue clips, one capture each: 0 key-tinted pixels among about 42,000 lit pixels. The composite over the real passthrough feed was not seen.*
- **Packed Alpha Cutout:** [ ] Clean transparency | [ ] Blend defect. *Not validated: no real DeoVR/HereSphere clip is available. A synthetic clip only shows the mode runs without a crash.*
- **Passthrough:** *headless, session starts and holds 90 FPS (`smoothed_fps` minimum 89.7), no crash.*
- **Status:** [ ] PASSED | [ ] FAILED (Issue: #_____)
- **Decided Flag Defaults:**
  - `PASSTHROUGH`: [ ] `true` | [x] `false`. The flag is the user's saved passthrough state (`VRActivity.kt` passes it to `nativeSetPassthroughEnabled` at startup), not a feature gate: `true` would open every new install in mixed reality. The feature works (see below) and stays one toggle away, shown only when `nativeIsPassthroughSupported()` confirms the extension.
  - `CHROMA_KEY`:  [ ] `true` | [x] `false`. Same reason: `true` would key green out of every video (the 2026-12-12 pre-#358 baseline also showed a thin fringe, resolved headless in the #358 follow-up below).

#### Follow-up (2026-12-12, headless)

*Builds A (passthrough, chroma key) and B (drift) of the 2026-12-12 session notes, the same headset on a table in a dark room. Compositor screenshots (`com.oculus.metacam` `TAKE_SCREENSHOT`, 1440×1440 per capture) include the passthrough feed, so the composite was checked this time, not only the app swapchain.*

- **Passthrough with 4K playback (n = 3, free clocks):** compositor 90–91 FPS (lowest 1 s sample 89), `App` 2.12–2.16 ms, no freeze, no stall, no fatal log.
- **Anchoring drift (5 min, 4K soak clip, screen drawn in the eye buffer, one capture per minute):** the screen moved at most 0.7 px in either eye between captures (phase correlation, 1680×1760 eye buffers), about 0.04° at roughly 0.06° per pixel. **Not verified as anchoring:** the tracking log reported `Mode=...,3DoF` with "no 6dof tracking" during the whole run, because the room was dark. The number shows a stable orientation only; positional drift against the room needs light and a wearer.
- **Chroma key on real footage:** the official DeoVR green-screen sample (VR180 SBS, 6144×3072 HEVC, 59.94 fps), mode 9, default similarity 0.35 and smoothness 0.10: 90 FPS, `App` 5.51 ms, no stall. The subject is keyed cleanly over the passthrough feed, but a thin dark-green outline follows the hair, arm and hand. In the 3 px band outside the subject, 1.9–3.8% of the pixels are green-tinted (green above both red and blue by more than 8 of 255) on 5 of 6 captures and 8.7% on the sixth, against 0.0–0.2% inside the subject. Whether a wearer sees it at the headset's angular resolution was not checked.
- **Chroma key despill fix follow-up (2026-12-19, headless, #358):** applying unconditional `ApplyChromaDespill` (`native/shaders/vulkan/video_common.glsl`) in both `stereo.frag` and `video.frag`, measured on `deovr_greenscreen_vr180_sbs.mp4` (mode 9, green key `#00FF00`, similarity 0.35, smoothness 0.10, `direct_video_layer=false`, 6 compositor screenshots vs same-session baseline):
  - Outer 3 px band green-tinted pixels (`G - max(R, B) > 8`): **0.002%–0.022%** across all 6 captures (same-session baseline: 3.014%–8.153%; meets ≤ 0.5%).
  - Inside subject green-tinted pixels: **0.000%–0.006%** across all 6 captures (meets ≤ 0.2%).
  - Total green-tinted pixels across the full 1440×1440 capture: 12,545–28,227 → **3–18**.
  - Mean warm skin hue shift vs same-session baseline (n = 5 frames with skin): **15.96° → 15.44°** (Δ = **0.52°**; meets ≤ 3.0°).
- **Chroma key on the synthetic clips:** green and blue backdrops keyed out over the passthrough feed, 90 FPS.
- **Packed alpha:** still not verified. No real packed-alpha clip was found to download; the official DeoVR packer is a Windows executable and was not run.
- **Status:** passthrough runs; chroma key PASSED fringe & skin-hue criteria headless after #358; anchoring and packed alpha not verified.

#### Follow-up (2026-12-24, headless)

*Build E (packed alpha) and build F (anchoring) of the 2026-12-24 session notes.*

- **Anchoring (5 min 29 s, passthrough on, 1080p clip, 6DoF, one numeric pose per second):** with the headset lying still, the tracked pose moved at most 0.45 cm and 0.25° (yaw 0.13°, pitch 0.13°, roll 0.25°) and ended 0.38 cm from its start, while the screen kept the same world position to the last logged digit. Both are inside the limits (2.0 cm, 1.0°). The first 24 of 330 samples reported an inferred position, the rest a tracked one. Walking around the screen was not tested: that needs a wearer.
- **Packed alpha on real footage:** no ready-made packed clip was found, so one was made from the official DeoVR green-screen sample: each eye converted to FISHEYE190, the matte written at 40% scale into the six segments of the [layout DeoVR documents](https://deovr.com/blog/59-how-to-use-the-new-alpha-channel-feature-for-perfect-passthrough), and the background painted magenta so any leak shows (4096×2048, mode 16). Every segment lands where the shader expects it: the dancer is whole in both eyes and nothing is lit outside (at most 144 stray pixels per capture).
  - With opacity 1.5 (default) or 1.0 and the default cutoff (0.06) and choke (65), a thin rim keeps the background colour (3.8–4.6% of the subject's pixels, both eyes). The matte is soft and stored at 40% scale, so the half-transparent border still carries the background.
  - With choke 100, cutoff 0.25 and opacity 1.0 the rim is gone (0.01–0.03%). The cutoff was written straight to the preferences: the slider in the player stops at 20%. Neither that value nor this pair at opacity 1.5 was captured on the headset.
  - The outline has a small step (up to about 15 px in the capture) on the horizontal line where the upper and lower mask segments meet. A host simulation of the shader on one frame shows it in the mask before the choke, so it comes from the stored matte: one mask texel covers 2.5 video pixels, and linear filtering cannot blend two segments stored at opposite edges of the frame.
  - The rim takes the clip's own background colour, so on a black background it is dark. A clip packed by DeoVR or HereSphere itself is still untested.
- **Status:** anchoring PASSED for a still headset; packed alpha cuts out correctly on real footage, with a coloured rim at the default settings (gone in the one stronger setting tried: choke 100, cutoff 0.25, opacity 1.0) and a small step where the mask segments meet.

---

## Block 3: Ambisonics & Head Tracking (Comfort Session) — Sub-issue #43

Validates spatial soundfield stability and binaural rendering over extended sessions, closing Task **T2.4** and the comfort requirement from `PHASE-0.3-POLISH-AUDIO.md`.

### Session Metadata
- **Date:** 2026-11-01 (headless, nobody wearing the headset)
- **Build Commit:** `af128b6` (debug APK)
- **Quest Firmware:** `52641960031600520` (Horizon OS API 160 build)
- **Tester / Device Serial:** Claude Code over adb / `2G97C5ZH9201LH`

### Debug Switch & Setup
- **Audio Mode:** `SPATIAL_AUDIO` and `SPATIAL_HEAD_TRACKING` enabled (`defaultEnabled = true`).
- **Test Asset:** First-Order Ambisonics (FOA / AmbiX format, 4 channels ACN/SN3D) with localized directional audio sources.
- **Duration:** $\ge 30\text{ minutes}$ continuous session.

### Objective Pass Criteria
1. **Soundfield Spatial Fixation:**
   - Directional audio cues remain anchored to absolute world coordinates when turning head $\pm 90^\circ$ yaw, $\pm 45^\circ$ pitch, and $\pm 30^\circ$ roll.
2. **Rotation Smoothness & Artifacts:**
   - Zero zipper noise, clicks, phase distortion, or buffer underruns during rapid angular head movements ($> 90^\circ/\text{s}$).
3. **Zero Long-Term Drift:**
   - After $\ge 30\text{ minutes}$ of continuous playback, sound sources maintain angular alignment within $\pm 5^\circ$ of their initial orientation.

### Results & Metrics
- **Session Duration:** not met. *Headless, synthetic FOA MKV, n = 2 runs: telemetry covers 595 s each, then the headset sleeps. 0 underruns after startup, 0 freezes, A/V drift at most 1.3 ms, 90 FPS. The stream's detection as Ambisonics was not confirmed by any log or telemetry field.*
- **Rapid Turn Audio Artifacts:** [ ] 0 detected | [ ] Audible clicks/zippers (needs a wearer)
- **Drift after 30 min:** not run (needs a wearer)
- **Status:** [ ] PASSED | [ ] FAILED (Issue: #_____)

#### Follow-up (2026-12-12, headless)

*Build B (the 35-minute run and the turns before the fix) and build C (the turns after it) of the 2026-12-12 session notes, Void, `SPATIAL_AUDIO` and `SPATIAL_HEAD_TRACKING` on, screen-locked off. Clip: a 500 Hz sine encoded as AmbiX FOA (ACN/SN3D, `SPATIAL-AUDIO-MODE=ambiX`) at azimuth 45° left, 35 min, 1920×960 picture. With nobody wearing the headset, `SET_CAMERA_OFFSET` turned the view and, in debug builds of this branch, the spatial-audio listener with it; the binaural output was recorded by the compositor (`com.oculus.metacam` `START_INTERNAL_CAPTURE_TO_DISK`, AAC stereo) and read as the 500 Hz level difference between the ears (ILD, left minus right).*

- **Detection:** the log now reads `AudioDecoder: 4 channels, layout AmbisonicsFoa(Acn, Sn3d)` for this file.
- **Soundfield direction: a left/right mirror, fixed on this branch.** Before the fix the source sat on the right: ILD −5.3 dB at yaw 0, centred (−0.8 dB) after a 45° turn to the right, and loudest on the left (+4.2 dB) after a 90° turn to the right. The decoder read AmbiX Y as "right" (`rust/media-logic/src/spatial_audio/ambisonics.rs`), while AmbiX puts a positive Y on the left (azimuth grows counter-clockwise; [Google spatial-media RFC](https://github.com/google/spatial-media/blob/master/docs/spatial-audio-rfc.md)). After the fix, 5 s per step:

  | Listener turn | yaw 0 | left 10° | right 10° | left 45° | left 90° | right 45° | right 90° | up 45° | down 45° |
  |---|---|---|---|---|---|---|---|---|---|
  | ILD (dB) | +5.5 | +4.8 | +6.0 | +1.0 | −4.0 | +6.5 | +4.0 | +5.6 | +5.5 |

  The source is on the left, near the centre when the listener faces it (left 45°), on the right after turning past it, and pitch leaves it in place, as expected for a source on the horizon. Roll was not driven: the debug offset has only yaw and pitch.
- **Long-term drift (35 min 20 s, one session):** the ILD at yaw 0 read −5.29 dB at 0, 10, 20, 30 and 34 min (pre-fix build), with no change at two decimals. A 10° turn moves it 0.5 to 0.8 dB, so the drift stayed under about 0.2°. The headset sat still in 3DoF tracking, so this covers the audio pipeline, not head-tracker drift.
- **Underruns and sync:** `audio_underrun_count` stayed at 768, all of them in the first seconds, for the whole 35 min; A/V drift at most 1.6 ms; 90–120 FPS; thermal level 0. After the file ends the counter climbs by one per missing sample (`rust/audio/src/output.rs:42-47`), so readings past the end of the clip are not underruns.
- **Rapid turns:** 60 jumps of 120° every 0.1 s, far harsher than a head because each jump is instantaneous. The energy above 4 kHz rose from −73 dB to at most −37 dB relative to the tone. The decoder smooths orientation once per block (`ambisonics.rs:93-95`), so a jump becomes a gain step at a block edge. Whether that is audible as a click or zipper was not checked by a listener.
- **Rapid-turn fix follow-up (2026-12-19, headless, #359, base `cf6024b` + #359 branch):** with per-sample quaternion slerp in `AmbisonicsDecoder::process_block` and per-sample HRIR crossfade in `SurroundVirtualizer::process_block`, the same 60 × 120° jump protocol on `ambix_sine45L_35min.mkv` in Void (compositor recording, 48 kHz AAC stereo, `smoothed_fps` 90.0, `audio_underrun_count` unchanged at 1152 -> 1152) measured > 4 kHz energy relative to 500 Hz:
  - Stationary (0.50–3.50 s): **−72.72 dB**
  - Jumps (3.75–11.20 s): **−72.35 dB** (+0.37 dB vs stationary; max −68.80 dB in 50 ms windows, −66.49 dB in 25 ms windows, −60.69 dB in 10 ms windows — all well below the −50 dB target).
- **Status:** detection, direction (after the fix), drift, underruns and rapid-turn spectral proxy (#359) PASSED headless; rapid-turn artifact audibility and comfort not verified by a wearer.

#### Follow-up (2026-12-24, headless)

- **Roll ±30° (build F, same clip and settings as the 2026-12-12 follow-up):** `SET_CAMERA_OFFSET` now takes a roll, positive towards the left shoulder, 3 s per step. With the view turned to yaw 45°, pitch −60°, the source sits above the head, so a roll has to move it sideways:

  | View | roll 0° | roll +30° | roll −30° |
  |---|---|---|---|
  | yaw 45°, pitch −60° (source overhead), ILD (dB, left positive) | +0.8 | −3.0 | +4.5 |
  | yaw 0°, pitch 0° (source 45° left), ILD (dB) | +5.3 | +2.7 | +6.4 |

  The source goes to the side away from the lowered ear and swings about equally both ways (−3.8 and +3.7 dB around the level position), so the soundfield stays fixed in the room.
- **Status:** roll PASSED headless. Listening and comfort still need a wearer.

---

## Block 4: Ambient Mode (Reactive Lighting Halo) — Sub-issue #44

Validates the bias lighting halo in the Void environment (the halo gating in `vr_player_input_vulkan.h`, which draws it only when `get_ambient_mode_enabled()` is set) to evaluate GPU overhead and determine the default for `FeatureFlags.Flag.AMBIENT_MODE`.

### Session Metadata
- **Date:** 2026-11-01 (headless, nobody wearing the headset)
- **Build Commit:** `af128b6` (debug APK)
- **Quest Firmware:** `52641960031600520` (Horizon OS API 160 build)
- **Tester / Device Serial:** Claude Code over adb / `2G97C5ZH9201LH`

### Debug Switch & Setup
- **Environment:** Void:
  ```bash
  adb shell am broadcast -a com.tucavr.debug.SET_ENVIRONMENT --es environment_id void
  ```
- **Feature Flag:** `AMBIENT_MODE` enabled.
- **Screen Glow Settings:** Test with `screen_glow_intensity = Strong (2)` and `Off (0)`.
- **Test Asset:** Clip with alternating high-contrast scene changes (e.g., solid red $\to$ solid blue $\to$ bright white).

### Objective Pass Criteria
1. **Dynamic Color Latency:**
   - The halo color reaches 90% of a new scene color within 0.6 s plus one sampling interval (`kAmbientColorBlendSeconds` = 0.26 s in `native/include/ambient_smoothing.h`, sampled every `kAmbientDecimationFrames` = 3rd frame in `vr_player_ambient.h`) following scene color changes, without noticeable flicker.
2. **Draw Call & GPU Overhead:**
   - Draw call count increase is $\le 2$ draw calls per eye with halo enabled.
   - `smoothed_gpu_time_ms` delta between halo ON and halo OFF is $< 0.8\text{ ms}$.
   - Framerate remains $\ge 72\text{ FPS}$ with zero introduced frame freezes.

### Results & Metrics
*Headless, Void, `ambient_steps.mp4` (1080p red/blue/white, 2 s each), pinned clocks, n = 3 per state:*

- **Halo OFF:** `smoothed_gpu_time_ms`: 0.11 ms | `draw_call_count`: 2 | FPS: 90
- **Halo ON:**  `smoothed_gpu_time_ms`: 0.40 ms (0.40, 0.40, 0.24) | `draw_call_count`: 4 | FPS: 90
- **Delta:** GPU: +0.29 ms | Draw calls: +2 in total, +1 per eye
- **Color tracking:** 12 captures show the halo following each scene color. The capture interval (about 1.75 s) is too coarse to measure the 0.6 s convergence. Flicker needs a wearer.
- **Scope note:** the code also draws the halo in `cinema` and `living_room` (`vr_player_input_vulkan.h:785-790`), not only Void. Those were not measured.
- **Status:** cost criteria PASSED in Void. The #233 follow-up below measured the rooms (over budget) and the colour latency; flicker is still not verified by a wearer.
- **Decided Flag Default (`AMBIENT_MODE`):** [ ] `true` | [x] `false`: #357 resolved colour latency (0.467 s to 90%) and #356 brought room cost below 0.8 ms (+0.220 ms cinema, +0.367 ms living_room); wearer flicker remains open on #233
- **Fallback Glow Mode (`getScreenGlowIntensityMode`):** [ ] Strong (2) | [x] Off (0), unchanged while the flag is off

#### Follow-up for #233 (2026-12-12, headless)

*Build A of the 2026-12-12 session notes, `screen_glow_intensity` = 2. The compositor recording (`com.oculus.metacam` `START_INTERNAL_CAPTURE_TO_DISK`, 1920×1080 at 29.9 fps) does capture the immersive view, so convergence was timed frame by frame on it.*

- **Colour convergence (Void, `ambient_steps.mp4`, 10 colour steps in one 20 s recording):** the halo reaches 63% of each step in 0.569 s (median) and 90% in 1.138 s (median, range 0.84–1.20 s). The colour is an exponential blend, `blend = elapsed / kAmbientColorSmoothSeconds` once per sampled frame (`RecordAmbientDownsample` in `native/src/vr_player_app_vulkan.cpp`), so 0.6 s is its time constant: the 63% point meets "0.6 s plus one sampling interval", the 90% point does not. Read as "converges", this is a gap of about 0.5 s.
- **Colour-blend fix follow-up (2026-12-19, headless, #357):** separating `kAmbientColorBlendSeconds` = 0.26 s (`0.6 / ln 10`, `native/include/ambient_smoothing.h`) while keeping `kAmbientColorSmoothSeconds` = 0.6 s for intensity fades (`native/src/vr_player_input_vulkan.h:1050-1058`), measured on `ambient_steps.mp4` in Void (compositor recording, 549 passthrough VFR frames at ~30 fps, exact PTS timestamps, 9 complete 2 s colour steps captured in 18.27 s):
  - 63% convergence: **0.233 s** median (range 0.200–0.233 s, baseline 0.569 s).
  - 90% convergence: **0.467 s** median (range 0.367–0.533 s, baseline 1.138 s — meets the ≤ 0.633 s target).
  - Settled halo stability (last 0.4 s of each step): max consecutive-frame luminance change **0.11/255** (median 0.04/255 — meets the ≤ 1.5/255 target).
- **Flicker:** not verified by a wearer. On the recording the settled halo changes by at most 1.5/255 of luminance between frames (0.11/255 after #357), and each transition is monotonic.
- **Cost in the rooms (pinned clocks, `ambient_steps.mp4`, n = 3 per state, rotated order):**
  - `cinema`: `smoothed_gpu_time_ms` 3.66 → 5.36 ms (+1.70; compositor `App` 4.03 → 5.10), draw calls 26 → 26–27, 90 FPS.
  - `living_room`: 3.53 → 5.86 ms (+2.33; `App` 3.92 → 5.58), draw calls 32 → 32–33, 90 FPS.
  - The on and off ranges do not overlap. Both deltas exceed the 0.8 ms criterion. Draw calls barely change, which points to per-pixel work: with the glow on, `ComputeRectangularScreenBounce` (`native/shaders/vulkan/environment.frag:65-158`) runs a diffuse and a specular screen bounce on every room fragment, and returns early only when the glow is off. That attribution was not profiled.
- **Screen-glow attribution & optimization follow-up (2026-12-19, headless, #356, base `cf6024b`):** `ambient_steps.mp4`, pinned clocks (`gpuLevel=4`, `cpuLevel=4`), n = 3 per state in rotated order (`0, 2, 2, 0, 0, 2`). Compare paired within-session deltas rather than raw `glow 0` totals, as absolute `glow 0` dropped between `09d5335` (2026-12-12) and `cf6024b` (2026-12-19) due to intervening changes and session conditions:
  - **Attribution build** (`ComputeRectangularScreenBounce` returning `vec3(0.0)` unconditionally, `cinema`): glow 0 `1.690 ms` (`1.686 / 1.691 / 1.691`), glow 2 `1.680 ms` (`1.676 / 1.679 / 1.686`), delta **−0.010 ms** (`90.0 FPS`, 26 draw calls), confirming the bounce function accounts for ~100% of the baseline +1.70 ms cost.
  - **Optimized shader** (single `screenAmbientTexture` fetch blended in UV space + exact `SrgbEotf`, `diffuseAtten * effGlow < 0.0004` early-out, lightweight Blinn-Phong specular with `F0` fading to zero at `roughness = 0.45`):
    - `cinema`: glow 0 `1.749 ms` (`1.743 / 1.756 / 1.749`), glow 2 `1.970 ms` (`1.966 / 1.973 / 1.970`), delta **+0.220 ms** (baseline +1.70 ms; meets < 0.8 ms), 90.0 FPS, 26 draw calls.
    - `living_room`: glow 0 `1.784 ms` (`1.794 / 1.780 / 1.777`), glow 2 `2.151 ms` (`2.154 / 2.154 / 2.144`), delta **+0.367 ms** (baseline +2.33 ms; meets < 0.8 ms), 90.0 FPS, 32 draw calls.
  - **Visual check (`cinema`, red frame, glow 0 vs glow 2 compositor screenshots):** left acoustic wall in front of the screen plane (`yaw 45°`, `y=150:650, x=0:440`, 220,000 px) shifted RGB `[30.89, 27.38, 28.51] → [49.22, 27.13, 28.06]` (`R - max(G, B)`: `2.38 → 21.15`, **+18.78**, max pixel diff **122/255**).
- **Status:** colour latency PASSED after #357 (90% in 0.467 s median, settled dL ≤ 0.11/255) and room cost PASSED after #356 (cinema +0.220 ms, living_room +0.367 ms, both 90.0 FPS); flicker not verified by a wearer. #233 stays open.

---

## Block 5: Hand Tracking (`XR_EXT_hand_tracking`) — Sub-issue #45

Validates optical hand tracking, pinch gestures, and controller-hand transitions across UI panels without input deadlocks.

### Session Metadata
- **Date:** 2026-11-01 (headless, nobody wearing the headset)
- **Build Commit:** `af128b6` (debug APK)
- **Quest Firmware:** `52641960031600520` (Horizon OS API 160 build)
- **Tester / Device Serial:** Claude Code over adb / `2G97C5ZH9201LH`

### Debug Switch & Setup
- **Input Mode:** Natural hands active (place Touch Plus controllers on flat surface).
- **Session Duration:** $\ge 10\text{ minutes}$ continuous UI interaction.

### Objective Pass Criteria
1. **Button Pinch Reliability:**
   - Pinch gesture (index finger + thumb touch) triggers `ACTION_DOWN` / `ACTION_UP` reliably on 100% of reachable UI buttons (Play/Pause, Seekbar, Settings, Audio/Subtitle menus).
2. **Controller $\leftrightarrow$ Hands Seamless Switching:**
   - Performing 3 consecutive switches (Pick up controller $\to$ Put down controller $\to$ Hands active $\to$ Pick up controller) results in:
     - Zero pointer freeze / unresponsive cursor.
     - Zero duplicate cursors or residual ghost rays in the 3D scene.
3. **Session Stability & Comfort:**
   - No tracking dropouts or gesture hysteresis locking during a $\ge 10\text{ minute}$ session. Record ergonomic notes.

### Results & Metrics
*Not validated: every item needs real hands. Headless evidence only: `XR_EXT_hand_tracking` is detected and both hand trackers are created, with no crash when `HAND_TRACKING` is on.*

- **Pinch Select Accuracy:** _____ / _____ buttons triggered correctly
- **Controller $\leftrightarrow$ Hands Transitions (3 cycles):** [ ] Clean | [ ] Cursor duplicated/frozen
- **Session Duration:** _____ minutes (must be $\ge 10$)
- **Ergonomics / Comfort Score (1–5):** _____ / 5
- **Status:** [ ] PASSED | [ ] FAILED (Issue: #_____)

#### Follow-up (2026-12-12, headless)

*Build B of the 2026-12-12 session notes, Cinema, `HAND_TRACKING` on, controllers left on the table, no hands in view.*

- **10-minute session:** the app stayed alive for 615 s of playback with `XR_EXT_hand_tracking` enabled and both hand trackers created (`Hand tracker esquerdo/direito criado com sucesso`). `smoothed_fps` never fell below 90, the compositor ran at 119–120 FPS, and there was no crash, fatal log or Vulkan error. The one `FREEZE` (255 ms) came 4 s after launch, as in most sessions of the day, so it belongs to startup.
- **Not verified:** pinch accuracy, controller-to-hands switching and comfort. They need real hands, and this run had none in view, so it only shows that the trackers do not destabilize a long session.

#### Follow-up (2026-12-24, headless, simulated input)

*Build F of the 2026-12-24 session notes, Cinema, `HAND_TRACKING` on. The joints were synthesized by `SIMULATE_INPUT`, so this covers the pinch filter, the ray and the UI, not the headset's hand recognition.*

- **Pinch on the player bar:** all 12 controls shown without a playlist answered. Play/pause and stop acted, rewind and forward 10 s each caused one seek, format, screen, environment, subtitles, audio, speed and volume opened their menus, and the second-screen button entered its pick mode. The rays were aimed by angle and each touch landed on its button, at most 39 px from the aim point on the 1582×800 panel. The playlist's previous, next and queue buttons, the seek bar, the home panel and the settings were not pinched.
- **Controller to hand and back, 3 cycles:** 6 of 6 switches logged one `Input: source` change each, with the pointer working after them.
- **Three grab defects on a change of input source, fixed in #393** (reproduced on build G, gone on build H):
  - A controller gripping the browser panel handed over to a hand: the next two pinches were ignored until a controller came back. Now every pinch lands.
  - A controller dragging the screen handed over to a hand already pinching: the screen jumped to the hand's ray and the jump was saved. Now it stays where the controller left it, twice in a row.
  - The input source lost in mid-drag: the screen was released at x 1.19 m, but 0.48 m stayed saved. Now 1.19 m is saved.
- **Not verified:** real hands (recognition, pinch reliability, tracking dropouts) and comfort.

---

## Block 6: 3D Projections, HDR, MQSR & Space Environment — Sub-issue #46

Validates stereoscopic spherical projections, HDR tonemapping, Meta Quest Super Resolution (MQSR), and the 3D Space environment.

### Session Metadata
- **Date:** 2026-11-01 (headless, nobody wearing the headset)
- **Build Commit:** `af128b6` (debug APK)
- **Quest Firmware:** `52641960031600520` (Horizon OS API 160 build)
- **Tester / Device Serial:** Claude Code over adb / `2G97C5ZH9201LH`

### Debug Switch & Setup
- **Projection ADB Overrides (`docs/DEBUGGING.md` §2):**
  ```bash
  # Sphere180 (mode 6), Vr180SBS (9), Cubemap/EAC (10-14), Fisheye190 (15-16)
  adb shell am broadcast -a com.tucavr.debug.SET_SCREEN_MODE --ei screen_mode 6
  adb shell am broadcast -a com.tucavr.debug.SET_ENVIRONMENT --es environment_id space
  ```
- **Test Assets:**
  - 1 HDR10 (BT.2020 PQ) 4K clip.
  - 1 stereoscopic 180° (VR180 SBS) clip and, if available, 1 Fisheye190 clip.
  - 1 Equirectangular / Cubemap / EAC clip.

### Objective Pass Criteria
1. **HDR10 Playback:**
   - Plays without colorspace clipping, crushing, or pipeline crashes; luminance levels map appropriately without blown highlights.
2. **Projection Geometry:**
   - VR180, Fisheye190, Cubemap, and EAC render straight lines without distortion or seam tears at texture boundaries.
3. **MQSR Upscaling:**
   - Toggling MQSR produces measurable edge contrast enhancement on text and video without dropping framerate below 72 FPS.
4. **Space Environment Performance:**
   - `space/model.glb` + skybox maintains $\ge 72\text{ FPS}$ sustained over $n \ge 3$ runs both idle and during 4K video playback ($\texttt{smoothed\_gpu\_time\_ms} \le 11.8\text{ ms}$ at 72 Hz).

### Results & Metrics
*Headless. Clips and captures are synthetic, generated with ffmpeg; forced modes use `SET_SCREEN_MODE`:*

- **HDR10 Render Status:** [ ] Clean color grading | [x] Washed out / crashed. *No crash, and the tonemap path runs. A PQ step ramp (10-bit codes 189–939) captures as 93, 149, 199, 233, 248, 253, 254, so the top steps are nearly merged. See the gamma finding below.*
- **SDR gamma finding:** a BT.709 gray ramp captures at the sRGB encoding of its video values (Y 47 captures as 101, Y 233 as 253). The video shaders write gamma-coded values to an `R8G8B8A8_SRGB` swapchain with no linearization, so midtones are lifted. This needs an eye check against another player.
- **Projection Seams / Geometry:** [ ] Verified clean | [x] Distortion detected. *Against an equirect reference, Cubemap3x2 (10), Cubemap6x1 (11) and EAC3x2 (12) match on the side faces but show the up and down faces rotated 180°, with a visible seam (SSIM 0.84–0.90 there, 0.94–0.97 on the sides). Sphere180 (6) and Fisheye190 (15) match in front (SSIM 0.995). In the SBS modes 7, 9, 13, 14 and 16 each eye samples its own half. Clips came from ffmpeg `v360`; confirm with a real YouTube EAC file.*
- **MQSR:** *modes 0–3 hold 90 FPS. Telemetry reports the mode (`QUAL`, `PERF`, `AUTO`, `mqsr_enabled=1`), and `PERF` renders at scale 0.8. No edge gain was shown: MQSR runs in the compositor, outside the capture, and SGSR1 did not change the Sobel measure on this content (0.957 vs 0.954). Needs an eye check on real footage.*
- **Space Environment (Idle):** *no session means no CSV, so ms is the compositor `App` value.*
  - Run 1: 90 FPS (0.81 ms) | Run 2: 90 FPS (0.80 ms) | Run 3: 90 FPS (0.81 ms). *Lowest 1 s sample: 80, 90, 89.*
- **Space Environment (4K Playback):** *free clocks, table pose, about 45 s each.*
  - Run 1: 90 FPS (0.94 ms) | Run 2: 90 FPS (0.94 ms) | Run 3: 90 FPS (1.20 ms). *Lowest 1 s sample: 80, 90, 90.*
- **Status:** [ ] PASSED | [ ] FAILED (Issue: #_____)

#### Follow-up (2026-12-12, headless)

*Build A (colour, HDR, Space, MQSR with the direct layer, the projections before the fix) and build C (the projections after it, MQSR with the direct layer off) of the 2026-12-12 session notes. Besides the app-swapchain captures, compositor screenshots (`com.oculus.metacam` `TAKE_SCREENSHOT`) show what the compositor outputs, direct layers and compositor filtering included.*

- **Cubemap and EAC up/down faces: fixed on this branch.** `stereo_cubemap.frag` sampled the top and bottom faces mirrored front-to-back against ffmpeg `v360`'s `c3x2`, `c6x1` and `eac` layouts. The earlier session read this as a 180° rotation; it is a mirror, and the fix negates only the face's vertical coordinate. Against the equirect reference of the same frame, SSIM of the up and down faces went from 0.83–0.90 to 0.96–0.98 for Cubemap3x2 and Cubemap6x1 and to 0.94 for EAC3x2, the side faces staying at 0.98–0.99; the "UP"/"DOWN" labels and quadrant colours now match the reference. EAC still shows small kinks, a few pixels, where lines cross a face edge; the cube layouts do not. Still only checked with ffmpeg-made clips: no real YouTube EAC file could be downloaded without signing in.
- **EAC edge kinks: fixed, confirmed on the headset (2026-12-24, headless, #392).** The shader mapped each EAC face over its full atlas cell, but the layout keeps 2 px of padding on the outer edges and around the boundary between the two rows (ffmpeg `vf_v360.c`, `pixel_pad`), and the anti-seam clamp froze another 0.2% of the face (1.9 px at 960 px) on each side. Running `stereo_cubemap.frag` on a desktop GPU against ffmpeg's mapping, the largest position error went from 3.3 px to below 0.01 px for EAC3x2 and EAC3x2 SBS at 1920 px of height, and the largest jump across a face edge from 0.36° to 0°. The cube layouts keep their clamp (0.23° jump) and render as before on uncropped buffers; in a padded buffer (1080 rows in 1088) they move by up to 1 px, to the more accurate position. On the Quest 3 (firmware `53145330037100520`, Void, foveation and direct video layer off, app-swapchain captures in 4 head directions per clip), the displacement normal to image edges against the equirect reference, in capture pixels (1680 px wide eye image, about 840,000 edge pixels per row, only shift and roll between runs removed), went from `develop` `d50b24c` to an integration build of #390, #391 and #392 (`121ab33`) as follows. Still no real YouTube EAC file.

  | Clip (mode), eye | Median | p95 | p99 |
  | --- | ---: | ---: | ---: |
  | `proj_eac3x2` (12), left | 0.90 → 0.23 px | 3.35 → 0.85 px | 5.60 → 1.54 px |
  | `proj_eac3x2` (12), right | 0.73 → 0.16 px | 3.36 → 0.72 px | 4.37 → 1.34 px |
  | `sbs_eac3x2` (14), left | 1.02 → 0.22 px | 3.47 → 0.89 px | 5.33 → 1.55 px |
  | `sbs_eac3x2` (14), right | 0.74 → 0.19 px | 3.29 → 0.80 px | 4.22 → 1.46 px |

- **SDR levels:** the BT.709 gray ramp (Y 0, 33, 70 … 250) now captures at 0, 34, 70, 106, 142, 178, 214, 250, so the gamma lift of the earlier session is gone.
- **HDR10:** the PQ step ramp captures as 24, 74, 150, 214, 244, 252, 254 (was 93, 149, 199, 233, 248, 253, 254): the low steps are no longer lifted, and the top three still sit within 10 code values, so the brightest highlights stay compressed. An HDR10 test-pattern clip (`hdr10_hevc_10bit_pq.mp4`, 1080p HEVC 10-bit PQ) plays at 90 FPS with saturated bars and no decode error. No real 4K HDR10 footage was played, and grading by eye was not judged.
- **MQSR / upscaling:** every mode holds 90 FPS (`PERF` renders at 0.8 scale and saves about 0.25 ms). No mode sharpens:
  - With the default direct video layer, a 4K still with text measures the same in modes 0–3 (Sobel mean 121.9–122.0, n = 3 each, with no mode pattern in the Laplacian variance), and even `PERF` at 0.8 scale looks identical. The flat video bypasses the eye buffer, which is what the upscaling setting acts on.
  - With the direct layer off (n = 2 each), upscaling softens the video: Laplacian variance 4328 in mode 0, 1800 in `QUAL` and 1088 in `PERF`; Sobel mean 131.8, 107.2 and 97.9. With upscaling on, the projection layer adds `QUALITY_SUPER_SAMPLING` and `AUTO_LAYER_FILTER` to `QUALITY_SHARPENING` (`native/include/layer_settings.h:24-30`), and the softer picture suggests the runtime picks supersampling. Whether that is the cause was not confirmed.
- **MQSR projection-layer flag A/B follow-up (2026-12-19, headless, #354, base `cf6024b`):** `direct_video_layer=false`, Void, `real_still_4k.mp4`, pinned clocks, n = 2 compositor screenshots per mode, exact text crop (`y=690:780, x=560:900` on 1440×1440). Both `XR_FB_composition_layer_settings` and `XR_META_automatic_layer_filter` were enabled on the first three builds (all with `OFF=0x08`); the fourth probe omits `XrCompositionLayerSettingsFB` when `OFF` (`OFF=0`) before removing `XR_META_automatic_layer_filter`:

  | Candidate flags | `OFF` text lap | `QUAL` text lap | `QUAL` sobel | `QUAL` GPU / FPS | `PERF` text lap | `PERF` GPU / FPS |
  | --- | ---: | ---: | ---: | ---: | ---: | ---: |
  | `SHARPENING \| SUPER_SAMPLING \| AUTO` (`0x2A`, previous, `OFF=0x08`) | 6372.5 / 6441.8 (6407.2) | 3123.8 / 3149.7 (3136.8) | 145.83 | 1.24 ms / 90.0 | 2007.2 / 2033.8 (2020.5) | 0.95 ms / 90.0 |
  | `SHARPENING \| AUTO` (`0x28`, `OFF=0x08`) | 6487.1 / 6417.5 (6452.3) | 3165.0 / 3174.4 (3169.7) | 145.87 | 1.25 ms / 90.0 | 1953.6 / 1938.5 (1946.0) | 0.94 ms / 90.0 |
  | `SHARPENING` alone (`0x08`, `OFF=0x08`) | 6514.4 / 6533.0 (6523.7) | 6472.7 / 6357.6 (6415.2) | 168.14 | 1.25 ms / 90.0 | 4648.7 / 4783.8 (4716.2) | 0.95 ms / 90.0 |
  | `OFF=0` vs `QUAL/PERF=0x08` (chosen, `AUTO` bit omitted; extension removed after probe) | 3291.2 / 3250.5 (3270.9) | 6854.1 / 6955.6 (6904.8) | 176.05 | 1.27 ms / 90.0 | 5044.5 / 5073.6 (5059.1) | 0.95 ms / 90.0 |

  The softening tracks `AUTO_LAYER_FILTER_BIT_META`, not `QUALITY_SUPER_SAMPLING_BIT_FB`: removing supersampling alone still halved `QUAL` sharpness (3169.7), while keeping `QUALITY_SHARPENING` alone when upscaling is on (and omitting `XrCompositionLayerSettingsFB` when off) raises `QUAL` text-crop Laplacian variance from 3270.9 to **6904.8 (+111%)** (Sobel `154.06 → 176.05`, **+14.3%**) and `PERF` to **5059.1 (+55%**, Sobel `168.30`) at 0.80 render scale and 90.0 FPS. It also makes `stats.mqsrEnabled` (`supportsMqsr && upscalingEnabled`) match what is actually submitted, and removes the now-unused `XR_META_automatic_layer_filter` enablement. Note that SGSR1 is skipped on this downscaled 4K still (`TexelFootprint > 1.05` in `video_common.glsl`).
- **Space environment:** with simulated head motion (yaw ±60°, pitch ±20°, free clocks, n = 3): compositor 90–91 FPS, lowest 1 s sample 90, `App` 3.34–3.37 ms, `smoothed_gpu_time_ms` 2.79–3.25. Idle and 4K playback at 4× MSAA: 90 FPS, n = 5 each (Block 7).
- **Status:** projection geometry PASSED after the fix (cube layouts; EAC edge kinks fixed in #392, checked with ffmpeg-made clips only), Space PASSED, HDR runs but top highlights stay compressed, MQSR projection-layer sharpening PASSED after #354 (`OFF=0` `3270.9 → QUAL=0x08` `6904.8` (+111%), `PERF=0x08` `5059.1` (+55%), both 90.0 FPS; direct video layer and real-footage eye check remain outside this run).

---

## Block 7: Vulkan MSAA Measurement & Decision — Sub-issue #47

Executes the measurement protocol for 4× MSAA on geometry pipelines (`vr_player_app_vulkan.cpp`) to satisfy Phase 0.6 Tasks **T3.1–T3.3**.

### Session Metadata
- **Date:** 2026-12-12 (headless, nobody wearing the headset)
- **Build Commit:** builds A (timings, captures) and D (validation layers) of the 2026-12-12 session notes (debug APKs; A is `09d5335` with debug-only audio changes, D also carries the #46 and #48–#50 rendering changes)
- **Quest Firmware:** `53145330037100520`
- **Tester / Device Serial:** Claude Code over adb / `2G97C5ZH9201LH`

### Debug Switch & Setup
- **Validation Layers (Check VUID-06853):**
  ```bash
  ./gradlew assembleDebug -PenableVulkanValidation=true
  adb logcat -s VkValidation:* VRPlayerAppVK:*
  ```
- **Runtime MSAA A/B Property (`debug.tucavr.msaa`):**
  ```bash
  # Force 1x baseline on the same APK
  adb shell setprop debug.tucavr.msaa 1
  adb shell am force-stop com.tucavr

  # Force 4x MSAA (or leave unset; 4x is the default when supported)
  adb shell setprop debug.tucavr.msaa 4
  adb shell am force-stop com.tucavr
  ```
- **Scenes:** Cinema Environment and Space Environment.

### Objective Pass Criteria & Measurement Protocol
1. **Baseline Measurement (T3.1):**
   - Record `smoothed_gpu_time_ms`, `draw_call_count`, and `output_fps` across $n \ge 3$ runs for both Cinema and Space environments in current 1× sample configuration.
   - Capture edge quality using `scripts/capture-screen.sh`.
2. **Prototype 4× Evaluation:**
   - Test prototype with 4× MSAA transient attachments and `pResolveAttachments`.
   - Check logcat: zero `VUID-VkGraphicsPipelineCreateInfo-multisampledRenderToSingleSampled-06853` errors.
3. **Decision Threshold (T3.2 / T3.3):**
   - If 4× MSAA maintains $\ge 72\text{ FPS}$ with $\texttt{smoothed\_gpu\_time\_ms} \le 11.8\text{ ms}$ (72 Hz budget): merge 4× MSAA.
   - If cost exceeds budget: record exact measured timings in `docs/VULKAN-MIGRATION-PLAN.md` with rationale.

### Results & Metrics
*Headless, pinned clocks (`gpuLevel`/`cpuLevel` 4), n = 5 launches per configuration in rotated order, the 4K soak clip for playback. `debug.tucavr.msaa` switched the sample count; `CreateRenderPass` logged `msaa=1x (prop='1')` and `msaa=4x (prop='4')` for each launch. "GPU" is the median `smoothed_gpu_time_ms` from the CSV, which only exists with a playback session; idle rows use the compositor `App` time. FPS is the compositor `FPS=` median.*

- **Cinema Baseline (1×):** Median GPU: 2.50 ms (`App` 3.33 ms; idle `App` 3.29 ms) | Draw calls: 26 | FPS: 90
- **Cinema Test (4×):**     Median GPU: 3.68 ms (`App` 4.49 ms; idle `App` 4.58 ms) | Draw calls: 26 | FPS: 90
- **Space Baseline (1×):**  Median GPU: 1.35 ms (`App` 2.25 ms; idle `App` 1.46 ms) | Draw calls: 18 | FPS: 90
- **Space Test (4×):**      Median GPU: 2.08 ms (`App` 2.96 ms; idle `App` 2.23 ms) | Draw calls: 18 | FPS: 90
- **Cost:** +0.7 to +1.3 ms per frame. The 1× and 4× ranges do not overlap in any scene, so the difference is real; with n = 5 the size is indicative. The worst case, 4.6 ms, is under half of the 9.4 ms budget at 90 Hz (11.8 ms at 72 Hz). The lowest 1 s sample of 81 FPS shows up with 1× as well, so it is not MSAA.
- **Edge quality:** captures at the same pose show smoother rail and frame diagonals at 4×. A gradient-energy measure on the edge crops drops from 8.36 to 7.15 (Space) and from 8.78 to 8.39 (Cinema).
- **Vulkan Validation (VUID-06853):** [x] Clean (0 errors) | [ ] Layer violation. *Build with `-PenableVulkanValidation=true`, Cinema and Space at 4×, Cinema at 1×. The layer loaded (`VK_LAYER_KHRONOS_validation encontrada, habilitando`) and reported no `multisampledRenderToSingleSampled` error. It reports other errors in both 1× and 4×, so they do not come from MSAA: `vkCreateFramebuffer` attachments not created with `VK_IMAGE_CREATE_SUBSAMPLED_BIT_EXT` in the fragment density map render pass (attachments 0–1 at 1×, 0–2 at 4×), `vkGetQueryPoolResults` on queries never reset, `vkCreateSamplerYcbcrConversion` with `VK_FORMAT_UNDEFINED`, a missing instance extension dependency, and an unused vertex attribute.*
- **Status:** [x] PASSED | [ ] FAILED (Issue: #_____)
- **Formal Decision:** [x] Enable 4× MSAA (T3.2), kept as the default since PR #239 | [ ] Descope & Document in VULKAN-MIGRATION-PLAN.md (T3.3)

---

## Block 8: 4K Flat Video Downscaling to Panel Angular Resolution — Issue #250

Validates that 4K video rendered on flat and curved virtual screens is downscaled to the headset's panel angular resolution with multi-tap area filtering, stopping high-frequency shimmering and aliasing while preserving fine detail.

### Session Metadata
- **Date:** 
- **Build Commit:** 
- **Quest Firmware:** 
- **Tester / Device Serial:** 

### Debug Switch & Setup
- **Test Asset:**
  Generate the synthetic 4K pattern test clip:
  ```bash
  ./scripts/generate-downscale-test-clip.sh
  ```
- **Deploy to Quest 3:**
  ```bash
  adb push testdata/4k-downscale-test-clip.mp4 /sdcard/Movies/
  ```
- **Screen Geometry:**
  Default Cinema / Void environment screen (1.35 m tall screen at 2.8 m distance).

### Objective Pass Criteria & Measurement Protocol
1. **Swapchain Resolution & Memory:**
   - In direct composition layer mode (`videoLayer`), swapchain extent is capped to target angular extent (`<= 1400` lines for 1.35 m @ 2.8 m).
   - Video smaller than target angular area (e.g. 1080p, 720p) keeps its native dimensions without upscaling.
2. **Visual Anti-Aliasing (Shimmering & Moire Elimination):**
   - Head rotation or gentle movement does not produce crawling shimmering or moire on the 1px, 2px, and 3px line pair patterns.
   - Record smallest legible text pattern (e.g., 14px vs 10px) with downscale area filtering compared to unfiltered single bilinear tap.
3. **Performance Stability:**
   - Playback holds $\ge 72\text{ FPS}$ continuously without frame drops or swapchain recreation thrashing during thumbstick zoom/drag.

### Results & Metrics
- **4K Extent on 1.35m @ 2.8m:** Configured target lines: _____ (expected: <= 1400 lines)
- **1080p Extent:** Configured target lines: 1080 lines (native preserved)
- **Line Pair Legibility (1px / 2px / 3px):**
  - Feature ON: _____
  - Feature OFF: _____
- **Smallest Legible Text:**
  - Feature ON: _____
  - Feature OFF: _____
- **Status:** [ ] PASSED | [ ] FAILED (Issue: #250) [not verified on real hardware]

---

## Block 9: Direct Video Layer Follows Zoom and Half SBS/OU Display Aspect — Issue #300

Validates that the direct video layer swapchains are sized for the screen as the user sees it (moved closer or resized) and that Half SBS/OU eyes keep their widescreen footprint instead of being downscaled as portrait pictures.

### Session Metadata
- **Date:** 
- **Build Commit:** 
- **Quest Firmware:** 
- **Tester / Device Serial:** 

### Setup
- **Test Assets:** a `3840x2160` Half SBS clip and a `3840x2160` 2D clip (the Block 8 pattern clip works for 2D).
- **Environment:** Cinema, direct video layer enabled, Stats for Nerds on.
- **Log:** `adb logcat -s VRPlayerAppVK | grep "Direct video layer"` prints each swapchain (re)creation with its size.

### Objective Pass Criteria & Measurement Protocol
1. **Half SBS footprint:** the Half SBS clip logs `2 swapchain(s) 1920x2160` (before the fix: about `1438x1618`). Fine detail matches the 2D clip at the same screen size.
2. **Zoom and drag:** in Cinema, pulling the 2D clip's screen from its default distance to about 1.5 m ends at `3840x2160`; the screen already starts at the 8 m resize limit there, so check enlarging in Void instead: the 2D clip starts at about `3230x1817` on the 2.8 m screen at 2.4 m and reaches `3840x2160` once the screen is about 3.3 m wide. The log shows a few recreations over each gesture (host model: 2 for Cinema from 7.8 m to 0.8 m, 1 for Void from 2.8 m to 8 m wide), not one per frame, and `smoothed_fps` stays at the refresh rate during the gesture.
3. **GPU cost:** `smoothed_gpu_time_ms` for the Half SBS clip stays within the `QualityController` budget (Global tooling §2).

### Results & Metrics
- **Half SBS swapchain extent:** _____ (expected: `1920x2160` per eye)
- **2D extent at default distance / at 1.5 m:** _____ / _____ (expected: about `2862x1610` on the Cinema 8 m screen at 7.8 m / `3840x2160`)
- **Void 2D extent at default size / enlarged:** _____ / _____ (expected: about `3230x1817` / `3840x2160`)
- **Recreations during one pull-closer gesture (Cinema) / one enlarge gesture (Void):** _____ / _____
- **`smoothed_gpu_time_ms` (Half SBS, 4K 2D close):** _____ / _____
- **Status:** [ ] PASSED | [ ] FAILED (Issue: #300) [not verified on real hardware]
