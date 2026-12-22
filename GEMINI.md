# GEMINI.md

This file provides architectural context, build workflows, testing guidelines, and coding conventions for **Gemini CLI / Antigravity** and other AI assistants working in the **tucaVR** repository.

> [!IMPORTANT]
> **Branching rule (`develop`, not `main`):** `main` is the release branch (and the default branch on GitHub, so freshly cloned forks start on `main`). **Never edit `main` directly or base feature/fix branches on `main`.** Before making any code or documentation changes, check the current branch (`git branch --show-current`), switch to `develop` (or `upstream/develop`), create a topic branch off `develop`, and target `develop` when opening pull requests. Only explicit release/hotfix PRs target `main`, and those must bump `version.properties` (`scripts/check-version.sh`).

---

## 1. Project Overview

The **tucaVR** is an immersive 2D/3D video player built specifically for the **Meta Quest 3** (Qualcomm XR2 Gen 2 platform).

- **Application Model:** 100% immersive OpenXR application (`NativeActivity`), declared with `<meta-data android:name="com.oculus.vr.mode" android:value="vr_only" />` in `AndroidManifest.xml`. There are **no** standard 2D Android activities or flat windows.
- **User Interface:** UI is rendered via `android.app.Presentation`s on `VirtualDisplay`s (Android `View`s for the main panels, Jetpack Compose + Android System WebView for the in-app web browser panel). The resulting buffers are rendered to textures and projected onto interactive 3D quad panels in VR space by the C++ engine.
- **Specifications & Requirements:** Technical specifications and Architecture Decision Records (ADRs) live in `docs/REQUIREMENTS.md`. Phase tracking and task breakdowns (`T1.1`, `T6.3`, etc.) reside in `docs/phases/PHASE-0.*.md`.
- **Code Language Conventions:** Source code comments, documentation (`docs/`), specifications, and commit messages are written in **English** (Conventional Commits) as the codebase is migrating entirely to English. User-facing UI strings remain localized under `res/values-*/`.

---

## 2. Three-Language Architecture

The system is strictly partitioned into three communicating layers:

```text
┌────────────────────────────────────────────────────────┐
│                   Kotlin (app/)                        │
│  UI (VirtualDisplay/Presentation), Room, Network Auth  │
└───────────────────────────▲────────────────────────────┘
                            │ JNI
┌───────────────────────────▼────────────────────────────┐
│                    C++ (native/)                       │
│ OpenXR Session, Vulkan/GLES Render Loop, Touch Inputs  │
└───────────────────────────▲────────────────────────────┘
                            │ C ABI (extern "C")
┌───────────────────────────▼────────────────────────────┐
│                    Rust (rust/)                        │
│ Demuxer (ffmpeg-next), MediaCodec, Oboe Audio, Network │
└────────────────────────────────────────────────────────┘
```

### Layer Responsibilities:

1. **Kotlin (`app/src/main/java/com/tucavr/`):**
   - Android application shell and lifecycle management (`VRActivity.kt`).
   - UI views using pure Android `View`s inside `VRPresentation` / `VRControlsPresentation` hosted on a `VirtualDisplay` (no XML layouts). The web browser panel (`browser/`) is the exception: Jetpack Compose + Android System WebView in `VRWebBrowserPresentation`.
   - Custom UI design system in `com.tucavr.designsystem` (`VoidButton`, `VoidTheme`, `VoidPanelChrome`, etc.).
   - Secure credential storage using `androidx.security:security-crypto` (`EncryptedSharedPreferences` — **never** store passwords in plain text).
   - Playback history persistence via Android Room DB using KSP (`app/src/main/java/com/tucavr/history/`).
   - Localization & i18n resources (`app/src/main/res/values/strings.xml`, `values-pt-rBR/strings.xml`, and `values-es/strings.xml`; verified by `I18nParityTest`).

