# AGENTS.md

Instructions for AI coding assistants (Codex, Cursor, GitHub Copilot, OpenCode, Windsurf, etc.) working in the **tucaVR** repository.

## Git branching rule (read first)

- **`develop` is the integration branch; `main` is the release branch.**
- Because `main` is GitHub's default branch, freshly cloned forks check out `main` by default. **Never edit `main` directly or base feature/fix branches on `main`.**
- Before making any edits, check the active branch (`git branch --show-current`). If on `main`, switch to `develop` (or `upstream/develop`) and create a branch from `develop`:

  ```sh
  git fetch origin develop
  git checkout -b feat/your-change origin/develop
  ```

- Always open pull requests targeting **`develop`**, unless explicitly preparing a release/hotfix for `main` (which CI requires to bump `version.properties` via `scripts/check-version.sh`).

## Architecture and non-negotiable rules

- **Three-layer boundary (ADR-002):** `Kotlin (app/) <-JNI-> C++ (native/) <-C ABI-> Rust (rust/bridge)`. Kotlin **never** calls Rust directly (do not introduce UniFFI).
- **UI model:** 100% OpenXR `NativeActivity` (`vr_only`). Main panels use programmatic Android `View`s inside `android.app.Presentation` on `VirtualDisplay`; the in-app web browser panel uses Jetpack Compose + Android System WebView (not GeckoView).
- **Rust workspace (`rust/`):** `core`, `audio`, and `bridge` require the Android NDK toolchain and do not compile on a normal host. Put pure testable logic in `media-logic` and pure-Rust clients in `protocols`.
- **`ScreenMode` enum sync:** Keep indices and count synchronized across `rust/bridge/src/lib.rs`, `native/include/screen_mode.h`, `ScreenFormatCatalog.kt`, and `rust/media-logic/src/format3d.rs`.
- **i18n:** Keep `app/src/main/res/values/strings.xml`, `values-pt-rBR/strings.xml`, and `values-es/strings.xml` in exact key order with positional placeholders (`%1$s`, `%1$d`).
- **Credentials:** Store passwords only via `EncryptedSharedPreferences`; never write plaintext credentials to disk or logs.
- **Language:** Documentation (`docs/`), PRs, scripts, commits (Conventional Commits), and new/edited source comments must be in English.

## Verification commands (host, no Quest 3 required)

```sh
cd rust && cargo fmt --check
cd rust && cargo clippy --locked -p protocols -p media-logic -p bridge-host-tests --all-targets --all-features -- -D warnings
cd rust && cargo test -p protocols -p media-logic -p bridge-host-tests
./scripts/test-native-host.sh
./scripts/check-shaders.sh
./gradlew ktlintCheck :app:lintDebug testDebugUnitTest
./scripts/test-brand-transition.sh --skip-gradle
npx --yes markdownlint-cli2@0.18.1
```

For full architecture, build modes (Docker vs Host), CI jobs, and testing details, read [`CONTRIBUTING.md`](CONTRIBUTING.md), [`CLAUDE.md`](CLAUDE.md), or [`GEMINI.md`](GEMINI.md).
