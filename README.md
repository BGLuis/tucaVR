<p align="center">
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/header/graph.svg?title=tucaVR&subtitle=Immersive+2D%2F3D+VR+video+player+for+Meta+Quest+3&align=left&logo=https%3A%2F%2Fraw.githubusercontent.com%2FBGLuis%2FtucaVR%2Fmain%2Fdesign%2Flogo%2Fsimbolo.svg&mode=dark" /><img alt="tucaVR" src="https://shieldcn.dev/header/graph.svg?title=tucaVR&subtitle=Immersive+2D%2F3D+VR+video+player+for+Meta+Quest+3&align=left&logo=https%3A%2F%2Fraw.githubusercontent.com%2FBGLuis%2FtucaVR%2Fmain%2Fdesign%2Flogo%2Fsimbolo.svg&mode=light" /></picture>
</p>

<p align="center"><b>English</b> · <a href="README.pt-BR.md">Português (BR)</a></p>

<p align="center">
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/stars/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=dark" /><img alt="GitHub Stars" src="https://shieldcn.dev/github/stars/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=light" /></picture>
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/forks/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=dark" /><img alt="GitHub Forks" src="https://shieldcn.dev/github/forks/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=light" /></picture>
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/watchers/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=dark" /><img alt="Watchers" src="https://shieldcn.dev/github/watchers/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=light" /></picture>
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/contributors/BGLuis/tucaVR.svg?theme=emerald&size=sm&mode=dark" /><img alt="Contributors" src="https://shieldcn.dev/github/contributors/BGLuis/tucaVR.svg?theme=emerald&size=sm&mode=light" /></picture>
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/license/BGLuis/tucaVR.svg?variant=ghost&size=sm&mode=dark" /><img alt="License" src="https://shieldcn.dev/github/license/BGLuis/tucaVR.svg?variant=ghost&size=sm&mode=light" /></picture>
</p>

<p align="center">
  <img alt="Kotlin" src="https://shieldcn.dev/badge/Kotlin-2.4.21-7F52FF.svg?logo=kotlin&variant=branded&size=sm" />
  <img alt="Rust" src="https://shieldcn.dev/badge/Rust-stable-000000.svg?logo=rust&variant=branded&size=sm" />
  <img alt="C++" src="https://shieldcn.dev/badge/C%2B%2B-20-00599C.svg?logo=cplusplus&variant=branded&size=sm" />
  <img alt="Vulkan" src="https://shieldcn.dev/badge/Vulkan-default-AC162C.svg?logo=vulkan&variant=branded&size=sm" />
  <img alt="OpenXR" src="https://shieldcn.dev/badge/OpenXR-1.1.65-000000.svg?logo=khronosgroup&variant=branded&size=sm" />
  <img alt="Android" src="https://shieldcn.dev/badge/Android-SDK%2037-3DDC84.svg?logo=android&variant=branded&size=sm" />
</p>

# 📖 About

**tucaVR** (from _Tamarutaca_, shortened to _tuca_) is an open source immersive media player for the **Meta Quest 3 / Quest 3s**. It runs as a **100% VR application** — a `NativeActivity` with `com.oculus.vr.mode = vr_only`, no classic flat Android UI — so the file browser, network screens, web browser and playback controls are all rendered as interactive panels floating in 3D space.

The project is built on three languages, each doing what it is best at (see [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) for full pipeline details):

```mermaid
graph LR
    K["<b>Kotlin</b><br/>app shell, UI panels,<br/>credentials, history, i18n"]
    C["<b>C++</b><br/>OpenXR session, Vulkan/GLES<br/>render loop, controller input"]
    R["<b>Rust</b><br/>demux, HW decode, audio,<br/>network protocols"]

    K -- "JNI" --> C
    C -- "C ABI" --> R
```