2. **C++ (`native/src/`, built via CMake `native/CMakeLists.txt`):**
   - OpenXR session, swapchains, tracking, reference spaces (`XR_REFERENCE_SPACE_TYPE_STAGE`), and frame render loop.
   - The default Vulkan path does not link OVRFW; only the frozen GLES fallback is built on Meta's `SampleXrFramework` (OVRFW) from `sdk/meta-openxr-sdk/`.
   - **Graphics Backends:**
     - **Vulkan (`vr_player_app_vulkan.cpp`):** Primary/default graphics backend (see `docs/VULKAN-MIGRATION-PLAN.md`).
     - **OpenGL ES (`vr_player_app.cpp`):** Frozen fallback backend switchable via Gradle build property; no new rendering work goes into it.
   - Input handling for Meta Quest Touch Plus controllers, raycast intersection with floating 3D panels, and haptic feedback.
   - Zero-copy video frame import from decoded `AHardwareBuffer` pointers into GPU textures (`samplerExternalOES` on GLES or `VkSamplerYcbcrConversion` / external memory on Vulkan).

3. **Rust (`rust/`, cross-compiled to `aarch64-linux-android` via `cargo ndk`):**
   - Demuxing with `ffmpeg-next` (local files and custom network streams).
   - Hardware-accelerated video decoding via `ndk::MediaCodec`.
   - Low-latency audio rendering with `Oboe` (NDK).
   - Pure-Rust network streaming clients and format parsers (SMB 2/3, HTTP(S), FTP, SFTP, NFS, WebDAV, DLNA/UPnP, HLS, DASH).

### ⚠️ Critical FFI Boundary Rule (Kotlin $\leftrightarrow$ Rust)
> [!IMPORTANT]
> **Kotlin NEVER calls Rust directly.** Kotlin interacts strictly with C++ via JNI. C++ is the sole consumer of the flat `extern "C"` C-ABI exported by the `rust/bridge` crate. Do NOT introduce UniFFI or direct Kotlin $\leftrightarrow$ Rust bindings (ADR-002 in `docs/REQUIREMENTS.md`), because all video frames and audio states must synchronize with the C++ per-frame render loop.

---

## 3. Rust Workspace Partitioning (`rust/Cargo.toml`)

The Rust codebase is organized into modular crates to isolate Android NDK dependencies and enable fast local host testing:

| Crate | Responsibility | Host Compilation Status |
| :--- | :--- | :--- |
| `core` | Demuxer (`ffmpeg-next`), `MediaCodec` decoder, playback state machine (`PlaybackController`). | **NDK Only:** Transitive dependency on `ndk`, `ndk-sys`, `oboe-sys`. Does not compile on host x86_64 without NDK toolchain. |
| `audio` | Audio output stream via Oboe (NDK). | **NDK Only:** Requires Android NDK audio headers and runtime. |
| `media-logic` | Pure logic extracted from `core`: A/V synchronization (`SyncManager`), audio resampling math, volume/speed clamps, seek generation tracking. | **Host Testable:** Zero Android/hardware dependencies. Executes directly under `cargo test` on development host and CI. |
| `protocols` | Pure-Rust streaming clients and format parsers (SMB 2/3, HTTP(S), FTP, SFTP, NFS, WebDAV, DLNA/UPnP, HLS, DASH, chunking, discovery, download, folder_scan, prefetch; zero native C TLS/SSH dependencies). | **Host Testable:** Executes under `cargo test` and automated Docker integration tests. |
| `bridge` | C-ABI `extern "C"` (`cdylib` / `staticlib`) consumed by C++ (`vr_player_jni_vulkan.cpp` by default, `vr_player_app.cpp` in the GLES fallback). | **NDK Only:** Links into the native shared library for Android. |
| `bridge-host-tests` (with `core-stub`) | Tests of the `bridge` C ABI, which compile the real bridge sources over a fake `core`. | **Host Testable:** Executes under `cargo test`. |

