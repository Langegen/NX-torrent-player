# What's new

[Русский](CHANGELOG.md) • **English**

The text under a version heading is the GitHub release description, which the
app also shows in About → View changelog. So a section holds plain text and
lists only, no headings or emphasis.

## 1.7 — 20 December 2026

Automatic failover for built-in TMDB proxies and a new alternative Kinopoisk catalog provider (`kinopoiskapiunofficial.tech`) that works directly in Russia without VPN or Cloudflare.

TMDB Proxy Auto-Failover
- Built-in TMDB proxy now tries `http://tmdb-api.rootu.top/3` first (direct non-Cloudflare route for Russia) and automatically switches to the Cloudflare Worker (`https://nx-tmdb-proxy.langegen.workers.dev`) on network/HTTP failure, caching the working route for the session.
- Added automatic poster/artwork mirror fallback (`tmdb-img.rootu.top` -> `imagetmdb.cub.black` -> Cloudflare Worker) whenever a TMDB image fetch fails or returns non-image data.

Alternative Kinopoisk Catalog (RU)
- Added a Catalog source selector (TMDB / Kinopoisk (RU)) plus Kinopoisk API key and address fields in Options -> Network (`kinopoiskapiunofficial.tech`, free 500 req/day key, directly reachable in Russia).
- Supports Home collections, Movies, Series, Anime, Search & Discover filters (genres, years, sorting), title details, seasons/episodes, actor/director filmographies, similar titles, and disk response caching.
- Uses non-colliding synthetic IDs (`kp_movie_*` / `kp_tv_*`) so bookmarks, watch history, cloud sync, Jackett, Stremio, and Lampac/BWA online plugins interoperate cleanly (passing `kinopoisk_id` directly without leaking synthetic IDs into `tmdb_id`).
- Displays `KP` rating badges on Home hero banners and detail cards for Kinopoisk items.

## 1.6 — 19 December 2026

Switched the built-in TMDB proxy from the offline `rootu.top` server to a dedicated Cloudflare Worker, added automatic migration for persisted legacy poster URLs, and enabled default TMDB proxying in webOS.

TMDB Proxy & Catalog
- Replaced the defunct `rootu.top` built-in TMDB proxy default with a dedicated Cloudflare Worker (`https://nx-tmdb-proxy.langegen.workers.dev`) across Switch, Android, PC, and webOS builds.
- Automatically rewrites persisted legacy `tmdb-img.rootu.top` poster/backdrop URLs in bookmarks and history to the active TMDB image base.
- Enabled default TMDB proxy fallback for both API (`/3/*`) and artwork (`/t/p/*`) in the webOS client.
- Hardened `tools/tmdb-worker/worker.js` with JPEG/PNG `Accept` preference for Switch `stb_image` compatibility, clean upstream header forwarding, `no-store` on error responses, and structured JSON error logging.
- Guarded the general HTTP proxy setting against accidental `workers.dev` URLs.

## 1.5.1 — 18 December 2026

Fix for BWA online plugin (`app.bwa.ad/online.js`), native Lampac RCH (`/nws`) protocol support, and clearer online plugin connection error reporting.

Online Streaming & Plugins
- Fixed `https://app.bwa.ad/online.js` and BWA balancers by sending `rchtype=apk` and `original_language` on Lampac/BWA requests, resolving the placeholder response returned instead of balancers and streams (including anime balancers).
- Added native Lampac RCH (`/nws` WebSocket, `RchRegistry`, `RchClient` fetches via `/rch/result` with SSRF protection) for `https://rc.bwa.ad`, `https://bwa.ad/rc` (with automatic JS redirect resolution), and self-hosted RCH Lampac servers, with clean thread shutdown on app exit.
- Improved online plugin probe diagnostics to distinguish blocked direct API responses, authentication/token errors (401/403), network/HTTP errors, and client-only browser `.js` scripts.

## 1.5 — 12 December 2026

Download movies and shows to SD card (exFAT and FAT32 with size validation), constant volume leveling, TV episode air dates, plus major improvements to torrent metadata reliability, HTTP/HLS streaming compatibility, and Switch audio stability.

