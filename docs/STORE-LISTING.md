# Meta Quest Store listing: assets and age rating

Preparation notes for the store submission (Phase 1.0, T5.4 to T5.6; issue #76). Nothing in this file has been submitted: the dashboard steps need the developer account.

## Privacy policy

The policy is [`PRIVACY.md`](PRIVACY.md). Once it is on `main`, its stable URL is:

```text
https://github.com/BGLuis/tucaVR/blob/main/docs/PRIVACY.md
```

Paste that URL into the dashboard's privacy policy field. Before submitting, confirm it returns HTTP 200 with `curl -sIL <url>`. Review the policy whenever a release adds a network feature, a permission or a third-party SDK.

## Image assets

> [!WARNING]
> The sizes below come from third-party summaries of Meta's requirements, not from the official page, which could not be fetched. Confirm each value in the Developer Dashboard upload form before producing the files.

| Asset | Size | Format |
|---|---|---|
| Store icon | 512 x 512 | PNG, square corners (the store rounds them) |
| Hero cover | 3000 x 900 | PNG |
| Landscape cover | 2560 x 1440 | PNG |
| Square cover | 1440 x 1440 | PNG |
| Portrait cover | 1008 x 1440 | PNG |
| Mini landscape cover | 1080 x 360 | PNG |
| Screenshots (5) | 2560 x 1440 | PNG, real in-headset content, no marketing text or device frame |

Cover art that shows the app title must spell it exactly like the store title.

The brand sources are in [`design/logo/`](../design/logo/README.md) (`simbolo.svg` is the 512 x 512 master symbol). The launcher icon in the app is a vector drawable, so no store bitmap exists yet.

### Capturing screenshots

Screenshots must come from the headset. Capture them with the Quest's own capture function or Meta Quest Developer Hub, with the app playing real content, then check the size of each file before uploading. Choose five distinct scenes, for example the home panel, the file browser, a 2D video, a 3D side-by-side video and a 360 video.

## IARC age rating

The questionnaire is filled in by the account owner in the dashboard. These are the facts about the app that the answers should reflect:

| Topic | Fact | Evidence |
|---|---|---|
| Built-in content | The app ships no video, game or story content of its own; it plays the user's files. The only bundled content is four viewing environments (cinema, living room, space, void) | `app/src/main/assets/environments/` |
| Violence, sexual content, language, drugs, gambling | None in the app | No such content ships with the app |
| Digital purchases | None in the app. Websites in the browser (for example Netflix, Disney+) can sell subscriptions | No billing library in `app/build.gradle.kts` |
| Advertising | None | No ad SDK in `app/build.gradle.kts` |
| User-to-user communication | None provided by the app itself. Websites opened in the in-app browser (for example Twitch, one of the preset bookmarks) can offer chat and social features that the developer does not control | No chat or social feature in the app; `AppDatabase.kt` presets |
| Unrestricted internet access | **Yes**: the in-app browser opens any website, and the player opens any HTTP(S) URL | `browser/` package, `NetworkHomeScreen.kt` (`playUrl` accepts any `http(s)://` URL) |
| Location sharing, personal data collection | None | [`PRIVACY.md`](PRIVACY.md) |

Because the browser and the player can show content the developer does not control, expect the dashboard to ask about user-generated or web content. Answer those questions for the unrestricted web access above, and decide in the questionnaire how the browser's third-party chat and purchases are to be declared; the dashboard's wording decides, not this table.

After the rating is issued, record it here and in the release notes:

- Rating issued: _pending_
- Date: _pending_