- **Kotlin** (`app/`) — Android shell and UI: pure Android `View`s inside `android.app.Presentation`s on `VirtualDisplay`s for the main panels (plus a 60 fps Lottie brand intro), and Jetpack Compose + Android System WebView for the in-app web browser panel. Also handles encrypted credential storage, Room-backed playback history/playlists/downloads/bookmarks, and localization.
- **C++** (`native/`, C++20) — OpenXR session, swapchains and the render loop. Vulkan is the default backend (independent of OVRFW), with an OpenGL ES path kept as a frozen fallback built on Meta's `SampleXrFramework` (OVRFW). Decoded frames arrive as `AHardwareBuffer`s and are bound zero-copy as external textures or direct OpenXR composition layers.
- **Rust** (`rust/`) — cross-compiled to `aarch64-linux-android`. Demuxing with `ffmpeg-next`, hardware decoding through `ndk::MediaCodec` with adaptive fallback, audio output via Oboe, and every network protocol client written in pure Rust (no native TLS/SSH libraries, keeping cross-compilation clean).

Kotlin never calls Rust directly: it talks to C++ over JNI, and C++ is the only consumer of the Rust `bridge` crate's flat `extern "C"` API.

### What it plays

| Area          | Support                                                                                                                                                     |
| ------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **Video**     | H.264, H.265/HEVC and AV1 with hardware decode (`MediaCodec`), adaptive decoder fallback and visible crop-rect sampling; containers handled by FFmpeg       |
| **3D / VR**   | 17 screen modes: Flat 2D, Side-by-Side & Over/Under (half & full), 360° & 180° mono/stereo, Cubemap (3×2 & 6×1), EAC (3×2) and Fisheye 190° — auto-detected |
| **Photos**    | Flat, 360° and 3D stereoscopic photos presented via direct OpenXR layers with EXIF orientation and XMP GPano detection                                      |
| **Audio**     | Oboe output with A/V sync, spatial audio (world-locked or screen-locked), per-track selection and playback speed control                                    |
| **Subtitles** | Embedded and external subtitles (ASS/SSA/SRT/VTT) with automatic charset detection (`chardetng`)                                                            |
| **Streaming** | HTTP(S) direct URLs, HLS (including AES-128 encrypted segments) and DASH                                                                                    |
| **Rendering** | Vulkan by default (direct OpenXR video & photo layers, LUT color grading, HDR, upscaling, foveated rendering, chroma key & passthrough); GLES fallback      |

### Where it plays from

| Protocol         | Notes                                                          |
| ---------------- | -------------------------------------------------------------- |
| **SMB / CIFS**   | Pure-Rust SMB2/3 client with auto-reconnect for flaky Wi-Fi    |
| **NFS**          | Browse and play from NFS exports                               |
| **FTP**          | Pure-Rust blocking client                                      |
| **SFTP**         | Over SSH via `russh` — no `libssh2`/OpenSSL dependency         |
| **WebDAV**       | Over HTTP(S) with RFC 4918 PROPFIND XML directory parsing      |
| **DLNA / UPnP**  | Device description + DIDL-Lite browsing                        |
| **HTTP / HTTPS** | Direct URLs, with `rustls` for TLS                             |
| **Discovery**    | Automatic mDNS / DNS-SD server discovery on the local network  |
| **Local files**  | On-device storage browsing with thumbnails and folder previews |

Remote reads go through a prefetching, chunked reader that issues concurrent range requests over a single session, so seeking on a NAS share does not stall the render loop.

### Quality of life

- **In-app VR web browser** (Jetpack Compose + Android System WebView) rendered on its own floating panel, with in-page media detection and playback controls, **Open in Player** with stream quality ranking, **Open in Meta Browser** (for full immersive WebXR and Widevine L1), bookmarks, configurable search engine, and isolated native Quest keyboard input.
- **VR comfort & environments**: hand tracking, dominant-hand selection, bed mode, selectable and custom 3D environments, passthrough with chroma key / packed-alpha support, and configurable screen distance/FOV/glow.
- **Library & reliability**: playback history with "continue watching" and resume prompts, playlists, background downloads, generated thumbnails for local and network files, encrypted credential storage (`EncryptedSharedPreferences`), saved servers, sorting/filtering, thermal monitoring, and a fully localized UI (English, Portuguese-BR, and Spanish; see [`docs/i18n.md`](docs/i18n.md) for translation guidelines).

# 📋 Motivation

The project was born so I could reach my own files on my own NAS, over any network protocol, without having to pay 20 dollars for it — and as a hands-on performance experiment in Rust.

# 💻 Getting Started

### Requirements

**Hardware**