SD Card Downloads & Local Playback
- Added video downloads to storage from torrents (via TorrServer or the built-in engine in RAM-stream mode), direct HTTP(S) links (with Range resume), and online HLS VOD streams.
- Automatic storage and filesystem detection on Switch SD cards: unlimited file sizes on exFAT, strict 4 GB limit check on FAT32 with a clear warning, and a 64 MB free-space safety check.
- Added storage banner, live Active downloads section (progress, speed, ETA, pause/resume/cancel), and Downloaded videos section (direct offline playback and deletion) in the Local tab.
- Added Download actions via Y in Sources, Jackett, and Online views (and X on local torrents); active downloads automatically pause while playing a video and resume on exit.

Volume Leveling & Audio Stability
- Added Volume leveling (dynaudnorm) with three modes — Off, Standard, and Strong — smoothing sudden jumps between quiet dialogue and loud action scenes.
- Works in both handheld and docked modes and can be toggled live inside the player (X -> Audio) as well as in Options -> Playback.
- Increased Switch mpv audio buffering (`audio-buffer=0.5`, `audio-stream-silence=yes`) to prevent intermittent audio stuttering mid-movie.

Torrent & Online (HTTP / HLS) Reliability
- Overhauled BEP 9 metadata fetching on large/busy swarms: drains large BITFIELD messages (up to 16 MB) and HAVE bursts, pipelines ut_metadata requests, shares piece assembly across workers, adds MSE/PE retry, thread-safe µTP fallback, ut_pex peer discovery, HTTP tracker proxy support, zero-peer UDP tracker fix, long UTF-8 paths, and BEP 47 padding file skipping.
- Uses TorrServer directly for file lists when configured and shows live peer/tracker progress in the loading dialog.
- Added an in-process zero-loopback HLS VOD reader on Switch (`hlssrc`) with extensionless HLS detection, fake PNG/GIF/JPEG header stripping on MPEG-TS segments, AV1 deprioritization, and `#EXT-X-MEDIA:TYPE=AUDIO` external audio track support.
- Added sequential playback for plain HTTP 200 streams without Range support and automatic unranged retry on 400/403/405/416/501 responses.

Episode Air Dates, Translations & Fixes
- Added localized episode air dates, Upcoming badges for future episodes, Next episode chip (`Next: SxEy · date`), and season years on series cards, with a 6-hour series cache TTL.
- Completed and verified translations across English, Russian, and French (including units, online plugins, downloads, and settings).
- Fixed online episode UAF crashes, Switch exit freezes, and Android 11 APK installation compatibility.

## 1.4 — 27 November 2026

Torrent-free online streaming via plugins (Lampa/Lampac/BWA and NX Online Plugin v1), a built-in on-screen keyboard, major Switch UI responsiveness improvements, plus finalized cloud sync (WebDAV and Google Drive) and universal Android / Android TV builds.

Online Streaming & Plugins
- Added torrent-free online streaming via server-side Lampa / Lampac / BWA plugins (e.g. `app.bwa.ad/online.js` or a self-hosted Lampac server) and the open NX Online Plugin v1 HTTP JSON format.
- Added Options -> Online settings: add and verify plugins (with or without an access token), choose the default watch source (Torrents, Online, or Ask), and set preferred stream quality.
- Added balancer, voice-over, and quality selection screen, live quality switching inside the player preserving playback position, remembered balancer/voice per series, ZL episode list with auto-next, external subtitles, and persistent `online://` references for Continue Watching.
- Added a built-in local loopback HLS proxy supporting custom HTTP headers and AES-128-CBC segment decryption (via mbedTLS on Switch).

Built-in Keyboard & Input Stability
- Added a modal built-in on-screen keyboard (EN, RU, symbols, and numpad layouts) with an Options -> General -> Built-in keyboard toggle to replace the system keyboard when needed.
- Hardened the Switch system keyboard (swkbd): GPU synchronization before display, background blur disabled, safe numeric input, and text length clamping; fixed navigation callbacks from dropdown pickers in Sources and Jackett.

Switch Responsiveness & Performance
- Pinned worker and async threads to Core 1 on Switch; replaced UI-thread poster cache filesystem checks with an in-memory directory index; added stale generation cancellation, GPU texture upload rate-limiting/pruning, and staggered Home row population.
- Added adaptive idle FPS in menus (60 -> 20 FPS when idle, locked 60 FPS in the player), rendering pause when backgrounded/out of focus, GLsync fence pacing, cached video modes on dock/undock, removal of unused 60 Hz sensor polling, and removal of periodic 60s `dht_cache` SD writes — noticeably reducing UI and Capture screenshot latency.

