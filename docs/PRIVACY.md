# tucaVR Privacy Policy

Effective for tucaVR version 0.6.2 and later. Last updated: 2026-12-10.

tucaVR is an open source media player for the Meta Quest 3 / Quest 3s. This policy describes what the app does with your data. It is written from the public source code in [github.com/BGLuis/tucaVR](https://github.com/BGLuis/tucaVR); file references are given so you can check the main statements.

## Summary

- tucaVR does **not** send your data to the developer. The developer operates no server that the app talks to.
- The app contains **no analytics, advertising or crash-reporting SDK**.
- Passwords and private keys for your media servers are **encrypted on the device**.
- The optional debug telemetry only writes a **local file** and is **off by default**. Crash reports are also written locally, never uploaded.
- The app does make some network requests on its own: it fetches website icons for the browser shortcuts (see [Network access](#network-access)).

## What the app does not do

The app does not send usage statistics, crash reports, device identifiers, playback history or the contents of your media to the developer or to any third party.

- No analytics or crash-reporting library is a dependency of the Android app (`app/build.gradle.kts`) or of the Rust workspace (`rust/*/Cargo.toml`). A search for `firebase`, `crashlytics`, `analytics` and `sentry` in those files returns nothing.
- The in-app browser uses the operating system's Android System WebView (`VRBrowserController` in `app/src/main/java/com/tucavr/browser/engine/VRBrowserController.kt`) with local file and content URI access disabled (`allowFileAccess = false`, `allowContentAccess = false`) and no app-level telemetry hooks.

## Data stored on your device

The data below is kept on your headset and is not uploaded by the app. Most of it is in the app's private storage; the exceptions are marked.

| Data | Purpose | Notes |
|---|---|---|
| Server passwords and SFTP private keys | Reconnect to your own servers | Encrypted with AES-256-GCM through the Android Keystore (`app/src/main/java/com/tucavr/network/ServerCredentialStore.kt`). |
| Saved servers: name, protocol, host, port, path, username, domain | List and reconnect your servers | `saved_servers` table (`app/src/main/java/com/tucavr/network/SavedServer.kt`). Not encrypted; the password is not in it. |
| Playback history: title, path or URL, position, last-played time, thumbnail path | "Continue watching" | `playback_history` table (`app/src/main/java/com/tucavr/history/PlaybackHistory.kt`). For network server sources (SMB, FTP, SFTP, NFS, DLNA, WebDAV) it stores connection metadata (such as host, port and share or path) but no username or password (`app/src/main/java/com/tucavr/history/PlaybackHistoryMapping.kt`). For an HTTP(S) URL you play, it stores the URL exactly as you entered it. |
| Recently played URLs (the last 10) | Quick replay | Plain preferences, not encrypted (`app/src/main/java/com/tucavr/network/UrlHistoryStore.kt`). |
| Browser bookmarks | Shortcuts in the in-app browser | `browser_bookmarks` table (`app/src/main/java/com/tucavr/browser/data/BrowserBookmark.kt`). |
| Browser engine profile: cookies, cache, site data, history | Normal web browsing | Kept by Android System WebView in the app's private storage. |
| Playlists, imported environments, cached media metadata and thumbnails | App features | Local databases and cache. |
| Settings and screen positions | Remember your preferences | Local preferences. |
| **Downloaded files** | Offline playback | Written to the shared `Downloads/tucaVR` folder on the headset (`app/src/main/java/com/tucavr/download/DownloadRepository.kt`). This folder is **outside** the app's private storage: clearing the app's data or uninstalling does not delete it. Delete the files yourself. The download list (source and server id) is in a local table. |

If you paste an HTTP(S) address that contains a username, a password or an access token, that text is stored unencrypted in the history and in the recent URLs list. Prefer adding such sources as a saved server, whose password is encrypted.

### Android backup

The app allows Android's platform backup and device transfer (`android:allowBackup="true"`). Only the encrypted credentials file is excluded (`app/src/main/res/xml/data_extraction_rules.xml`). The databases and preferences above can therefore be included in a backup that the Meta/Android platform makes for you, under the platform's own terms. The developer has no access to it.

### Removing the data

Clear the app's storage in the Meta Quest settings, or uninstall the app, to remove the private data. Delete `Downloads/tucaVR` separately.

## Diagnostic files

These files stay on the headset, in `Android/data/com.tucavr/files/debug/`, and the app never uploads them:

- **Crash and exit reports.** Always on. After an unhandled exception the app writes a text file with the stack trace, a random session id and the source being played; after a native crash or an ANR it writes the system's exit information on the next start. The source is written with any password embedded in a URL masked; the host, port, path and file name are kept.
- **Debug telemetry.** A CSV of playback metrics (frame times, buffering, decoder statistics) and an event log. The CSV export is off by default (`DEBUG_STATS_EXPORT`, `defaultEnabled = false`, `app/src/main/java/com/tucavr/FeatureFlags.kt`).

The files are shared only if you copy them off the headset yourself, for example to send them with a bug report. Check them first: they can contain host names and file names.

## Network access

The app declares the `INTERNET` permission for the following:

- **Your media servers.** SMB, FTP, SFTP, NFS, WebDAV, HTTP(S), DLNA/UPnP, HLS and DASH sources that you add. Your credentials are sent only to the server they belong to. FTP and plain `http://` connections are **not encrypted**: their traffic, including an FTP password, can be read by anyone on the network path. Use SFTP or HTTPS when you can.
- **Your local network.** To find servers, the app sends mDNS and SSDP discovery messages on your local network (`rust/protocols/src/discovery/`). This uses the multicast and Wi-Fi state permissions.
- **Website icons.** When the browser shortcuts panel is shown, the app itself downloads the icon of each bookmark from the bookmarked site, or from `https://<site>/favicon.ico` (`app/src/main/java/com/tucavr/browser/ui/ShortcutsPanel.kt`). The app ships five preset bookmarks (YouTube, Netflix, Disney+, Prime Video, Twitch) whose icons are fetched from those services and their content networks without any action from you. Those servers see your IP address. You can delete the presets and the icon requests for them stop.
- **Websites you visit in the in-app browser.** The browser is a full web engine. The websites you open, and the engine itself, may set cookies and contact third-party servers, as in any browser. The developer does not receive that traffic and does not control those sites; their own privacy policies apply.

## Files and permissions

- `READ_EXTERNAL_STORAGE` and `MANAGE_EXTERNAL_STORAGE`: list and play the media files on the headset, and write downloads. The app reads the files you open; it does not scan or upload them.
- `INTERNET`, `ACCESS_NETWORK_STATE`, `ACCESS_WIFI_STATE`, `CHANGE_WIFI_MULTICAST_STATE`: network access and discovery, described above.
- `FOREGROUND_SERVICE`, `FOREGROUND_SERVICE_DATA_SYNC` and `POST_NOTIFICATIONS`: keep downloads running and show their progress.
- Hand-tracking and scene permissions: used by the headset's runtime to deliver hand input and passthrough features; the app does not store that data.

## Children

tucaVR is a general-purpose media player and does not knowingly collect data from anyone, including children.

## Changes to this policy

Changes are published in this file, and the history is public in the repository. The "Last updated" date above changes with every edit.

## Contact

Questions about this policy: [luishenrique.gbarbosa21@gmail.com](mailto:luishenrique.gbarbosa21@gmail.com), or open an issue at [github.com/BGLuis/tucaVR/issues](https://github.com/BGLuis/tucaVR/issues).