### Synchronization of the `ScreenMode` Enum
Stereoscopic/projection mode representation (2D, Side-by-Side, Over-Under, 180°, 360°, Cubemap, EAC, etc.) is a numeric enum that **must remain strictly synchronized across 4 locations**:
1. `SCREEN_MODE` comments and `SCREEN_MODE_COUNT` in `rust/bridge/src/lib.rs`.
2. `enum class ScreenMode` in `native/include/screen_mode.h`.
3. The catalog in `ScreenFormatCatalog.kt`.
4. `Format3D::to_screen_mode_index` in `rust/media-logic/src/format3d.rs`.

The host test `format3d::tests::screen_mode_encoding_matches_cpp_kotlin_and_bridge` (runs in CI) fails when the indices or the mode count diverge; it does not check the meaning of each index.

---

## 4. Build & Development Commands

### One-Time Setup After Cloning
Downloads `ffmpeg-android-maker` and prepares the Meta OpenXR SDK dependencies:
```bash
./scripts/setup-deps.sh
```

### Rust Cross-Compilation Modes (Docker vs. Host Machine)

The Gradle build automatically handles Rust & FFmpeg cross-compilation via the `buildRust` task (`scripts/build-rust.sh`). By default (`RUST_BUILD_MODE=auto`), it automatically selects the build method:

1. **Docker Mode (Default when host tools are absent):**
   - **Prerequisites:** Docker (or Podman) running on host.
   - **No host setup required:** You do NOT need Rust, `cargo`, `cargo-ndk`, or `ffmpeg-android-maker` installed on your host system.
   - When building in Android Studio or running `./gradlew assembleDebug`, Gradle transparently runs the compilation inside the `tucavr-builder` Docker container.

2. **Host Machine Mode (Direct host compilation):**
   - **Prerequisites:** To compile natively on your host machine without Docker, install:
     - **Rust & Target:** `rustup target add aarch64-linux-android`
     - **Cargo NDK:** `cargo install cargo-ndk`
     - **Android NDK:** NDK 26.3 (`26.3.11579264`)
     - **FFmpeg Libraries:** Run `./scripts/setup-deps.sh` and build FFmpeg in `ffmpeg-android-maker`:
       ```bash
       cd ffmpeg-android-maker && ./ffmpeg-android-maker.sh --target-abis=arm64-v8a --android-api-level=26
       ```
   - Once installed, `scripts/build-rust.sh` automatically detects the host toolchain and builds directly on your host machine.

3. **Explicitly Forcing Build Modes:**
   Set `rustBuildMode` in `gradle.properties`, the env var `RUST_BUILD_MODE`, or a CLI parameter:
   ```bash
   ./gradlew assembleDebug -PrustBuildMode=docker # Force Docker
   ./gradlew assembleDebug -PrustBuildMode=host   # Force Host machine
   ./gradlew assembleDebug -PrustBuildMode=skip   # Skip (use existing prebuilt .so binaries)
   ```

### Full Unified Build & Deploy
Runs Gradle assemble, whose `buildRust` task (`scripts/build-rust.sh`) cross-compiles Rust (`cargo ndk` via Docker or Host) and places the `.so` artifacts in `app/src/main/jniLibs/arm64-v8a`:
```bash
./scripts/build.sh
# or
make build
make deploy      # Builds and runs adb install on connected Quest 3
```

### Rust Workspace Only (Host Machine)
When developing/testing Rust natively on host:
```bash
cd rust && cargo ndk -t aarch64-linux-android -P 26 -o ../app/src/main/jniLibs build --release
```

### Android / Gradle Only
```bash
./gradlew assembleDebug
adb install -r app/build/outputs/apk/debug/app-debug.apk
```

### Switching the Graphics Backend
Vulkan is the default backend. To build with the legacy OpenGL ES backend:
```bash
./gradlew assembleDebug -PvrplayerGraphicsApi=GLES
```

---

## 5. Testing Strategy

### 1. Fast Host Unit Tests (No Headset Required)
Because `rust/core`, `rust/audio`, and `rust/bridge` require the NDK, only `protocols` and `media-logic` run with standard `cargo test`; `bridge-host-tests` runs the bridge sources over a fake `core`. Pure Kotlin logic runs on the JVM via Gradle:

```bash
# Rust unit tests (host-testable crates, plus the bridge's C ABI over a fake `core`)
cd rust && cargo test -p protocols -p media-logic -p bridge-host-tests

# Rust linter (enforced in CI with -D warnings)
cd rust && cargo clippy -p protocols -p media-logic -p bridge-host-tests --all-targets --all-features -- -D warnings

# Run a specific Rust test
cd rust && cargo test -p media-logic sync::tests::test_name

# Kotlin JVM unit tests (pure logic only; see app/src/test for the current classes)
./gradlew testDebugUnitTest

# Run a specific Kotlin test class
./gradlew testDebugUnitTest --tests "com.tucavr.filebrowser.MediaSorterTest"

# Kotlin linter and Android static analysis
./gradlew ktlintCheck
./gradlew :app:lintDebug

# C++ code formatting and shader validation
clang-format --dry-run -Werror native/tests/*.cpp native/include/vk_math.h native/include/screen_mode.h native/include/polar_mode.h native/include/subtitle_layout.h native/include/hand_tracking.h native/include/environment_config.h native/include/environment_lighting.h native/include/environment_validator.h native/include/browser_pose.h native/include/panel_pick.h native/include/panel_visibility.h native/include/controls_pose.h native/include/cylinder_hit.h native/include/astc_transcode.h native/include/frame_time_histogram.h native/include/vulkan_msaa.h native/include/screen_layout.h native/include/bed_mode.h native/include/dominant_hand.h native/include/controls_autohide.h native/include/color_grading.h native/include/video_layer.h native/include/ycbcr_format.h
./scripts/check-shaders.sh

# C++ host unit tests (native math, input FSM, screen mode, subtitle layout, hand tracking, environment config, browser pose, panel pick)
# Requires g++ and libopenxr-dev (or run via ./scripts/test-native-host.sh)
./scripts/test-native-host.sh

# Brand asset tests (system splash, intro Lottie, launcher icon); the first run builds
# build/brand-venv from design/logo/requirements.txt, so it needs network access once
./scripts/test-brand-transition.sh --skip-gradle

# Run all host test suites (Rust + C++ host + Kotlin JVM + brand assets; no lint)
make test
```

### 2. Network Protocol Integration Tests (Docker)
Automated integration tests against real SMB, HTTP, HTTPS, FTP, SFTP and WebDAV containers, plus generated DASH fixtures:
```bash
./scripts/test-network-protocols.sh          # Spins up docker/network-tests/, runs tests, tears down
./scripts/test-network-protocols.sh --keep   # Leaves containers running for debugging
```
> [!NOTE]
> Review `docker/network-tests/README.md` for protocol caveats (FTP passive mode addressing, SFTP chroot ownership, TLS cert `basicConstraints`, Samba `-s` argument ordering) before modifying `docker-compose.yml`.

### 3. Real Device Validation (Meta Quest 3)
Features requiring true OpenXR swapchains, 6DoF controller tracking, haptics, and `MediaCodec` hardware decoding must be tested on the physical device:
- `scripts/soak-test.sh`: Long-duration stability tests (results in `soak-test-results/`).
- `scripts/test-4k-memory.sh` / `scripts/generate-4k-test-clip.sh`: Memory leak and 4K playback validation.
- `scripts/test-3d-playback.sh`: Stereoscopic 3D projection validation.
- See `docs/DEBUGGING.md` for runtime debugging tools (in-scene debug HUD, forcing 3D modes via `adb`, and transition logging).

---

## 6. Coding Conventions & Best Practices