Cloud Sync, Android & Fixes
- Finalized two-way cloud sync for watch history and bookmarks via WebDAV (Yandex Disk, Mail.ru Cloud, Nextcloud) and Google Drive (QR-code OAuth Device Flow using the `drive.file` scope and built-in default OAuth credentials).
- Built universal Android APK (`arm64-v8a` + `armeabi-v7a`) for phones, tablets, and Android TV: TV mode detection, display cutout safe insets, background EGL pause, JNI cleanup, and Borealis focus/dialog safety fixes.
- UI cleanup: removed broken folder emojis and unsafe checkmark glyphs in Bookmarks and Cards, and removed the obsolete List style setting.

## 1.3 — 25 November 2026

Overhauled torrent search and Switch codec compatibility ranking (AV1 and Hi10P protection), playback freeze and artifact fixes, and double-tap seeking.

Torrents, Search & Switch Compatibility
- Fixed Russian season and episode title parsing (e.g. "5 сезон: 1-22 серии" no longer misparses the season) and added Jacred metadata enrichment (seasons, voice-overs, languages, trackers, btih).
- Added hybrid 2-request search, per-episode pack sizing for ranking, non-video filtering, and false foreign dub filtering.
- Added new filters and sorting in Sources and Jackett: Season selector, Alive (>0) filter, Custom search, and Sort by Date.
- Protected Switch playback from ~5 fps software-decode stutters: AV1 (8/10-bit) and H.264 10-bit (Hi10P) releases lacking Tegra X1 NVDEC hardware decoding are heavily deprioritized on Switch, excluded from "best choice", and tagged "no HW decode", while "heavy for Wi-Fi" now reflects real per-episode/film size, 4K, and Remux.

Player & Picture
- Player now displays a warning toast on Switch when falling back to software decoding, automatically switches to lightweight bilinear scaling, and shows the active video codec and pixel format in the ZR diagnostics panel.
- Fixed grey frames, chroma corruption, and playback freezes: enabled strict SHA-1 verification in RAM streaming, applet-mode RAM protection, cache-pause rebuffering on slow swarms, non-blocking libmpv rendering, 3-thread software decode cap on Switch, and a live hardware decoding toggle in the player Video settings.
- Atomic color shader replacement (saturation and RGB calibration no longer stack) and blocked background seeking while settings overlays are open.
- Added double-tap-to-seek (-/+10 s on left and right screen zones with rapid tap chaining).

## 1.2 — 20 November 2026

Folders and categories in bookmarks, actor and director filtering, RGB color balance in screen settings, L/R tab navigation, expandable synopsis, and major stability fixes for docking and long playback sessions.

Interface & Navigation
- Folders and categories in bookmarks: create, rename, and delete custom folders in bookmarks to easily organize your movies and TV shows.
- Creator and cast filtering (Lampa style): movie and TV cards now feature clickable rows of directors, creators, and cast members with direct access to their filmographies.
- L/R tab switching: quickly navigate between main menu sections using the L and R shoulder buttons on the gamepad.
- Expandable synopsis: long overviews and descriptions for films and series can now be expanded and collapsed.
- Improved gamepad navigation to the "See all" section on catalog tabs, along with grid navigation and focus preservation in search and Stremio.
- Fixed encoding issues and missing glyphs in movie titles without Russian translations.

Picture & Player
- RGB balance: added independent Red, Green, and Blue adjustment sliders in handheld picture settings and within the player.
- Fixed subtitle toggle pop-up hint clipping off-screen.

Stability & Performance
- Fixed crashes and stutter when docking and undocking the console: eliminated 100ms debounce resize delay, synchronized graphics buffer state, and switched to bilinear filtering in docked mode (1080p).
- Fixed video artifacts (gray screen) and cumulative audio desync during long playback sessions: increased NVDEC hardware surface pool and synchronized audio clock with hardware Audren (48 kHz).
- Fixed freezes and memory issues when scrolling long movie catalogs: implemented off-screen culling, background poster decoding in worker threads, and rate-limited GPU texture uploads.

## 1.1 — 14 November 2026

Instant rewind, sleep timer, quick subtitle toggle, side panels for audio and subtitles, battery indicator in player, and unified search.

