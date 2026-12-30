<p align="center"><img src="ui/app/icons/cirrus-256.png" width="128" alt="Cirrus"></p>

<p align="center">
  <a href="https://github.com/wxmyyds/CirrusMusic/stargazers"><img alt="Stars" src="https://img.shields.io/github/stars/wxmyyds/CirrusMusic?style=flat-square&logo=github" /></a>
  <a href="https://github.com/wxmyyds/CirrusMusic/releases"><img alt="Release" src="https://img.shields.io/github/v/release/wxmyyds/CirrusMusic?style=flat-square" /></a>
  <a href="https://github.com/wxmyyds/CirrusMusic/releases"><img alt="Downloads" src="https://img.shields.io/github/downloads/wxmyyds/CirrusMusic/total?style=flat-square" /></a>
  <a href="https://www.qt.io/"><img alt="Qt" src="https://img.shields.io/badge/Qt-6.10%2B-41CD52?style=flat-square&logo=qt&logoColor=white" /></a>
</p>

<p align="center"><a href="README.md">简体中文</a> | <b>English</b></p>

# Cirrus

Cirrus is an unofficial NetEase Cloud Music desktop client built with C++ and Qt Quick. This fork of [Guang233/CirrusMusic](https://github.com/Guang233/CirrusMusic) adds an optional Bilibili audio source and native packages for Linux, Windows and macOS. It uses system or custom fonts and does not include cloud drive management or uploads.

See the [differences from upstream](resources/UPSTREAM-DIFFERENCES.md) and [release notes](resources/CHANGELOG.md) (in Chinese).

> [!NOTE]
> The app itself is only available in Chinese. This page gives menu and setting names in English, with the Chinese label where you need to find it.

![Home page](resources/screenshots/home-dark.png)

| Side player | Player page (Material style) |
| --- | --- |
| ![Side player](resources/screenshots/side-player.png) | ![Player page (Material style)](resources/screenshots/player-material.png) |

| Player page (light) | Player page (dark) |
| --- | --- |
| ![Player page (light)](resources/screenshots/player-light.png) | ![Player page (dark)](resources/screenshots/player-dark.png) |

## Features

- **Discover and search**: recommended playlists, playlist categories, charts, artists, new albums, daily recommendations and Personal FM; search for songs, artists, albums, playlists, podcasts and podcast episodes.
- **Library**: playlists you created or saved, liked songs, saved albums and artists, recently played, listening rankings; like songs, save playlists, follow, create playlists.
- **Optional Bilibili source**: when enabled, Cirrus looks for a matching video only if NetEase reports a permission restriction or returns a preview. A match may be a different recording. You can sign in by QR code or Cookie and choose the audio quality separately. Bilibili playback uses the video's subtitles when available, is not reported to NetEase and is excluded from Listen Together.
- **Playback**: its own audio engine that plays while downloading and seeks precisely, with a song cache whose size you can limit; choice of audio quality, volume normalization; gapless playback, or smart mixing that moves between songs by beat and key.
- **Automatic skipping**: by default, playback moves past unavailable songs in the queue. Turn this off in Settings › Playback (设置 › 播放). Playback stops after ten consecutive failures, or sooner if the queue is exhausted.
- **Podcasts**: play podcast programs and episodes; your listening history syncs to NetEase.
- **Player page**: two styles: a flowing light background that changes with the cover, or a Material style colored entirely from the cover; word-by-word lyrics, translations and romanization, and a play queue you can reorder by dragging.
- **Side player**: the floating player bar can dock to the right of the window, with the cover, the controls, and the lyrics or the songs up next; you choose which buttons the bar has.
- **Listen together**: listen to the same playlist with a friend (on the NetEase Cloud Music app or Cirrus); changing songs, pausing and seeking stay in sync.
- **Listening history**: syncs to NetEase's recently played, listening rankings and listening footprint; there is also a local dashboard of listening statistics.
- **Sharing**: copy links to playlists, albums, artists, podcasts, users or songs, with text you can customize.
- **Desktop integration**:
  - media keys and system media controls (MPRIS), tray icon, single instance;
  - "Open in client" on NetEase's web pages opens Cirrus (by default on Linux, optional when installing on Windows);
  - can provide the playback state and timed lyrics to desktop lyrics, status bars and other programs (Linux, off by default, see [below](#reading-the-playback-state-from-other-programs));
  - can keep the screen from locking or turning off on its own while playing (off by default);
  - colors from the cover or a theme color of your choice, light and dark;
  - tells you about new versions (asks GitHub; can be turned off).
- **Sign-in**: QR code, phone number (verification code or password) or email; the sign-in is kept in the system keyring.

## Building from source

Use this fork's [GitHub Actions](https://github.com/wxmyyds/CirrusMusic/actions) to build packages. Choose the branch and source ref in **Linux build**, **Windows build** or **macOS build**, then download the artifact for your platform. Pushes and manual **CI** runs test without packaging. During **Release**, each Mac builds its DMG after passing its own tests, without waiting for a second runner.

The builds target x86_64 and ARM64 on Arch Linux, Debian and Fedora, x64 and ARM64 on Windows, and Intel and Apple Silicon on macOS. Linux packages use distribution libraries. Windows builds produce installers only.

See [packaging and releases](packaging/README.md) and the [contributor guide](CONTRIBUTING.md) for details (in Chinese).

## Where data is stored

These are the locations on Linux; on Windows and macOS the data is in the system's user data directories.

| Content | Location |
| --- | --- |
| Settings | `~/.config/Cirrus/` |
| Play queue, local listening history | `~/.local/share/Cirrus/` |
| Cover and song cache | `~/.cache/Cirrus/` (can be cleared in Settings › Storage & privacy, 设置 › 存储与隐私) |
| Logs | `~/.local/state/Cirrus/logs/` |
| Sign-in | The system keyring, as `com.guang233.Cirrus` |

Songs, covers, metadata and lyrics are cached separately per account. The default cache roots are `~/.cache/Cirrus/` on Linux, `%LOCALAPPDATA%/cache/Cirrus/` on Windows and `~/Library/Caches/Cirrus/` on macOS. If Cirrus cannot safely use a cache directory, online playback remains available without that cache.

## Reading the playback state from other programs

On Linux, turn on Settings › Window & system › Provide the playback state to other programs (设置 › 窗口与系统 › 向其他程序提供播放状态). Other programs of the same user can then read, through a local Unix socket:

- the current song (title, artists, album), the position and the playback state;
- the lyrics: original, translation and romanization, each by line and by word, and the line and word being sung.

Bilibili subtitles keep their original line timings. This socket is the only lyrics export interface in this fork. It is disabled by default.

The interface is read-only: it can't control playback (use MPRIS for that), and it causes no extra network requests. It suits desktop lyrics, waybar/polybar modules, OBS overlays and the like. The protocol and an example client that uses only the Python standard library are in [tools/now-playing](tools/now-playing/README.md):

```bash
python3 tools/now-playing/cirrus_now_playing.py          # a title line per song, a line per lyric
python3 tools/now-playing/cirrus_now_playing.py --once   # print one snapshot (JSON)
```

## Reporting problems

Please report problems in [Issues](https://github.com/wxmyyds/CirrusMusic/issues). If songs fail to play or something doesn't load, attach a diagnostic package made in **Settings › Diagnostics (设置 › 诊断)**: it contains logs and system information, but no account credentials.

## Disclaimer

- Cirrus is a third-party client developed by an individual. It is not affiliated with, authorized by or endorsed by NetEase Cloud Music or NetEase, Inc. "网易云音乐" (NetEase Cloud Music) is a trademark of NetEase.
- The copyright of the music, lyrics, covers and other content belongs to NetEase Cloud Music and the respective rights holders. Cirrus does not provide, store or distribute this content; it only plays songs your account can already play.
- This project is for learning and personal use only. Do not use it commercially.

## Acknowledgements

- [end-4/dots-hyprland](https://github.com/end-4/dots-hyprland) (illogical-impulse): many of the interface's controls draw on its design.
- [NeteaseCloudMusicApiEnhanced/api-enhanced](https://github.com/NeteaseCloudMusicApiEnhanced/api-enhanced): the source of most of the API endpoints this project uses.

## License

[MIT](LICENSE). See [third-party notices](packaging/THIRD-PARTY-NOTICES.md) for licenses covering Qt, FFmpeg, QtKeychain, Material Symbols and other dependencies.