- A **Meta Quest 3** or **Quest 3s** headset with developer mode enabled ([how to enable it](https://developers.meta.com/horizon/documentation/native/android/mobile-device-setup/)). The app targets `arm64-v8a` only and requires 6DoF head tracking.

**Toolchain**

| Tool                                                                                        | Version                                                                            | Download                    |
| ------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------- | --------------------------- |
| [Git](https://git-scm.com/downloads)                                                        | any                                                                                | git-scm.com                 |
| [JDK (Temurin)](https://adoptium.net/temurin/releases/?version=17)                          | **17**                                                                             | adoptium.net                |
| [Android SDK Platform](https://developer.android.com/studio)                                | **API 37** (`compileSdk 37`, `targetSdk 34`, `minSdk 26`)                          | developer.android.com       |
| [Android NDK](https://developer.android.com/ndk/downloads)                                  | **26.3.11579264**                                                                  | developer.android.com       |
| [CMake](https://cmake.org/download/)                                                        | **3.22.1**                                                                         | cmake.org                   |
| [Rust (rustup)](https://rustup.rs/)                                                         | stable _(local build only — optional in Docker mode)_                              | rustup.rs                   |
| [cargo-ndk](https://github.com/bbqsrc/cargo-ndk)                                            | latest _(local build only — optional in Docker mode)_                              | github.com/bbqsrc/cargo-ndk |
| [Android Platform Tools (adb)](https://developer.android.com/tools/releases/platform-tools) | latest                                                                             | developer.android.com       |
| [Docker + Compose](https://docs.docker.com/get-docker/)                                     | _Docker build option_ (Rust/FFmpeg container) & network protocol integration tests | docs.docker.com             |

> **Gradle is not in that list on purpose** — the repository ships the Gradle Wrapper (`9.9.3`, AGP `9.5.3`), so `./gradlew` bootstraps it for you.

**Meta OpenXR SDK**

`./scripts/setup-deps.sh` downloads the latest public [Meta OpenXR SDK GitHub release](https://github.com/meta-quest/Meta-OpenXR-SDK/releases) into `sdk/meta-openxr-sdk/` if it is not already present. That folder is gitignored, so each machine needs its own copy.

### Installation

1. Clone the repository:

```sh
git clone https://github.com/BGLuis/tucaVR.git
```

2. Enter the project directory:

```sh
cd tucaVR
```

3. Prepare the external dependencies (clones `ffmpeg-android-maker` and downloads the Meta SDK if missing):

```sh
./scripts/setup-deps.sh
```

4. Cross-compile FFmpeg for `arm64-v8a` (one time only, required only for local host Rust builds — Docker mode compiles FFmpeg inside its image):

```sh
cd ffmpeg-android-maker
export ANDROID_SDK_HOME=$ANDROID_HOME
export ANDROID_NDK_HOME=$ANDROID_HOME/ndk/26.3.11579264
./ffmpeg-android-maker.sh --target-abis=arm64-v8a --android-api-level=26
cd ..
```

#### Method A — unified build (recommended)

The unified script runs Gradle, whose `buildRust` task (`scripts/build-rust.sh`) cross-compiles Rust and copies the resulting `.so` files into `jniLibs` before the native C++ build and APK assembly:

```sh
./scripts/build.sh          # Rust + C++ + Gradle
# or, equivalently:
make build                  # same as scripts/build.sh
make docker-build           # full build inside a container (no host toolchain needed)
make deploy                 # build + adb install + launch on the connected headset
```

The APK lands in `app/build/outputs/apk/debug/app-debug.apk`.

#### Method B — step by step (manual)

APK assembly automatically runs the Gradle `buildRust` task (`scripts/build-rust.sh`), so Android Studio's **Build > Make Project** and `./gradlew assembleDebug` include current Rust, C++, and Kotlin changes.

The build system automatically selects between **Docker** and **Host Machine** for compiling Rust & FFmpeg:

- **Docker Mode (default when host Rust tools are absent):** no Rust, `cargo-ndk`, or `ffmpeg-android-maker` installation is needed on your host machine — only Docker (or Podman) is required.
- **Host Machine Mode:** to compile natively without Docker, install:
  1. Rust with `aarch64-linux-android` target (`rustup target add aarch64-linux-android`).
  2. `cargo-ndk` (`cargo install cargo-ndk`).
  3. Android NDK 26.3 (`26.3.11579264`).
  4. FFmpeg binaries in `ffmpeg-android-maker` (steps 3 and 4 above).
- **Overriding Build Mode:** pass `-PrustBuildMode=docker`, `-PrustBuildMode=host`, or `-PrustBuildMode=skip` on the command line or in `gradle.properties`, or export `RUST_BUILD_MODE`.

To build manually from a terminal:

```sh
./gradlew assembleDebug
```

Install it on the headset:

```sh
adb install -r app/build/outputs/apk/debug/app-debug.apk
```

> To build against the frozen OpenGL ES fallback backend instead of Vulkan:
>
> ```sh
> ./gradlew assembleDebug -PvrplayerGraphicsApi=GLES
> ```

#### Build environment variables

`scripts/build-rust.sh` sets these for you; you only need them when running the Rust build by hand:

| Variable                   | Purpose                                             | Default used by the script                                  |
| -------------------------- | --------------------------------------------------- | ----------------------------------------------------------- |
| `ANDROID_NDK_HOME`         | Path to NDK 26.3.11579264                           | `$ANDROID_HOME/ndk/26.3.11579264`                           |
| `ANDROID_NDK_ROOT`         | Same path — some tools read this one                | mirrors `ANDROID_NDK_HOME`                                  |
| `PKG_CONFIG_ALLOW_CROSS`   | Lets `pkg-config` resolve the cross-compiled FFmpeg | `1`                                                         |
| `PKG_CONFIG_PATH`          | Where the cross-compiled FFmpeg `.pc` files live    | `ffmpeg-android-maker/build/ffmpeg/arm64-v8a/lib/pkgconfig` |
| `BINDGEN_EXTRA_CLANG_ARGS` | Include paths and sysroot for the FFmpeg bindings   | NDK sysroot + FFmpeg headers                                |

# 🧪 Testing

`rust/core`, `rust/audio` and `rust/bridge` **do not compile on a normal host** — they pull in `ndk-sys`/`oboe-sys`, which expect the Android NDK toolchain. That is why pure logic (A/V sync, resample math, format detection, playback clamps) lives in the dependency-free `media-logic` crate, and pure-Rust protocol clients live in `protocols`. See [`docs/TESTING-PLAN.md`](docs/TESTING-PLAN.md) for the full testing strategy.

```sh
# Run all host test suites (Rust + C++ host + Kotlin JVM + brand assets)
make test

# Or run individual checks:
cd rust && cargo test -p protocols -p media-logic
cd rust && cargo clippy -p protocols -p media-logic --all-targets --all-features -- -D warnings
./scripts/test-native-host.sh
./scripts/test-brand-transition.sh --skip-gradle
./gradlew testDebugUnitTest ktlintCheck :app:lintDebug
```

Network protocol integration tests run against real SMB/HTTP/HTTPS/FTP/SFTP/WebDAV servers (plus generated DASH fixtures) in Docker — no headset required:

```sh
./scripts/test-network-protocols.sh          # spins containers up, runs, tears down
./scripts/test-network-protocols.sh --keep   # leaves them running for debugging
```

Anything that needs actual OpenXR rendering, controller haptics or hardware `MediaCodec` decode has **no automated coverage** and must be verified on a physical Quest 3. For the on-device debug HUD, forcing screen modes over `adb` and optional Vulkan validation layers, see [`docs/DEBUGGING.md`](docs/DEBUGGING.md).

# 🔒 Privacy

tucaVR has no analytics or tracking and sends nothing to the developer. See the [Privacy Policy](docs/PRIVACY.md) and our [Security Policy](SECURITY.md).

# 🤝 Contributors

Contributions are welcome — start with [`CONTRIBUTING.md`](CONTRIBUTING.md) and our [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md).

<a href="https://github.com/BGLuis/tucaVR/graphs/contributors">
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/contributors/BGLuis/tucaVR.svg?title=false&preset=transparent&border=false&mode=dark" /><img alt="Contributors" src="https://shieldcn.dev/contributors/BGLuis/tucaVR.svg?title=false&preset=transparent&border=false&mode=light" /></picture>
</a>

# 📄 License

Distributed under the [MIT License](LICENSE).
