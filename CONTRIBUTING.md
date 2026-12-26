# Contributing to tucaVR

Thanks for taking the time to contribute! tucaVR is a three-language project (Kotlin + C++ + Rust) targeting a physical VR headset, which makes it a little unusual to work on. This guide covers what you need to know before opening your first pull request.

By participating, you agree to follow the [Code of Conduct](CODE_OF_CONDUCT.md).

> [!IMPORTANT]
> **Always branch from `develop` and target `develop` in your pull request — never `main`.**
> `main` is the release branch (and the default branch on GitHub, so a fresh fork checks out `main` by default). Before making any changes — whether manually or with an AI coding assistant — switch to `develop` first (`git checkout develop && git checkout -b feat/your-change`). Pull requests targeting `main` are reserved for releases and hotfixes and fail CI unless `version.properties` is bumped.

---

## Table of contents

- [Ways to contribute](#ways-to-contribute)
- [Setting up your environment](#setting-up-your-environment)
- [Knowing which layer you are in](#knowing-which-layer-you-are-in)
- [Coding style](#coding-style)
- [Cross-cutting rules that are easy to get wrong](#cross-cutting-rules-that-are-easy-to-get-wrong)
- [Testing your changes](#testing-your-changes)
- [Commits and branches](#commits-and-branches)
- [Opening a pull request](#opening-a-pull-request)
- [Reporting bugs and requesting features](#reporting-bugs-and-requesting-features)
- [Security issues](#security-issues)

---

## Ways to contribute

You do **not** need a Meta Quest 3 to contribute. Plenty of the project is testable on a plain laptop:

| No headset required | Headset required |
|---------------------|------------------|
| `rust/protocols` — SMB, NFS, FTP, SFTP, WebDAV, DLNA, HTTP(S), HLS, DASH clients | OpenXR rendering and the Vulkan/GLES render loop |
| `rust/media-logic` — A/V sync, resample math, playback clamps | Controller input and haptics |
| Kotlin pure logic (`app/src/test`) — sorting, navigation, formatting | Hardware `MediaCodec` decode |
| Docs, i18n strings, CI workflows | Anything about comfort, framerate or visual quality |

If you have a headset, reports that include `adb logcat` output and the exact media file characteristics (container, codec, resolution, 3D layout, source protocol) are especially valuable.

## Setting up your environment

Follow the [Requirements and Installation sections of the README](README.md#-getting-started). In short:

```sh
git clone https://github.com/BGLuis/tucaVR.git
cd tucaVR
git checkout develop
./scripts/setup-deps.sh     # clones ffmpeg-android-maker and downloads the Meta SDK
```

If you cloned your own **fork**, make sure your local `develop` branch is up to date with `upstream/develop` before creating a feature branch:

```sh
git remote add upstream https://github.com/BGLuis/tucaVR.git
git fetch upstream
git checkout -b feat/your-change upstream/develop
```

Two things commonly trip people up on the first build:

1. **The Meta OpenXR SDK is not in the repository.** `./scripts/setup-deps.sh` downloads the latest public GitHub release into `sdk/meta-openxr-sdk/`. Without it, the native C++ layer will not compile.
2. **Rust & FFmpeg cross-compilation supports Docker or Host mode.** By default (`RUST_BUILD_MODE=auto`), Gradle automatically uses **Docker Mode** (`make docker-build` or `./gradlew assembleDebug -PrustBuildMode=docker`) when the host Rust/NDK toolchain is not installed, compiling FFmpeg and Rust inside a container with zero host setup. If you prefer **Host Mode** (native cross-compilation without Docker), you must cross-compile FFmpeg once (see step 4 in the README) before the Rust build can link against it.

If you only intend to touch `protocols` or `media-logic`, you can skip both: those crates build and test with plain `cargo test` on any host.

## Knowing which layer you are in

```text
Kotlin (app/) <-JNI-> C++ (native/) <-C ABI-> Rust (rust/bridge -> core/protocols/audio/media-logic)
```

- **Kotlin** (`app/src/main/java/com/tucavr/`) — the Android shell and the UI. The UI is drawn inside `android.app.Presentation`s on `VirtualDisplay`s, and the native layer projects it onto 3D quads: plain Android `View`s for the main panels, and Jetpack Compose + Android System WebView for the in-app web browser panel. It is **not** XML layouts as a screen hierarchy. Also owns credential storage, Room-backed history and i18n.
- **C++** (`native/src/`) — OpenXR session, swapchains and the render loop. Vulkan is the default backend (independent of OVRFW); the frozen OpenGL ES fallback path built on Meta's `SampleXrFramework` (OVRFW) is kept available (`-PvrplayerGraphicsApi=GLES`).
- **Rust** (`rust/`) — demuxing (`ffmpeg-next`), hardware decode (`ndk::MediaCodec`), audio (Oboe) and every network protocol client.

**The one rule that is non-negotiable:** Kotlin never calls Rust directly. Kotlin talks to C++ over JNI, and C++ is the only caller of the `bridge` crate's flat `extern "C"` API. Do not introduce a Kotlin → Rust UniFFI path — that was considered and deliberately rejected (ADR-002 in `docs/REQUIREMENTS.md`), because there is no call path where Kotlin needs to reach Rust without going through the per-frame render loop in C++.

### The Rust workspace

| Crate | What it is | Builds on a normal host? |
|-------|------------|--------------------------|
| `core` | Demuxer, MediaCodec decoder, playback/sync state | ❌ needs the NDK toolchain |
| `audio` | Oboe audio output | ❌ needs the NDK toolchain |
| `bridge` | The `cdylib`/`staticlib` that C++ links against | ❌ needs the NDK toolchain |
| `protocols` | SMB2/3, NFS, FTP, SFTP, WebDAV, DLNA/UPnP, HTTP(S), HLS, DASH, discovery, download, chunking, prefetch — all pure Rust | ✅ |
| `media-logic` | Pure logic, zero Android dependencies, by design | ✅ |
| `bridge-host-tests` (with `core-stub`) | Tests of the `bridge` C ABI, compiled for the host over a fake `core` | ✅ |

`media-logic` exists specifically so that sync, resample and playback-parameter logic can run under plain `cargo test`. **Before adding logic of that kind to `core`, check whether it belongs in `media-logic` instead** — `core` usually delegates rather than reimplementing. See `docs/TESTING-PLAN.md` section 2.

## Coding style

- **Rust** — `cargo fmt`, and `cargo clippy -p protocols -p media-logic -p bridge-host-tests --all-targets --all-features -- -D warnings` must pass. CI enforces the clippy gate.
- **Kotlin** — `./gradlew ktlintCheck` must pass; CI blocks on it. Pre-existing violations are frozen in `app/config/ktlint/baseline.xml`.
- **C++** — C++20, matching the surrounding file. In the frozen GLES fallback, respect the OVRFW shader conventions (the framework injects `FragmentHeader`/`VertexHeader`); in the default Vulkan backend, shaders are written in standard GLSL and compiled to SPIR-V via `glslc`.
- **Language is English.** Documentation (`docs/`), issues, PRs, commit messages and scripts are written in English, and so are new and edited source code comments (older Kotlin/C++/Rust files still contain Portuguese comments and log strings while the migration to English continues). The only exceptions are `README.pt-BR.md` (a translation of `README.md`, which is canonical) and the user-facing strings externalized in `app/src/main/res/values-*/` for the multilingual UI.
- Prefer explaining *why* in a comment over restating *what* the code does. The existing comments tend to record the reasoning behind a version pin or a workaround; that style has been genuinely useful here.

## Cross-cutting rules that are easy to get wrong

**Screen/stereo mode enum.** The numeric encoding for 2D/SBS/OU/360/180/Cubemap/EAC variants must stay in sync across **four** places:

1. the `SCREEN_MODE` comments and `SCREEN_MODE_COUNT` in `rust/bridge/src/lib.rs`
2. `enum class ScreenMode` in `native/include/screen_mode.h`
3. the catalog in `ScreenFormatCatalog.kt`
4. `Format3D::to_screen_mode_index` in `rust/media-logic/src/format3d.rs`

Changing one without the others will not cause a compile error — the host test `format3d::tests::screen_mode_encoding_matches_cpp_kotlin_and_bridge` catches index/count mismatches in CI, but it cannot verify the semantic meaning of each index, so keep names aligned carefully.

**i18n.** UI strings live in `app/src/main/res/values/strings.xml` (English, default), `app/src/main/res/values-pt-rBR/strings.xml` (Portuguese), and `app/src/main/res/values-es/strings.xml` (Spanish), mirroring the key order exactly so they diff side by side. Key and placeholder parity across all supported locales is enforced by `app/src/test/java/com/tucavr/I18nParityTest.kt` (`./gradlew testDebugUnitTest`). Interpolated strings use positional placeholders (`%1$s`, `%1$d`) through `getString(R.string.xxx, arg1, …)` — **never** Kotlin string concatenation, so that argument order can change per locale. See the translator guide in [docs/CONTRIBUTING_I18N.md](docs/CONTRIBUTING_I18N.md) and the architectural document [docs/i18n.md](docs/i18n.md) for details.

**Credentials.** Server passwords go through `EncryptedSharedPreferences` (see `app/src/main/java/com/tucavr/network/`). Never store or log a credential in plain text, and make sure URIs are redacted before they reach a log line.

**Docs move with the code.** A PR that adds a feature or fixes a defect updates, in the same PR, the task or Definition of Done item it affects in `docs/phases/`, and `docs/ARCHITECTURE.md` when it changes a flow described there. A result measured on a headset goes to `docs/HARDWARE-VALIDATION-CHECKLIST.md` with its date, build commit and firmware, and says whether anyone was wearing the headset.

## Testing your changes

```sh
# Rust — host-testable crates, plus the bridge's C ABI over a fake `core`
cd rust && cargo test -p protocols -p media-logic -p bridge-host-tests
cd rust && cargo clippy -p protocols -p media-logic -p bridge-host-tests --all-targets --all-features -- -D warnings

# A single Rust test
cd rust && cargo test -p media-logic sync::tests::some_test_name

# Kotlin JVM unit tests
./gradlew testDebugUnitTest
./gradlew testDebugUnitTest --tests "com.tucavr.filebrowser.MediaSorterTest"

# Kotlin lint and Android static analysis
./gradlew ktlintCheck
./gradlew :app:lintDebug

# C++ host unit tests (native math, input FSM, screen mode, subtitle layout, hand tracking, environment config, browser pose, panel pick)
# Requires g++ and libopenxr-dev (installed via apt-get install libopenxr-dev)
./scripts/test-native-host.sh

# C++ formatting (on your edited C++ files, or the header list in .github/workflows/main.yml), Vulkan shaders, and Android NDK syntax check
clang-format --dry-run -Werror native/tests/*.cpp <edited-headers>
./scripts/check-shaders.sh
./scripts/check-native-android.sh

# Brand asset verification (splash, Lottie intro, launcher icon)
./scripts/test-brand-transition.sh --skip-gradle

# Markdown lint (required when editing *.md files)
npx --yes markdownlint-cli2@0.18.1

# Run all host test suites at once (Rust + C++ host + Kotlin JVM + brand assets; no lint)
make test
```

**Network protocol integration tests** run against real SMB/HTTP/HTTPS/FTP/SFTP/WebDAV servers in Docker, plus generated DASH fixtures. They are `#[ignore]`d by default and need docker, the compose plugin, curl, sha256sum and ffmpeg:

```sh
./scripts/test-network-protocols.sh          # up, run, tear down
./scripts/test-network-protocols.sh --keep   # leave containers up for debugging
```

Read `docker/network-tests/README.md` before touching `docker-compose.yml` — it documents the per-protocol gotchas (FTP passive-mode addressing, SFTP chroot ownership rules, TLS certificate `basicConstraints`, samba `-s` field ordering) that will otherwise cost you an afternoon.

**Be honest about what you verified.** Anything involving actual OpenXR rendering, controller haptics or hardware `MediaCodec` decode has no automated coverage. If you did not run it on a physical Quest 3, say so explicitly in the PR rather than implying it was validated. `docs/DEBUGGING.md` covers the on-device debug HUD, forcing a `ScreenMode` over adb without having a file in that format, transition logging and the optional Vulkan validation layers — all debug-build-only.

There are also longer-running scripts for stability and memory work: `scripts/soak-test.sh`, `scripts/test-4k-memory.sh` and `scripts/generate-4k-test-clip.sh`.

## Commits and branches

- **`main` is the release branch; `develop` is the integration branch.**
- **Always branch off `develop` and open pull requests against `develop`**, never `main`. Because `main` is GitHub's default branch, newly created forks start on `main` — switch to `develop` before making changes (and instruct any AI coding assistant you use to work from `develop`).
- If you already committed on top of `main` by mistake, replay your commits onto `develop` before opening a PR:

  ```sh
  git fetch upstream
  git rebase --onto upstream/develop upstream/main
  ```

- PRs targeting `main` are reserved for releases and urgent hotfixes and are enforced by `scripts/check-version.sh` to bump `version.properties`.
- Name branches by intent: `feat/spatial-audio`, `fix/smb-reconnect`, `docs/readme`.
- Write commit messages in the [Conventional Commits](https://www.conventionalcommits.org/) style where it fits — `feat(player): …`, `fix(build): …`, `docs: …`. Scope names generally track the layer or module you touched.
- Keep unrelated changes out of the same commit. A build fix and a feature are two commits.

## Opening a pull request

1. Make sure the checks above pass locally.
2. **Set the PR base branch to `develop`** (not `main`), unless you are preparing a release or hotfix that must go straight to `main`.
3. Fill in the [pull request template](.github/PULL_REQUEST_TEMPLATE.md) — in particular the "How has this been tested?" section, including whether you tested on a real headset.
4. For anything visual, attach a screenshot or a short clip captured from the Quest. Describing a rendering change in prose rarely survives review.
5. CI (`.github/workflows/main.yml`) runs parallel jobs, and on pull requests a path filter (`changes`) skips the ones your diff cannot affect:
   - `security-and-workflows`: `scripts/check-version.sh`, `actionlint`, `cargo-deny` (`advisories licenses bans sources`), and `gitleaks` (both `cargo-deny` and `gitleaks` block the build; test-fixture secrets are allowlisted in `.gitleaks.toml`).
   - `rust-checks`: `cargo fmt --check`, `cargo clippy --locked ... -D warnings`, and `cargo llvm-cov` on `protocols` and `media-logic` (enforcing a **78%** minimum line coverage threshold), then `cargo test --locked -p bridge-host-tests`.
   - `cpp-checks`: `clang-format --dry-run -Werror`, `./scripts/check-shaders.sh`, `./scripts/check-native-android.sh` (NDK `-fsyntax-only`), and `ENABLE_ASAN=1 ./scripts/test-native-host.sh`.
   - `android-checks`: `ktlintCheck`, `:app:lintDebug`, and `testDebugUnitTest` (includes `UiSourceGuardsTest`, `ThemeContrastTest`, `I18nParityTest`, `ManifestGuardTest`, and `PresentationLocaleGuardsTest`).
   - `markdown-checks`: `markdownlint-cli2`.
   - `brand-checks`: `./scripts/test-brand-transition.sh --skip-gradle`.
   - `ci-gate`: the single required check that aggregates all jobs above.
   - `build-apk`: runs on pushes to `main`/`develop` and manual `workflow_dispatch` (skipped on pull requests to save runner minutes).

Small, focused pull requests get reviewed much faster than large ones. If you are planning something substantial — a new protocol, a rendering change, a new phase task — open an issue first so the approach can be discussed before you invest the time.

## Reporting bugs and requesting features

Use the issue templates:

- [🐛 Bug report](.github/ISSUE_TEMPLATE/bug_report.yml) — include the commit or version, the headset model, the graphics API in use, reproduction steps and `adb logcat` output.
- [✨ Feature request](.github/ISSUE_TEMPLATE/feature_request.yml) — describe the problem first, then the proposed solution, keeping VR interaction in mind (controllers, immersion, 3D panels).
- [❓ Question / Setup Help](.github/ISSUE_TEMPLATE/question.yml) — for setup help, build issues, or general questions about how tucaVR works.

Before filing, it is worth checking `docs/REQUIREMENTS.md` and `docs/phases/` — many features are already specified with a task ID and a target phase, so your request may be a matter of prioritization rather than a new idea.

## Security issues

Please do **not** open a public issue for a security vulnerability — especially anything touching credential storage or the network protocol clients. Follow [`SECURITY.md`](SECURITY.md) to report it privately, and allow reasonable time for a fix before disclosing.

---

Happy hacking! 🥽
