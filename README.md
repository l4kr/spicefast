# spicefast

Cuts boot time for the Vortex triangle game on 64-bit spice2x by about **94%**.

## Getting started

1. Grab `spicefast.zip` from [Releases](https://github.com/l4kr/spicefast/releases).
2. Unzip it and drag `spicefast.exe` and `spicefast.dll` into your game folder, right next to `spice64.exe`.
3. Launch `spicefast.exe` instead of `spice64.exe` — your spice setup and args work the same. If Windows SmartScreen pops up, click **More info** → **Run anyway** (the exe isn't signed).

**First launch** and the first boot after a game update say **"Caching..."** and run a bit slower; every boot after that gets the full speedup.

*Measured on an NVMe SSD (~85 s down to ~5 s) — your times will vary with your drive.*

**Uninstall:** delete `spicefast.exe`, `spicefast.dll`, and `%LOCALAPPDATA%\spicefast`.

## How it works

*(The part nobody reads. Times below are from that NVMe setup.)*

spicefast starts `spice64.exe` with `spicefast.dll` loaded in, then cuts out idle waits, skips redundant checks, and caches the heavy startup work that otherwise runs from scratch every boot.

| What was slow | Saved | How |
|---|---:|---|
| Warning and logo screens | ~20 s | Skipped through the game's own skip path; server requests and the readiness check still run |
| Camera probe, twice | 6 s | With no camera, sends the game straight down its own camera-off path |
| Windows event log scan, twice | ~6.3 s | Reads the event log in bulk on a spare thread at startup; only used if the log still holds the exact same records |
| Online update | ~5 s | Moves on as soon as server data is in and no update download is pending |
| Mode data (70 MB of XML) | ~6.5 s | Loads from a binary cache and builds in the background once server data is in; anything that needs it waits for it |
| Music database | ~0.8 s | Parsed once from a binary cache keyed by the merged file's contents, so mods still apply |
| Asset loading | ~3 s | Polls every 1 ms instead of 10 ms until the title screen, then returns to its normal pace |
| Asset decompression | ~4 s | Faster avs LZ decoder with byte-identical output; textures decode ahead of the loader on spare CPU cores and are only used when every input byte matches |
| Title assets | ~0.8 s | Loads title and demo assets while the loader would otherwise sit idle, so they're already loaded when the game asks |
| Fonts | ~0.5 s | Prepares fonts alongside the first asset load instead of waiting until after |
| Sound decoding | ~4 s | Replays decoded sounds from the previous boot's cache, byte-identical to Media Foundation's output |
| Font glyphs | ~3 s | Replays cached glyph outlines and outlined text, byte-identical to GDI's output |
| Card reader | 3.75 s | Skips hardware settle and line-quiet timers on spice's emulated reader only |
| Boot screen | ~0.75 s | Skips the boot screen's fixed 30-frame and 60-frame pauses |
| CPU clock calibration | 0.5 s | avs normally spends half a second measuring CPU clock speed; reuses the rate from the first boot after a 20 ms check |
| Fixed sleeps | 0.2 s | Drops spice's 100 ms pause after avs boot and the game's 100 ms pause after starting its watchdog |
| Hook setup | ~2.4 s | Pausing threads for each hook (both spice's and ours) lists only this process's threads; patches find their targets through an index built in one pass |
| Input device names | 0.06 s, up to 9 s | spice asks every input device for its name and some take seconds to reply; reuses the names from the last boot instead |
| avs heap | ~0.07 s | Maps in fresh zeroed pages instead of clearing the whole heap byte by byte |
| Backup reset prompt | 2.5 s | Skipped |
| avs memory copies | ~0.4 s | Replaces avs's byte-by-byte memcpy loop with the standard CRT one |
| NVIDIA profile | ~0.3 s | Only saves driver settings when spice's profile actually changed |
| Monitor scaling settle | 1 s | Skipped when spice is already blocking the scaling change |

## Building

Run `build.cmd` with Visual Studio 2022 Build Tools (set `SPICEFAST_GAME` to your game folder first if you also want to run the tests against real game files).

## License

WTFPL — do what the fuck you want. See [LICENSE](LICENSE).

`vendor/` holds [MinHook](https://github.com/TsudaKageyu/minhook) (its own BSD license) and the spice2x SDK headers.
