# spicefast

Cuts boot time for Vortex, To-DX, and GITADORA on 64-bit spice2x by about **90%**.

*Estimates on an SSD; times vary with your drive.*

## Getting started

Use **spice2x 26-12-07 or newer** for best performance.

1. Grab `spicefast.dll` from [Releases](https://github.com/l4kr/spicefast/releases) and put it next to `spice64.exe` in each game's folder.
2. In spicecfg, set **Inject EARLY DLL Hooks** (`-z`) to `spicefast.dll`.
   The plain Inject DLL Hooks field loads too late and gives only part of the speedup.
3. Launch spice as usual.

**GITADORA:** pass spice's `-nicspoof offline` and `-icmphook` options to get past its network checks; with spicefast loaded, the game no longer stops with error 5-1506 (IP address changed) when the address is spoofed.

On first launch, Spicefast will cache data to %LOCALAPPDATA%\spicefast 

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
| Input device names | 0.06 s, up to 9 s | Reuses input device names cached from the last boot |
| Audio decoding | — | Faster drop-in decoder with byte-identical output |

</details>

### To-DX

- Monitor check drops from ~17–80 s to ~1 s; paces frames to your real refresh during play when the game doesn't sync.
- Skips warning screens, logos, and fixed pauses between boot checks.
- Caches chart stats, song clear rates, font glyphs, and CPU clock calibration between boots.

<details>
<summary>What gets sped up</summary>

| What was slow | Saved | How |
|---|---:|---|
| Monitor check | ~17–80 s → ~1 s | Measures the display's real refresh and passes the exact rate; paces frames during play when the game doesn't sync |
| Warning and logo screens | ~18 s | Skipped via the game's skip path |
| Chart stats for every song | ~3 s | Scanned on several cores (~0.5 s) on first launch; cached after that |
| Song clear rates | 2 server round trips | Replays the last saved server reply during boot; normal checks after boot refresh it |
| Device and backup check pauses | — | Skips fixed pauses between device checks and after the backup data check |
| Boot files | — | Opened ahead of time on several threads |
| Fonts | — | Registers fonts ahead of time; batches font texture uploads together |
| Text outlines and atlas packing | — | Faster drop-in outline pass with byte-identical output; atlas packing ~2x faster |
| Windows event log scan | — | On spice2x before 26-12-07, pre-reads the log in bulk on a spare thread; reused only if unchanged |
| Asset decompression | — | Faster byte-identical avs LZ decoder; textures pre-decode on spare cores if input matches |
| Card reader | — | Skips settle and line-quiet timers on spice's emulated reader only |
| Font glyphs | — | Replays cached glyph outlines, byte-identical to GDI |
| Hook setup | — | Lists only this process's threads when hooking; indexes patch targets in one pass |
| CPU clock calibration | ~0.5 s | Reuses the first boot's calibrated rate after a 20 ms check |
| avs memory copies | — | Replaces avs's byte-by-byte copy loop with CRT memcpy |
| Input device names | — | Reuses input device names cached from the last boot |
| Audio decoding | — | Faster drop-in decoder with byte-identical output |

</details>

### GITADORA

**Reaches the title screen in about 2.5 seconds instead of 75: 97% faster.**

- Supports GuitarFreaks and DrumMania on GALAXY WAVE DELTA (M32). Median of 30 warm boots on the test PC: 2.33 seconds from process start to the game's `boot finished` marker (2.24 to 2.73 seconds), with the title about 0.2 seconds later. Unmodified: 75.4 seconds.
- Skips warning screens, logos and fixed delays while the game runs its startup checks.
- Shows title art on both displays during startup. The loading screen closes when an error or backup RAM notice needs attention.

<details>
<summary>What gets sped up</summary>

| Startup work | How spicefast speeds it up |
|---|---|
| Warning and logo screens | Skips the KONAMI, e-amusement, BEMANI, RSA and warning screens |
| Title screen | Avoids a duplicate archive load and runs the opening wipe behind the loading screen. The title animation keeps its normal pace |
| Boot steps | Runs ready steps back to back and skips fixed frame delays, jacket warm-up pauses and the I/O board reset delay |
| Card reader | Skips settle and line-quiet timers on spice's emulated reader only |
| Boot files and game archives | Remembers the files needed at launch and reads them and the AFP archives ahead on spare threads |
| Large XML files | Caches the parsed music database and three other large XML files between boots |
| Asset and texture decompression | Uses faster AVS LZ and LZSS decoders with byte-identical output |
| Glyph packing and uploads | Preserves the game's atlas placements and combines 65 texture uploads into one for 14,422 glyphs |
| Fonts | Registers fonts early, checks file hashes and prepares the glyph cache on a spare thread |
| Sound banks | Continues immediately when more data is ready and still waits when the queue is empty |
| Graphics driver | Warms up Windows Direct3D 9 in the background when compatible with the launch options and other plugins |
| System checks | Reads the Windows Application log and drive health data in the background |
| ASIO driver lookup | Opens the driver's COM class directly |
| Code search | Rechecks saved matches and searches changed code again. Missing signatures leave the corresponding fixes off |
| Hook setup | Lists only the game's threads and avoids allocating memory while threads are paused |
| CPU clock calibration | Reuses the first boot's calibrated rate after a short check |
| AVS memory copies | Uses the system memory copy routine in place of a byte-by-byte loop |
| Input devices | Reuses device names cached from the last boot |
| Network address | Keeps the Windows address table consistent with spice's `-nicspoof` setting to avoid error 5-1506 |

</details>

## How it works

spice loads `spicefast.dll` before the game, skipping fixed waits while real checks still run, caching startup work between boots, and using spare cores. Faster drop-in routines replace slow paths, each verified for byte-identical output against the original.

## Building

Run `build.cmd` with Visual Studio 2022 Build Tools (set `SPICEFAST_GAME`, `SPICEFAST_IIDX`, or `SPICEFAST_GD` to your Vortex, To-DX, or GITADORA game folder to run tests against real game files).

## License

WTFPL — do what the fuck you want. See [LICENSE](LICENSE).

`vendor/` holds [MinHook](https://github.com/TsudaKageyu/minhook) (its own BSD license) and the spice2x SDK headers.
