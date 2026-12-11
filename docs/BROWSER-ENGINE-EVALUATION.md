# Browser Engine Evaluation: Android System WebView vs. GeckoView (#119)

**Date:** 2026-12-11
**Device tested:** Meta Quest 3 (`eureka`), Android 14 (API 34), Horizon OS `releases-oculus-14.0-v210` (build `2026-12-07`, security patch `2026-10-08`)
**Scope:** Replace `org.mozilla.geckoview:geckoview-omni:122.0.20240205133611` with Horizon OS's built-in Android System `WebView` inside `VRWebBrowserPresentation` (`VirtualDisplay` `2560x1440` `RGBA_8888`).

---

## Decision

**Go — migrate the in-app VR browser from GeckoView to Android System `WebView`.**

Horizon OS on Meta Quest 3 ships a current `TriChromeWebView` (`Chrome/156.0.8078.47 VR`, updated with the OS build), renders both standard HTML5 video and Widevine L3 DRM streams inside tucaVR's `VirtualDisplay` without black frames, reduces the debug APK by **160.4 MB (−76.6%)**, and removes the recurring security and toolchain maintenance burden of bundling Mozilla's engine.

---

## Measured Comparison (Quest 3)

| Criterion | GeckoView 122 (`develop`) | Android System `WebView` (measured) | Measurement Notes |
| --- | --- | --- | --- |
| **APK size (debug, identical Rust `.so` libs)** | `209.38 MB` (`219,545,685` B) | `49.01 MB` (`51,385,581` B) | **−160.37 MB (−76.6%)**; eliminates `libxul.so` and `omni.ja` from the APK. |
| **Engine version & security updates** | Gecko 122 (Feb 2024, ~40 majors behind); maintainer must track Mozilla CVEs and bump `compileSdk`/AGP | `com.android.webview` `156.0.0.38.16` (`Chrome/156.0.8078.47 VR`, `targetSdk=37`) | Updated by Meta with Horizon OS releases (only 1 major behind `com.oculus.browser` `157.0.0.22.15`). |
| **Rendering inside `VirtualDisplay`** | Works | Works (sharp UI + color video frames) | Verified by reading frames directly from the `2560x1440` `ImageReader` surface (`w3schools` `mov_bbb.mp4`: `readyState=4`, `152` decoded frames, no black screen despite `debug.hwui.webview_overlays_enabled=true`). |
| **Widevine / DRM playback** | `--enable-media-drm` unverified; L1 blocked on non-secure `VirtualDisplay` | **L3 (`SW_SECURE_CRYPTO`): Supported & renders**; **L1 (`HW_SECURE_ALL`): `NotSupportedError`** | Tested with Shaka Player Demo (*Angel One — Widevine DRM*, license server `proxy.uat.widevine.com/proxy`): `onPermissionRequest(RESOURCE_PROTECTED_MEDIA_ID)` granted, `120` decoded frames rendered visibly to the `ImageReader` surface. |
| **Scrolling (`ACTION_SCROLL`)** | Works via `PanZoomController.scrollFactor` | Works natively (`64 px/unit`) | `VRWebBrowserPresentation.dispatchScroll(0.5f, 0.5f, 600f)` on Wikipedia moved `window.scrollY` from `0` to `600`. |
| **Keyboard input (`Presentation`)** | `KeyEvent(ACTION_MULTIPLE)` proxy | Requires JS/DOM edit bridge (`BrowserInputScript`) | Deprecated `ACTION_MULTIPLE` `KeyEvent` is ignored by Chromium WebView; driving edits via `document.execCommand('insertText'/'delete')` with fallback verified on Google `<textarea>` for Unicode (`"vídeo 3D"`), backspace (`"vídeo"`), and replacement (`"tucaVR"`). |
| **Media control scripts** | `GeckoSession.loadUri("javascript:...")` or WebExtension (#118) | Native `WebView.evaluateJavascript(...)` | Direct async evaluation without navigation side effects or a WebExtension. |
| **Process model & RAM** | Separate Gecko process | `Multiprocess enabled: false` (single-process in Horizon OS); `402.9 MB` → `806.1 MB` PSS after 5 sites/video/Widevine → `675.4 MB` after close | Stable across load/close tests; `onRenderProcessGone` is handled defensively. |
| **WebXR support** | None in Maven `geckoview-omni` | None (`navigator.xr === false`) | Both stock engines lack immersive WebXR because OpenXR allows a single active session (owned by tucaVR's C++/Vulkan loop). |

---

## WebXR Implications

Keeping Maven `geckoview-omni` does not provide immersive WebXR either. Viable paths for WebXR or VR video sites are engine-independent or simpler on `WebView`:

1. **Open in Meta Quest Browser (#114):** launch the current URL in `com.oculus.browser` via `com.oculus.vrshell` (`systemux://browser`) for full native WebXR and Widevine L1.
2. **Send detected media to tucaVR's native player (#115):** easier on `WebView` because `shouldInterceptRequest`, `evaluateJavascript`, and `CookieManager` expose non-DRM media streams directly without building a Gecko WebExtension (#118).
3. **`webxr-polyfill` (#116):** equally applicable via `evaluateJavascript` for inline fallback.
4. **Custom browser fork (#117):** out of scope (weeks/months of native browser build and patch maintenance to wire into `vr_player_app_vulkan.cpp`).

---

## Impact on Related Issues

| Issue | Outcome after migrating to `WebView` |
| --- | --- |
| **#108** (Epic: update GeckoView & toolchain) | Closed / superseded: GeckoView is removed; toolchain modernization continues independently. |
| **#109** (Bump GeckoView 122 → 131) | Closed as no longer needed. |
| **#112** (Define GeckoView update policy) | Closed as no longer needed (OS updates `com.android.webview`). |
| **#117** (Evaluate custom GeckoView build with WebXR) | Closed as no-go / not needed. |
| **#118** (WebExtension for browser media control) | Superseded by `WebView.evaluateJavascript` + `@JavascriptInterface`. |
| **#110** & **#111** (Kotlin 2.x, KSP2, Compose plugin, AGP/Gradle) | **Kept**, now decoupled from GeckoView and `compileSdk 37` urgency — executed strictly for build speed, code quality, Compose BOM / #329 (`LocalResources`), and unblocking Dependabot. |

---

## Migration Outline (Implemented)

- Removed `org.mozilla.geckoview:geckoview-omni` from `app/build.gradle.kts`, the Mozilla Maven repository from `settings.gradle.kts`, `-dontwarn org.mozilla.gecko.**` from `app/proguard-rules.pro`, and the GeckoView license entry from `SettingsScreen.kt` and all three `strings.xml` locales.
- Replaced `VRBrowserController`, `VRWebBrowserPresentation`, `WebBrowserScreen`, and `BrowserErrorPage` to host `android.webkit.WebView` with hardened settings (`allowFileAccess = false`, `allowContentAccess = false`, debugging enabled only in `BuildConfig.DEBUG`), `WebChromeClient` DRM permission grant restricted to `RESOURCE_PROTECTED_MEDIA_ID`, fullscreen custom-view handling, and `onRenderProcessGone` recovery.
- Added `BrowserInputScript` (with JVM unit tests in `BrowserInputScriptTest`) to route Horizon OS native keyboard edits (Unicode, backspace, mid-string replacement) into focused HTML inputs inside the `VirtualDisplay`.
