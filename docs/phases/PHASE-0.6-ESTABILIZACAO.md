# Phase 0.6 — Stabilization

> **Objective**: Bridge the gap between what the codebase actually does and what the tracking
> documentation claims it does, validate on physical hardware (Meta Quest 3) everything built
> since Phase 0.3 under feature flags labeled "never validated on real headset", fix the MSAA
> regression introduced by the Vulkan migration, and resolve the two items from Phase 0.5 that
> still have zero lines of code (Multiple Screens, Eye Tracking) — either via minimal implementation
> or formal descope.
> **Prerequisite**: Phase 0.4 complete and stable. Phase 0.5 **partially** implemented —
> Advanced Virtual Environments (§3) and Lighting Adjustment (§4, via Ambient Mode) already exist
> in the codebase; Multiple Screens (§1) and Eye Tracking (§2) do not. This phase takes that gap as
> its starting point rather than reopening what is already done.
> **Expected Outcome**: Every item currently marked as "implemented, never validated on headset"
> gains a recorded validation session — leading to an explicit `defaultEnabled` decision in
> `FeatureFlags.kt`. Canonical documentation reflects the actual state of the repository.
> Phase 1.0 can begin on a tested, rather than assumed, foundation.

---

## 📋 Table of Contents

1. [Documentation Reconciliation](#1-documentation-reconciliation)
2. [Hardware Validation Checklist and Campaign](#2-hardware-validation-checklist-and-campaign)
3. [MSAA Fix in Vulkan](#3-msaa-fix-in-vulkan)
4. [Multiple Virtual Screens — Minimal Scope](#4-multiple-virtual-screens--minimal-scope)
5. [Eye Tracking — Scope Decision](#5-eye-tracking--scope-decision)
6. [Cross-Cutting Concerns of Phase 0.6](#6-cross-cutting-concerns-of-phase-06)
7. [Definition of Done — v0.6](#7-definition-of-done--v06)

---

## 1. Documentation Reconciliation

### Concept

Planning for this phase takes the canonical audit of documentation and code as its baseline to align status tracking and specifications with implementation reality. Planning on top of stale documentation regarding code state is the #1 risk of this phase — and the very reason it was created.

### Tasks

- [x] **T1.1** — Remove references to non-existent legacy reports and maintain technical documentation consolidated directly in `docs/phases/` and `docs/ARCHITECTURE.md`.

- [x] **T1.2** — Fix cross-references, broken links, and legacy repository names throughout documentation.

- [x] **T1.3** — Review implementation status of each technical task in corresponding phase files (`docs/phases/`), marking what is already implemented and identifying what still requires hardware validation.

- [x] **T1.4** — Add process guideline: every new feature or fix must directly update the corresponding phase checklist and canonical architecture, keeping code and docs continuously synchronized. Added to `CONTRIBUTING.md` (Cross-cutting rules) and to the pull request template.

### ⚠️ Pitfalls and Considerations

> [!CAUTION]
> **This section must complete before the others truly begin.** Sections 2–5 of this phase were designed from the actual code state (verified via grep, not assumptions) — any new feature started in parallel with T1.1–T1.4 by someone reading outdated docs risks rediscovering work already done.

---

## 2. Hardware Validation Checklist and Campaign

### Concept

`FeatureFlags.kt` maintains three flags with `defaultEnabled = false` and the identical comment — "never validated on real headset so far": `FOVEATED_RENDERING`, `PASSTHROUGH`, `AMBIENT_MODE`. Hand tracking has no flag but is in the same boat: no feature built since Phase 0.3 (environments, passthrough with chroma key/packed alpha, hand tracking, HDR, fisheye/cubemap/EAC, MQSR/upscaling, ambient halo) has a confirmed session on physical Quest 3 — following project convention ("nothing in this set of implementations has been run on Quest 3"). This section formalizes that gap as planned work with acceptance criteria per item, rather than leaving it indefinitely implicit.

```text
Validation Campaign Flow:

  Feature/Flag                  Script (T2.1)               Result
      │                             │                         │
      ├── Enable flag on device ───►│                         │
      │                             ├── Session ≥ 30 min ───► │
      │                             │   (or objective         │
      │                             │    functional criterion │
      │                             │    if not comfort)      │
      │                             │                         │
      │  ◄── Passed cleanly ────────┤                         │
      │      → defaultEnabled=true  │                         │
      │                             │                         │
      │  ◄── Reproducible issue ────┤                         │
      │      → file bug,            │                         │
      │        keep flag off        │                         │
```

### Tasks

- [x] **T2.1** — Write `docs/HARDWARE-VALIDATION-CHECKLIST.md`, one item per feature/axis, with objective acceptance criteria (verifiable and recordable, not "looks good"):
  ```markdown
  ## Foveated Rendering (XR_FB_foveation)
  - [ ] Enables without crash across all 5 levels (Off/Low/Med/High/Auto)
  - [ ] No noticeable visual degradation in foveated region on 4K video
  - [ ] FPS does not drop below 72 during level transitions

  ## Passthrough + Chroma Key + Packed Alpha
  - [ ] Screen remains stable in physical space for ≥ 5 min without noticeable drift
  - [ ] Chroma key removes green/blue background without visible halo on subject edges
  - [ ] Packed Alpha (HereSphere/DeoVR standard) cuts out correctly on at least 1 real clip

  ## Ambient Mode (lighting halo)
  - [ ] Halo follows dominant frame color with imperceptible latency
  - [ ] No measurable FPS drop with halo enabled (compare draw_call_count before/after)

  ## Hand Tracking
  - [ ] Pinch select works on all reachable UI buttons
  - [ ] Controller → hands → controller transition does not hang or duplicate cursor
  - [ ] Comfortable for sessions ≥ 10 min (subjective criterion, record impressions)
  ```

- [ ] **T2.2** — Execute checklist T2.1 on physical Quest 3, one block per session. For each item: record pass/fail; if failed, log backlog item with reproduction steps (use `scripts/capture-screen.sh`, `docs/DEBUGGING.md` §8 for visual evidence).

- [ ] **T2.3** — Upon successful validation of each feature, update `FeatureFlags.kt`: set `defaultEnabled = true` and remove the comment "never validated" (or replace with reference to validation session, e.g. "validated on physical Quest 3, see `docs/HARDWARE-VALIDATION-CHECKLIST.md`").

- [ ] **T2.4** — Run a comfort session ≥ 30 min testing Ambisonics soundfield rotation + head tracking (the only comfort feature testable before this phase). Note: `PHASE-0.3-POLISH-AUDIO.md` has no such open item (its only open task is T10.4, the Spanish-locale check, which this phase does not track either), so this is a new task rather than the closure of an old one. Headless result (2026-12-12 / 2026-12-19): a 35-minute AmbiX session showed no drift and no underruns after startup, the turns exposed a left/right mirror that this phase fixed, and `#359` suppressed rapid-turn > 4 kHz energy from −37 dB peak to −72.35 dB full-segment (max −60.69 dB in 10 ms windows, zero new underruns); roll ±30° was measured on 2026-12-24 (the source moves to the expected side both ways); wearer comfort and the listening check remain open on `#43` (`docs/HARDWARE-VALIDATION-CHECKLIST.md` Block 3).

### ⚠️ Pitfalls and Considerations

> [!IMPORTANT]
> **This section is the core of the phase, not just one item among others.** This is where the largest unmitigated risk lies: merged code never run on target hardware. Prioritize over Sections 3–5 if time is constrained.

> [!WARNING]
> **Physical session on Quest 3 is the scarcest resource in this phase.** T2.2 cannot be parallelized internally (requires headset), but T1 (documentation) and T3 (MSAA, pure code work) can proceed in parallel without competing for the same resource.

> [!NOTE]
> An issue in T2.2 does not necessarily block the rest of the campaign — features are largely independent (foveated rendering does not depend on passthrough). Continue the checklist and accumulate findings; do not stop the entire phase for a single bug.

---

## 3. MSAA Fix in Vulkan

### Concept

The Vulkan migration is understood to have lost the 4× MSAA that the GLES/OVRFW path previously had (not re-verified against the GLES path). UI/environment pipelines in `vr_player_app_vulkan.cpp` use `VK_SAMPLE_COUNT_1_BIT` across multiple occurrences, with no `VK_SAMPLE_COUNT_2/4/8_BIT` present. This affects edge sharpness across **all** non-video content (2D panels, environment geometry) — visual noise that complicates Section 2 (evaluators cannot easily distinguish "poor environment look due to lack of MSAA" from an "actual environment mesh bug").

### Tasks

- [x] **T3.1** — Measure the cost of re-enabling `VK_SAMPLE_COUNT_4_BIT` in UI/environment pipelines (`vr_player_app_vulkan.cpp`) via debug HUD (`draw_call_count`, `smoothed_gpu_time_ms`, already instrumented) — before/after in the same scene.

- [x] **T3.2** — If GPU cost is acceptable on XR2 Gen 2 (does not exceed budget keeping ≥ 72 FPS): re-enable 4× MSAA on these pipelines. **Do not touch** 2D/stereo video pipelines — video is a textured quad sampled through an immutable `VkSamplerYcbcrConversion` sampler (`video.frag`), already filtered, and intentionally avoids MSAA. *(As shipped, the video pipelines render at the same 4× sample count in the single pass, like every pipeline; the decision kept that. See `docs/VULKAN-MIGRATION-PLAN.md` §4.1.4.)*

- [ ] **T3.3** — If cost is prohibitive: explicitly document the decision (instead of leaving it as a silent regression) in `docs/VULKAN-MIGRATION-PLAN.md`, using measured numbers from T3.1 as justification. Not needed: the cost fit the budget, and the measured numbers are recorded in `docs/VULKAN-MIGRATION-PLAN.md` §4.1.4 all the same.

### ⚠️ Pitfalls and Considerations

> [!WARNING]
> **Re-enabling MSAA without measuring first is a critical pitfall.** XR2 Gen 2 has a tight GPU budget (~57% GPU spec estimate). T3.1 is mandatory before T3.2.

---

## 4. Multiple Virtual Screens — Minimal Scope

### Concept

Partially addresses **RF-2D-009** (priority 🟢 Low). `PHASE-0.5-PREMIUM.md` §1 specifies multiple screens with a full configurator (a `MAX_SCREENS = 3` limit in an earlier draft of the spec); currently zero lines of code exist (no `m_screens`/`MAX_SCREENS` anywhere in the code). Implementing the full spec would compete for the scarce hardware session resource. This section proposes a reduced scope that fulfills the requirement without full polish — explicitly leaving remainder for 1.0 or later.

### Tasks

- [x] **T4.1** — Before duplicating positioning mechanics for a second screen, fix the existing defect: the current flat screen (`PHASE-0.1-MVP.md` T3.6) is gated by the grip button and already persists its size/position per environment (`ScreenTransformStore.kt`, covered by `ScreenTransformStoreTest`; the overwrite-on-environment-switch defect was fixed in #124, closing #39). Confirmed on a Quest 3 on 2026-12-24 with a simulated controller: grip and thumbstick move and resize the screen, each environment gets its own placement back after a switch, and the one set in Cinema also survived restarts (session notes in `docs/HARDWARE-VALIDATION-CHECKLIST.md`).

- [x] **T4.2** — Implement `MAX_SCREENS = 2` (not 3): second screen reuses thumbstick move/resize mechanics fixed in T4.1, without the glTF positioning ghost configurator of the full Phase 0.5 spec. Implemented in #48/#49 with a second screen drawn in the eye buffer; closed once T4.1 confirmed the grip mechanics it reuses on a headset. Headless check on a Quest 3 (2026-12-12, build C of the session notes in `docs/HARDWARE-VALIDATION-CHECKLIST.md`, which predates the review fixes; debug broadcasts in `docs/DEBUGGING.md`, n = 3 per case, Void): two different files play together, and `dumpsys media.resource_manager` shows two `c2.qti.avc.decoder` clients, back to one after the second screen closes. With two 1080p streams the compositor holds 90–91 FPS (lowest 1 s sample 90, `App` 1.47 ms). With two 4K streams it also holds 90–91 FPS (lowest 90, `App` 2.28 ms), so the decoder limit was not reached at two. `MOVE_SECOND_SCREEN` moves and resizes the second screen without touching the first. On 2026-12-24 a simulated controller moved and resized each screen by grip without touching the other, and the second screen kept a median of 30.0 new frames per second from a 1080p 30 fps clip.
  ```cpp
  // Minimal scope: 2 screens, no auto-layout or positioning ghost.
  struct VirtualScreen {
      glm::vec3 position;
      glm::vec3 scale;
      PlaybackSource source;   // each screen has independent source
  };
  static constexpr int MAX_SCREENS = 2;
  std::vector<VirtualScreen> m_screens;
  ```

- [x] **T4.3** — Minimal UI to add/remove second screen (reuse existing modal pattern from `ScreenFormatModal.kt`/`EnvironmentSelectorModal.kt`, without a dedicated new tab). Done in #50 as a button in the playback controls. Checked on a Quest 3 on 2026-12-24 (build E of the session notes in `docs/HARDWARE-VALIDATION-CHECKLIST.md`, taps sent to the panels over adb): the button turns orange while a video is being picked, the file chosen in Files opens on the second screen with the first still playing (decoders 1 → 2), and pressing the button again closes it (decoders back to 1).

- [x] **T4.4** — Explicitly document in `PHASE-0.5-PREMIUM.md` §1 that full scope (auto layout, ghost configurator, `MAX_SCREENS = 3`) is deferred — not left implicit (recorded in #40).

### ⚠️ Pitfalls and Considerations

> [!IMPORTANT]
> **T4.1 before T4.2, always.** Phase 0.5 T1.4 plans independent spatial interaction per screen (raycast), which would duplicate those defects if built on the current mechanics. This is the opportunity to fix before duplicating.

---

## 5. Eye Tracking — Scope Decision

### Concept

Addresses **RF-UI-006** (priority 🟢 Low). Zero lines of code exist (`XR_EXT_eye_gaze_interaction` is only named in prose in `PHASE-0.5-PREMIUM.md` §2; there is no `eye_gaze` code anywhere). Unlike Section 4, the recommendation here is **explicit descope**, given calibration overhead + gaze-foveated UI relative to a 🟢 Low priority feature, while higher priority features are still awaiting physical validation (Section 2).

### Tasks

- [x] **T5.1** — Product decision: descope Eye Tracking from Phase 0.5/1.0, or accept cost and plan as dedicated post-1.0 phase. Eye Tracking formally descoped to post-1.0 backlog in `REQUIREMENTS.md` §9 and `PHASE-1.0-RELEASE.md` (recorded in #40).

### ⚠️ Pitfalls and Considerations

> [!IMPORTANT]
> **This decision must be formally recorded.** Without recording in T5.1, future readers (human or AI) will assume Eye Tracking remains a blocker for 1.0.

---

## 6. Cross-Cutting Concerns of Phase 0.6

> [!CAUTION]
> **Do not begin items from `PHASE-1.0-RELEASE.md` in parallel with this phase.** Onboarding, unified settings panel, store assets, and API docs presuppose a validated baseline. A VR bug found in Section 2 could invalidate completed onboarding screens or store screenshots.

> [!WARNING]
> **CI does not cover this phase's runtime behavior.** CI does compile the native layer (`cpp-checks` runs clang-format, shader validation and ASan host tests; `build-apk` runs the full native + Rust + Gradle build), but it cannot run OpenXR rendering, so rendering, OpenXR, or MSAA regressions are not detectable without manual execution on headset. Section 2 and Section 3 (T3.1) are inherently manual.

> [!NOTE]
> This phase does not strictly increment SemVer yet (strict SemVer starts at 1.0, see `PHASE-1.0-RELEASE.md` §7). `version.properties` may remain on `0.4.x`/`0.5.x` during this phase — phase numbering is organizational.

---

## 7. Definition of Done — v0.6

### Documentation
- [x] Canonical technical documentation (`docs/phases/`, `docs/ARCHITECTURE.md`, `docs/REQUIREMENTS.md`) reconciled with `develop` branch code
- [x] No broken references to non-existent reports or files
- [x] Implementation status of each technical task reviewed against current code (T1.3)

### Hardware Validation
- [ ] `docs/HARDWARE-VALIDATION-CHECKLIST.md` exists and every item has a recorded outcome (passed / issue with repro)
- [x] `FOVEATED_RENDERING`, `PASSTHROUGH`, `AMBIENT_MODE`: each has `defaultEnabled` decided based on real session (headless Quest 3 sessions; all three stay `false`, for the reasons in Blocks 1, 2 and 4 of `docs/HARDWARE-VALIDATION-CHECKLIST.md`)
- [ ] Hand tracking validated over session ≥ 10 min without cursor lockup (a 10-minute headless session with both trackers ran clean, and on 2026-12-24 a simulated hand pinched every player-bar control shown without a playlist and switched with an idle controller 6 times without a lockup; a switch while the controller gripped the browser did lock the pointer, which #393 fixes; real hands are still needed, Block 5)
- [ ] Ambisonics + head tracking validated over session ≥ 30 min (35 min headless with a turned listener and rapid-turn step fix `#359`, Block 3; roll ±30° measured on 2026-12-24; wearer comfort and listening check still open on `#43`)

### Rendering
- [x] MSAA measured (T3.1) and decision recorded (re-enabled or justified as infeasible): 4× kept, +0.7 to +1.3 ms, Block 7 of `docs/HARDWARE-VALIDATION-CHECKLIST.md`
- [x] No FPS drop below 72 attributable to MSAA change, if re-enabled (90 FPS in Cinema and Space, headless)

### Multiple Screens
- [x] Single screen positioning/persistence defect fixed (T4.1) before second screen exists (fixed in #124, confirmed on a headset on 2026-12-24)
- [x] 2 simultaneous screens with independent sources, without noticeable framerate degradation (headless: two 4K streams kept the app at 90 FPS on 2026-12-12, and a 1080p second screen kept its clip's 30 fps on 2026-12-24, see T4.2; the cadence of a 4K second screen was not measured, and nobody was wearing the headset)

### Eye Tracking
- [x] Scope decision recorded in `REQUIREMENTS.md` and `PHASE-1.0-RELEASE.md` (formally descoped to post-1.0 in #40)

### General
- [x] No regressions in test suites from phases 0.1–0.5
- [x] `cargo test -p protocols -p media-logic` and `./gradlew testDebugUnitTest` green (CI of #391 and #392, 2026-12-24)

---

*Phase 0.6 — Estimate: 2.5–4 weeks for an experienced solo developer, of which 6–10 dev-days strictly depend on physical Quest 3 sessions.*
*This phase adds no new end-user product features — the product remains identical in feature surface, but with a validated foundation and dependable documentation.*
*Dependency: none technically (can begin immediately); blocks the formal start of Phase 1.0.*
