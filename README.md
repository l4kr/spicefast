# spicefast

Cuts boot time for Vortex and To-DX on 64-bit spice2x by about **90%**.

| Game | Stock | First launch | Every launch after |
|---|---:|---:|---:|
| Vortex | ~77 s | ~17 s | ~6 s |
| To-DX | ~53 s | ~7 s | ~5 s |

*Estimates on an SSD; times vary with your drive.*

## Getting started

1. Grab `spicefast.dll` from [Releases](https://github.com/l4kr/spicefast/releases) and put it next to `spice64.exe` in each game's folder.
2. In spicecfg, set **Inject Early DLL Hooks** (`-z`) to `spicefast.dll`.
The plain Inject DLL Hooks field loads too late and gives only part of the speedup.
3. Launch spice as usual.

**First launch** and the first boot after a game update say **"Caching..."** and take longer. Every launch after gets the full speedup.

**Uninstall:** clear **Inject Early DLL Hooks**, then delete `spicefast.dll` and `%LOCALAPPDATA%\spicefast`.

## Games

### Vortex

- Skips warning, logo, and backup reset screens while server checks still run.
- Skips missing-camera probes and emulated card-reader pauses.
- First launch caches mode data, music, sounds, and font glyphs for later boots.

<details>
<summary>What gets sped up</summary>

| What was slow | Saved | How |
|---|---:|---|
| Warning and logo screens | ~20 s | Skipped via the game's skip path; server and readiness checks still run |
| Camera probe, twice | 6 s | With no camera, takes the game's camera-off path immediately |
| Windows event log scan, twice | ~6.3 s | On spice2x before 26-12-07, pre-reads the log in bulk on a spare thread; reused only if unchanged |
| Online update | ~5 s | Moves on once server data arrives with no update pending |
| Mode data (70 MB of XML) | ~6.5 s | Loads from a binary cache and builds in the background; callers wait if needed |
| Music database | ~0.8 s | Binary cache keyed by merged file contents, so mods still apply |
| Asset loading | ~3 s | Polls every 1 ms instead of 10 ms until the title screen |
| Asset decompression | ~4 s | Faster byte-identical avs LZ decoder; textures pre-decode on spare cores if input matches |
| Title assets | ~0.8 s | Preloads title and demo assets during idle loader time |
| Fonts | ~0.5 s | Prepares fonts alongside the first asset load |
| Sound decoding | ~4 s | Replays cached decoded sounds, byte-identical to Media Foundation |
| Audio decoding | — | Faster drop-in decoder with byte-identical output |
| Font glyphs | ~3 s | Replays cached glyph outlines and text, byte-identical to GDI |
| Card reader | 3.75 s | Skips settle and line-quiet timers on spice's emulated reader only |
| Boot screen | ~0.75 s | Skips fixed 30-frame and 60-frame pauses |
| CPU clock calibration | 0.5 s | Reuses the first boot's calibrated rate after a 20 ms check |
| Fixed sleep | 0.1 s | Drops the 100 ms pause after starting the watchdog |
| Hook setup | ~2.4 s | Lists only this process's threads when hooking; indexes patch targets in one pass |
| Input device names | 0.06 s, up to 9 s | Reuses input device names cached from the last boot |
| avs heap | ~0.07 s | Maps fresh zeroed pages instead of byte-by-byte clearing |
| Backup reset prompt | 2.5 s | Skipped |
| avs memory copies | ~0.4 s | Replaces avs's byte-by-byte copy loop with CRT memcpy |
| Monitor scaling settle | 1 s | Skipped when spice already blocks the scaling change |

</details>

### To-DX

- Monitor check drops from ~17–80 s to ~1 s; paces frames to your real refresh during play when the game doesn't sync.
- Skips warning screens, logos, and fixed pauses between boot checks.
- Caches chart stats, font glyphs, and CPU clock calibration between boots.

<details>
<summary>What gets sped up</summary>

| What was slow | Saved | How |
|---|---:|---|
| Monitor check | ~17–80 s → ~1 s | Measures the display's real refresh and passes the exact rate; paces frames during play when the game doesn't sync |
| Warning and logo screens | ~18 s | Skipped via the game's own skip path |
| Device and backup check pauses | — | Skips fixed pauses between device checks and after the backup data check |
| Chart stats for every song | ~3 s | Scanned on several cores (~0.5 s) on first launch; cached after that |
| CPU clock calibration | ~0.5 s | Remembered between boots |
| Game textures | — | Decoded ahead on spare cores |
| Font glyphs and outlines | — | Cached between boots; atlas packing ~2x faster |
| Audio decoding | — | Faster drop-in decoder with byte-identical output |
| Boot files | — | Opened ahead of time on several threads |

</details>

## How it works

spice loads `spicefast.dll` before the game, skipping fixed waits while real checks still run, caching startup work between boots, and using spare cores. Faster drop-in routines replace slow paths, each verified for byte-identical output against the original.

## Building

Run `build.cmd` with Visual Studio 2022 Build Tools (set `SPICEFAST_GAME` to your game folder first if you also want to run the tests against real game files).

## License

WTFPL — do what the fuck you want. See [LICENSE](LICENSE).

`vendor/` holds [MinHook](https://github.com/TsudaKageyu/minhook) (its own BSD license) and the spice2x SDK headers.
