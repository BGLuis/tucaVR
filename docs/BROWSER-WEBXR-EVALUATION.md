# WebXR Polyfill Evaluation in Inline Mode (#116)

**Date:** 2026-12-11
**Device tested:** Meta Quest 3 (`eureka`), Android 14 (API 34), Horizon OS `releases-oculus-14.0-v210`
**Browser engine:** Android System WebView (`Chrome/156.0.8078.47 VR`) inside `VRWebBrowserPresentation` (`VirtualDisplay` `2560x1440`)
**Polyfill tested:** `webxr-polyfill@latest` (`https://cdn.jsdelivr.net/npm/webxr-polyfill@latest/build/webxr-polyfill.min.js`) instantiated via `new WebXRPolyfill()`

---

## Decision

**No-go — do not bundle or auto-inject `webxr-polyfill` into the in-app VR browser.**

Injecting `webxr-polyfill` exposes `navigator.xr` for `inline` sessions only; `isSessionSupported('immersive-vr')` remains `false` on every tested site. Sites that support 2D inline rendering already work (or load their own polyfill), whereas sites that require `immersive-vr` (the problem motivating #113) still refuse to enter VR.

The practical paths shipped for #113 are:

- **#114 (Open in Meta Browser):** hands off the current URL to `com.oculus.browser` for full native WebXR and Widevine L1.
- **#115 (Open in tucaVR Player):** detects direct `<video>` / HLS / DASH streams and plays them in tucaVR's native OpenXR/Vulkan player with 2D/SBS/OU/180°/360° projection.

---

## Measured Results Across 4 Real Sites (Quest 3)

| Site | `navigator.xr` before | `navigator.xr` after polyfill | `inline` supported / started | `immersive-vr` supported | Observed outcome |
| --- | --- | --- | --- | --- | --- |
| `https://immersive-web.github.io/webxr-samples/inline-session.html` | `true` (page ships its own polyfill) | `true` | `true` / `OK` (`canvasCount=1`) | `false` (`UNSUPPORTED`) | Renders 2D inline canvas; polyfill injection adds nothing. |
| `https://immersive-web.github.io/webxr-samples/immersive-vr-session.html` | `true` (page ships its own polyfill) | `true` | `true` / `OK` | `false` (`UNSUPPORTED`, `canvasCount=0`) | Still refuses to enter VR; no canvas rendered. |
| `https://immersive-web.github.io/webxr-samples/360-photos.html` | `true` (page ships its own polyfill) | `true` | `true` / `OK` (`canvasCount=1`) | `false` (`UNSUPPORTED`) | 2D inline preview works, but "Enter VR" stays unavailable (`immersive-vr: false`). |
| `https://aframe.io/examples/showcase/helloworld/` | `false` | `true` | `true` / `OK` | `false` (`UNSUPPORTED`) | Polyfill initializes `navigator.xr` for `inline`, but `immersive-vr` remains `false`. |

---

## Summary

- `webxr-polyfill` initializes cleanly under Quest 3's `Chrome/156.0.8078.47 VR` System WebView and enables `requestSession('inline')`, but cannot provide `immersive-vr` inside a `VirtualDisplay` because Horizon OS allows a single active OpenXR session (owned by tucaVR).
- Auto-injecting a third-party polyfill on every page adds maintenance and compatibility surface without unlocking `immersive-vr` video sites. Users who hit an `immersive-vr`-only site should use the **Open in Meta Browser** toolbar action (#114), and users on direct video/HLS/DASH pages can use **Open in Player** (#115).
