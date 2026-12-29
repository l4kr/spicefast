# spicefast

Cuts boot time for Vortex, To-DX, and Dora the Explorer on 64-bit spice2x by about **90%**.

*Estimates on an SSD; times vary with your drive.*

## Getting started

Use **spice2x 26-12-07 or newer** for best performance.

1. Grab `spicefast.dll` from [Releases](https://github.com/l4kr/spicefast/releases) and put it next to `spice64.exe` in each game's folder.
2. In spicecfg, set **Inject EARLY DLL Hooks** (`-z`) to `spicefast.dll`.
   The plain Inject DLL Hooks field loads too late and gives only part of the speedup.
3. Launch spice as usual.

**Dora the Explorer:** enable `-nicspoof offline` and `-icmphook` in spice to pass its network checks; spicefast prevents the 5-1506 IP error that normally happens with `-nicspoof`. You can also use the Hand Sync (`handsync.dll`, guitar only) and 120 Hz (`hz120.dll`) mods: add them to Inject DLL Hooks (`-k`) and keep spicefast in Inject EARLY DLL Hooks (`-z`).

On first launch, spicefast caches data to `%LOCALAPPDATA%\spicefast`.

**Uninstall:** clear **Inject EARLY DLL Hooks**, then delete `spicefast.dll` and `%LOCALAPPDATA%\spicefast`.

## Games

### Vortex

Boots in ~5 s instead of ~75 s, while server and startup checks still run.

<details>
<summary>What gets sped up</summary>

| What was slow | Saved | How |
|---|---:|---|
| Warning and logo screens | ~20 s | Skipped via the game's skip path; server and readiness checks still run |
| Camera probe, twice | 6 s | With no camera, takes the game's camera-off path immediately |
| Mode data (70 MB of XML) | ~6.5 s | Loads from a binary cache and builds in the background; callers wait if needed |
| Online update | ~5 s | Moves on once server data arrives with no update pending |
| Sound decoding | ~4 s | Replays cached decoded sounds, byte-identical to Media Foundation |
| Asset loading | ~3 s | Polls every 1 ms instead of 10 ms until the title screen |
| Backup reset prompt | 2.5 s | Skipped |
| Monitor scaling settle | 1 s | Skipped when spice already blocks the scaling change |
| Music database | ~0.8 s | Binary cache keyed by merged file contents, so mods still apply |
| Title assets | ~0.8 s | Preloads title and demo assets during idle loader time |
| Boot screen | ~0.75 s | Skips fixed 30-frame and 60-frame pauses |
| Fonts | ~0.5 s | Prepares fonts alongside the first asset load |
| Fixed sleep | 0.1 s | Drops the 100 ms pause after starting the watchdog |
| avs heap | ~0.07 s | Maps fresh zeroed pages instead of byte-by-byte clearing |
| Windows event log scan | ~6.3 s | On spice2x before 26-12-07, pre-reads the log in bulk on a spare thread; reused only if unchanged |
| Asset decompression | ~4 s | Faster byte-identical avs LZ decoder; textures pre-decode on spare cores if input matches |
| Card reader | 3.75 s | Skips settle and line-quiet timers on spice's emulated reader only |
| Font glyphs | ~3 s | Replays cached glyph outlines and text, byte-identical to GDI |
| Hook setup | ~2.4 s | Lists only this process's threads when hooking; indexes patch targets in one pass |
| CPU clock calibration | 0.5 s | Reuses the first boot's calibrated rate after a 20 ms check |
| avs memory copies | ~0.4 s | Replaces avs's byte-by-byte copy loop with CRT memcpy |
| Server score download | up to ~1 min on slow servers | Opens the title screen while scores keep downloading in the background |
| Time server sync | up to ~70 s | Waits at most 1 s, then boots on the PC clock while sync continues in the background |
| Input device names | 0.06 s, up to 9 s | Reuses input device names cached from the last boot |
| Audio decoding | — | Faster drop-in decoder with byte-identical output |

</details>

### To-DX

Boots in ~5–10 s instead of ~55+ s, cutting the monitor check from ~17–80 s to ~1 s while keeping frame pacing synced to your display.

<details>
<summary>What gets sped up</summary>

| What was slow | Saved | How |
|---|---:|---|
| Chart stats for every song | ~2.5 s | Scanned on several cores (~0.5 s) on first launch; cached after that |
| Fonts | ~2.5 s | Registers fonts ahead of time; batches font texture uploads together |
| Font glyphs | ~1.1 s | Replays cached glyph outlines, byte-identical to GDI |
| Warning and logo screens | ~0.7 s | Skipped via the game's skip path |
| Boot frame cap | ~0.7 s | Draws boot frames without waiting for the display, except during the monitor check |
| Text outlines and atlas packing | ~0.6 s | Faster drop-in outline pass with byte-identical output; atlas packing ~2x faster |
| Asset decompression | ~0.6 s | Faster byte-identical avs LZ decoder; textures pre-decode on spare cores if input matches |
| Card reader | ~0.5 s | Skips settle and line-quiet timers on spice's emulated reader only |
| Hook setup | ~0.5 s | Lists only this process's threads when hooking; indexes patch targets in one pass |
| CPU clock calibration | ~0.4 s | Reuses the first boot's calibrated rate after a 20 ms check |
| Graphics driver | ~0.4 s | Warms up Direct3D 9 in the background |
| Monitor check | 0–11 s | Measures the display's real refresh and passes the exact rate; paces frames during play when the game doesn't sync |
| Song clear rates | <0.1 s | Replays the last saved server reply during boot, then fetches a fresh one after boot for next time |
| Device and backup check pauses | <0.1 s | Skips fixed pauses between device checks and after the backup data check |
| Boot files | <0.1 s | Opened ahead of time on several threads |
| Windows event log scan | <0.1 s | On spice2x before 26-12-07, pre-reads the log in bulk on a spare thread; reused only if unchanged |
| avs memory copies | <0.1 s | Replaces avs's byte-by-byte copy loop with CRT memcpy |
| Input device names | <0.1 s | Reuses input device names cached from the last boot |
| Audio decoding | <0.1 s | Faster drop-in decoder with byte-identical output |

</details>

### Dora the Explorer

Boots in ~2.5 s instead of ~80 s across both guitar and drum modes, with title art shown on both displays while loading.

<details>
<summary>What gets sped up</summary>

| What was slow | Saved | How |
|---|---:|---|
| Boot steps and pauses | ~47 s | Runs ready startup steps back to back and skips fixed waits, jacket warm-up pauses, and I/O reset delays |
| Warning and logo screens | ~7.3 s | Skips the intro, logo, and warning screens |
| Font glyphs and uploads | ~2.8 s | Replays cached glyph outlines, packs the atlas faster, and batches texture uploads together |
| Hook setup | ~0.8 s | Lists only this process's threads when hooking; reuses saved patch matches between boots |
| Asset decompression | ~0.7 s | Faster byte-identical avs LZ and texture decoders |
| CPU clock calibration | ~0.5 s | Reuses the first boot's calibrated rate after a 20 ms check |
| Sound banks | ~0.45 s | Continues immediately when data is ready instead of waiting between chunks |
| Fonts | ~0.35 s | Registers fonts and prepares the glyph cache ahead of time on a spare thread |
| Boot files and archives | ~0.3 s | Remembers files needed at launch and reads them ahead on spare threads |
| Graphics driver | ~0.2 s | Warms up Direct3D 9 in the background when compatible with launch options and other plugins |
| Large XML files | ~0.2 s | Caches the parsed music database and other large XML files between boots |
| Title screen | ~0.15 s | Avoids loading the title archive twice and runs the opening wipe behind the loading screen |
| System checks | <0.1 s | Reads the Windows event log and drive health data in the background |
| Card reader | <0.1 s | Skips settle and line-quiet timers on spice's emulated reader only |
| ASIO driver lookup | <0.1 s | Opens the audio driver directly instead of scanning every registered driver |
| avs memory copies | <0.1 s | Replaces avs's byte-by-byte copy loop with CRT memcpy |
| Input device names | <0.1 s | Reuses input device names cached from the last boot |
| Network address check | — | Keeps the reported address consistent with spice's `-nicspoof` option to avoid error 5-1506 |

</details>

## How it works

spice loads `spicefast.dll` before the game, skipping fixed waits while real checks still run, caching startup work between boots, and using spare cores. Faster drop-in routines replace slow paths, each verified for byte-identical output against the original.

## Building

Run `build.cmd` with Visual Studio 2022 Build Tools (see `build.cmd` for optional game-folder environment variables to run tests against real game files).

## License

WTFPL — do what the fuck you want. See [LICENSE](LICENSE).

`vendor/` holds [MinHook](https://github.com/TsudaKageyu/minhook) (its own BSD license) and the spice2x SDK headers.
