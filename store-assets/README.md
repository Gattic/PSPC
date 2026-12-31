# PSPC store graphics

Play Store graphic set for the PSPC Android app. All files are PNG.

## Branding

| File | Size | Limits |
| --- | --- | --- |
| `app-icon-512.png` | 512 × 512 | PNG/JPEG, up to 1 MB |
| `feature-graphic-1024x500.png` | 1024 × 500 | PNG/JPEG, up to 15 MB |

The app icon is the existing PSPC launcher artwork rendered at 512 px. The feature graphic is
a 1024 × 500 branded banner using the same icon and blue/purple palette.

## Phone screenshots (`phone/`)

4 PNG screenshots, all 1080 × 1920 (9:16, each side between 320 and 3840 px, under 8 MB):

- `phone-01-library-1080x1920.png` — game library with a demo five-game collection
- `phone-02-settings-1080x1920.png` — settings: volume, touch controls, networking, crash reporting, ad hoc server, firmware
- `phone-03-pspc-network-1080x1920.png` — real emulator capture: Settings dialog scrolled to PSPC Network server/online ID/password fields and Sign in/Register/Sign out actions
- `phone-04-crash-reports-1080x1920.png` — first-run crash-report consent dialog

## Foldable screenshots (`foldable/`)

4 PNG screenshots. Each side is between 960 and 3840 px and each is under 8 MB:

- `foldable-01-unfolded-1x1-1600x1600.png` — unfolded 1:1
- `foldable-02-unfolded-4x3-1600x1200.png` — unfolded 4:3, real emulator capture of the PSPC Network settings dialog
- `foldable-03-outer-folded-10x16-1080x1728.png` — outer folded portrait 10:16
- `foldable-04-unfolded-16x9-1920x1080.png` — unfolded 16:9 (additional allowed ratio)

## 7-inch tablet screenshots (`tablet-7-inch/`)

4 PNG screenshots, all 900 × 1600 (9:16, each side between 320 and 3840 px, under 8 MB):

- `tablet-7-inch-01-library-900x1600.png`
- `tablet-7-inch-02-settings-900x1600.png`
- `tablet-7-inch-03-pspc-network-900x1600.png` — real emulator capture of the PSPC Network settings dialog
- `tablet-7-inch-04-crash-reports-900x1600.png`

## 10-inch tablet screenshots (`tablet-10-inch/`)

4 PNG screenshots, all 1440 × 2560 (9:16, each side between 1080 and 7680 px, under 8 MB):

- `tablet-10-inch-01-library-1440x2560.png`
- `tablet-10-inch-02-settings-1440x2560.png`
- `tablet-10-inch-03-pspc-network-1440x2560.png` — real emulator capture of the PSPC Network settings dialog
- `tablet-10-inch-04-crash-reports-1440x2560.png`

## Content notes

- The four PSPC Network screenshots (`phone-03`, `foldable-02`, `tablet-7-inch-03` and
  `tablet-10-inch-03`) were captured from the running Android app on the emulator (API 35
  x86_64, debug build) at the listed resolutions. The emulator's display-composition framebuffer
  capture returned blank images, so a temporary app-side capture hook drew the real Android
  window hierarchy to PNG. The results show the actual app UI; Android system status/navigation
  bars are not included.
- The remaining screenshots (library, settings top and crash-report consent) are generated UI
  renders matching the app's layouts, colors, strings and bundled launcher artwork, sized for
  each store device class. They were not captured from a physical device.
- The library entries (`Neon Arena`, `Pixel Dungeon`, `Pocket Quest`, `Starlight Drift`,
  `Turbo Circuit`) and their icons are synthetic demo content; no game images are bundled in the
  repository. The real captures show these demo entries dimmed behind the Settings dialog.
- The PSPC Network captures use demo values (`https://np.example.org`, `PlayerOne`) entered in
  the running app, with a typed demo password (not saved) and the real status
  `PSPC Network: not signed in.`; no account was registered or signed in.