Player
- Instant rewind: mpv keeps 128 MB of back cache, and the torrent engine fetches and retains a sliding window of up to 2.5 minutes behind the playhead in RAM (up to 384 MB). Back pieces are requested with low priority once ahead buffer is sufficient, making rewind instantaneous.
- Quick subtitle toggle: hovering over the Subtitles button reveals a pop-up button to turn subtitles off or back on with a single click or tap.
- Battery indicator: exact percentage and battery status icon in the top bar beside the clock (turns red when low, lightning bolt when charging).
- Side track lists: audio and subtitle selection now use smooth side panels instead of dropdowns, eliminating hangs on releases with dozens of tracks.
- Sleep timer: automatic sleep after 15, 30, 45, 60, 90, 120 minutes or at the end of the video. Displays a warning 1 minute before sleeping, pauses playback with position saved, and puts the console to sleep.
- Playback end action: choose between "Next episode", "Return to menu", "Sleep mode", or "Exit application" (in the player settings and general playback options).
- Handheld saturation: color adjustment now uses a screen-space shader, properly working with the hardware video decoder and test patterns.

Catalog and search
- Search all categories: "All" is now the default search category, neatly separating Movies, TV Shows, and Anime into distinct sections.

Stability and fixes
- Fixed on-screen keyboard freeze when entering long server addresses (Jackett, TorrServer).
- Fixed Borealis RecyclerFrame list width caching bug across instances.

## 1.0.0 — 8 November 2026

The first major version: a new torrent engine, a Lampa-style player and a lot of stability work.

Player
- A Lampa-style control panel: title, episode, clock and end time at the top; a timeline and buttons at the bottom — previous / next episode, rewind, pause, episodes, audio, subtitles, settings, lock.
- A season pack's episodes work as a playlist: the episode list (ZL), previous and next, and the next episode starting on its own.
- The episode list scrolls with the cursor and shows readable names: "Episode 16 · April in Quahog" instead of a cut-off file name.
- The whole player works with the arrows, OK and Back — a keyboard or a USB remote in the dock will do. While a video plays, Back leaves on a second press.
- The sticks act as the D-pad, and on the timeline as smooth scrubbing.
- Volume, speed, video size (fill, stretch, zoom), subtitle size and delay change with the arrows right in the settings panel.
- Handheld picture: brightness, contrast, gamma and saturation in a Picture submenu, and a calibration screen with test patterns. Docked, the TV owns the picture.
- The lock comes off only with Y or a tap on the padlock.
- 4K plays more smoothly: the heavy scaling filters are off for video above 1080p.
- A direct link that drops mid-film reconnects where it stopped.

Torrent engine
- A new core from TorrentShopNX: several peers per piece, re-requesting the needed piece from a second peer, endgame, peer exchange (PEX), incoming connections (UPnP), uTP, a persistent background DHT.
- A scored pool of 1024 addresses and up to 40 connections at once.
- A magnet opens in one go: trackers and DHT are asked at once, metadata and peers are cached.
- Adaptive start: playback begins after 3 seconds of buffer when the rate covers the bitrate. The buffer size is in Options → Streaming.
- DHT now starts on networks where the main bootstrap nodes do not answer.

Catalog, history and releases
- History as posters that open the title card; "Continue S1 E2 from 22:10" from the same release; files without a card in an "Other files" row.
- Releases with Russian audio rank first, dubbing highest; rutracker marks are understood (| D, | P, L1/L2, ДБ, ПМ). Jacred queries carry the title, original title and year.
- TMDB proxy: a switch in the options, on by default for the Russian UI; a built-in TMDB key.
- The UI language follows the console by default.
- Russian text uses the console's system font, without the wide letter spacing.
- A long season list scrolls instead of being squeezed.

Stability
- The app no longer closes on its first network request (such as "Test connection").
- Settings, library and history are saved with a backup: a power cut no longer wipes them.
- No more hangs while a magnet loads, when leaving the player during a load, or when quitting the app.
- Crashes and memory leaks in the engine fixed; the app uses noticeably less memory.
- Artwork is decoded in the background — menus no longer stutter, and posters load faster.
- Server errors (502, 500) are no longer cached in place of good data.
- A downloaded update is checked before it is installed: a broken file cannot replace a working one.

Earlier versions are on the [Releases](https://github.com/Langegen/NX-torrent-player/releases) page.
