# spicefast

Boots **Vortex ∇** (the knob arcade rhythm game) on 64-bit spice2x in about **5 seconds** instead of **85**.

## Getting started

1. Grab `spicefast.zip` from the [Releases](https://github.com/l4kr/spicefast/releases) page (it has `spicefast.exe` and `spicefast.dll` inside).
2. Unzip it and drag both files into your game folder, right next to `spice64.exe`.
3. Double-click `spicefast.exe` instead of `spice64.exe`. It'll ask for admin (UAC), same as spice does.

**First launch** takes around 20 seconds and the loading screen will say **"Caching..."**. Every boot after that takes about 5 seconds.

While it loads, you'll see a loading screen with a progress bar on both the main screen and the sub screen — built from your own game files — instead of a black screen. This only shows when the game runs windowed.

**To uninstall:** delete `spicefast.exe`, `spicefast.dll`, and the `%LOCALAPPDATA%\spicefast` folder.

## Heads up

- **Windows SmartScreen / antivirus:** SmartScreen will probably pop up *"Windows protected your PC"* because the exe isn't signed — click **More info** → **Run anyway**. Some antivirus tools may also flag it because it loads a DLL into spice, which is how the mod works.
- **Your spice setup stays as-is:** `spicecfg` settings don't change; spicefast just starts spice for you. Any arguments you pass after `spicefast.exe` go straight to spice, and pointing a shortcut or launcher at `spicefast.exe` works too.
- **No console window:** spice's console stays hidden, and its output still gets written to `log.txt`.
- **64-bit spice2x only:** requires `spice64.exe`.
- **Keeping the files somewhere else:** pass the path to `spice64.exe` as the first argument. If the two files aren't next to `spice64.exe`, their folder path can't have spaces.
- **Cache folder:** caches go in `%LOCALAPPDATA%\spicefast` (about 350 MB, mostly decoded sounds). Nothing in your game folder gets written. It's safe to delete — the next launch just rebuilds it and says *"Caching..."* again.
- **Startup errors:** if the game hits an error on startup (like an unreachable server) or opens a message box, the loading screen closes right away so you can see it.
- **Game updates:** every speedup finds its spot in the game by signature. If an update moves something, that one speedup turns itself off and the game boots normally, just a bit slower. spice's `log.txt` says which one.

## How it works

*(The part nobody reads.)*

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