- **Language:** Documentation (`docs/`), scripts, PRs, and commit messages must be in **English** (Conventional Commits), and so must new and edited source code comments (older source files still contain Portuguese comments while the migration continues). Exceptions: `README.pt-BR.md` and the localized UI strings.
- **Internationalization (i18n):** User-facing strings must be declared in `app/src/main/res/values/strings.xml` (English default), `values-pt-rBR/strings.xml` (Portuguese), and `values-es/strings.xml` (Spanish). Always use positional placeholders (`%1$s`, `%1$d`) via `getString(R.string.xxx, arg1)` — never Kotlin string concatenation. Parity is enforced by `I18nParityTest`.
- **Thread Management:** Calls originating from the C++ OpenXR render thread dispatched into Kotlin/Android via JNI must be executed on the UI thread using `runOnUiThread`.
- **Decoder Control (Rust):** Playback state changes (`is_playing`) must suspend the thread (`sleep` / condition variables) rather than killing and re-spawning ffmpeg demux loops.
- **Credential Security:** Network credentials must use `SmbCredentialStore`, `FtpCredentialStore`, and `SftpCredentialStore` backed by `EncryptedSharedPreferences`. Never write plaintext passwords to disk or logs.

---

## 7. Continuous Integration (CI)

The GitHub Actions workflow (`.github/workflows/main.yml`) runs parallel quality jobs on PRs and pushes. On pull requests a `changes` job path-filters them; pushes and manual runs run everything:
1. `security-and-workflows`: `actionlint` (workflow syntax), `cargo-deny` (`check licenses bans sources`), `gitleaks` (secret scan, non-blocking).
2. `rust-checks`: `cargo fmt --check`, `cargo clippy -p protocols -p media-logic -p bridge-host-tests --all-targets --all-features -- -D warnings`, `cargo test -p protocols -p media-logic -p bridge-host-tests`.
3. `cpp-checks`: `clang-format --dry-run -Werror`, `./scripts/check-shaders.sh`, `ENABLE_ASAN=1 ./scripts/test-native-host.sh`.
4. `android-checks`: `./gradlew ktlintCheck`, `./gradlew :app:lintDebug`, `./gradlew testDebugUnitTest` (includes `UiSourceGuardsTest`, `ThemeContrastTest` and `I18nParityTest`).
5. `markdown-checks`: `markdownlint-cli2`.
6. `brand-checks`: `./scripts/test-brand-transition.sh --skip-gradle` (regenerates the brand assets from `design/logo/` and checks the splash, intro and launcher icon; its Gradle-backed tests are skipped because `android-checks` already covers them).
7. `ci-gate`: the single required check; fails if any job failed, treats path-filter skips as success.

A gated job, `build-apk`, runs only on `BGLuis/tucaVR` (or the legacy `BGLuis/vr-multmidia` name), when the APK path filter matches and the first four checks above did not fail. It runs the full native C++ + Rust + Gradle build and uploads the Quest 3 APK. `release.yml` reuses that APK for the exact commit and falls back to a full build when no matching CI run is found.

---

## 8. Documentation Index (`docs/`)

- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md): Canonical technical system architecture, tri-layer topology, Vulkan/GLES pipelines, and sequence diagrams.
- [`docs/REQUIREMENTS.md`](docs/REQUIREMENTS.md): Core business requirements, architecture decisions (ADR-001 through ADR-006).
- [`docs/TESTING-PLAN.md`](docs/TESTING-PLAN.md): Detailed testing isolation rationale and hardware test inventory.
- [`docs/VULKAN-MIGRATION-PLAN.md`](docs/VULKAN-MIGRATION-PLAN.md): Architecture, migration stages, and Vulkan rendering pipeline.
- [`docs/DEBUGGING.md`](docs/DEBUGGING.md): On-device debugging guide, HUD overlay, and ADB trigger commands.
- [`docs/i18n.md`](docs/i18n.md): Localization conventions, plurals, and string resource guidelines.
- [`docs/NETWORK-IO-PERFORMANCE.md`](docs/NETWORK-IO-PERFORMANCE.md): Network buffer analysis and prefetching behavior.
- [`docs/phases/`](docs/phases/): Task tracking by project phase (`PHASE-0.1-MVP.md` through `PHASE-1.0-RELEASE.md`).
