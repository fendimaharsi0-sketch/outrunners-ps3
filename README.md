# OutRunners PS3

A native PS3 port of Sega's 1992 arcade game *OutRunners* (System Multi 32),
built on [cheviman's decompilation](https://github.com/cheviman/outrunners-decomp)
— the game's program reconstructed in C, not an emulator. Full speed
(59.7 fps), two players, SPU renderer.

**You supply your own ROM. This repository and its PKG contain no game data.**

## First run — providing your ROM

1. Get a MAME ROM set named `orunners.zip` (World; `orunnersj.zip` or
   `orunnersu.zip` also work — any one valid set is enough).
2. Put the `.zip` in the **root** of your PS3 hard drive (`dev_hdd0`) or a
   USB stick (`dev_usb000` or `dev_usb001`). The app checks in that order
   and takes the first valid one.
3. Install the PKG and launch it. On first run it unpacks the ROM
   (~10 s), verifies all 17 files (CRC32 + size), and extracts the game
   assets on the console (~5 s). First boot takes ~17 s; later boots ~4 s.
4. If no valid ROM is found, the app waits on a message screen instead of
   exiting: place the ROM as above, press **X** to rescan, or **Start** to
   exit to the XMB.

The unpacked ROM stays in `USRDIR/rom/` (it is the gate for later boots
and the source if assets ever need rebuilding). If you delete `assets/`,
it is rebuilt from `rom/` automatically. Your original `.zip` is left
exactly where you put it.

## Controls (per player; player 2 on the second pad)

| Input | Action |
|---|---|
| Left stick / D-pad | Steering wheel (stick analog, D-pad full lock) |
| Cross | Gas |
| Square | Brake |
| R1 / L1 | Shift up / down |
| Start | Start |
| Select | Coin |
| L3 (player 1) | Service (cabinet button, hold) |
| R3 (player 1) | Test (operator menu) |
| Triangle | Display mode: dual → screen 1 → screen 2 (either player) |
| Circle (player 1) | Bilinear filter on/off (session only, default off) |
| Start + Select | Quit to XMB (either player) |

## Building from source

Needs a PSL1GHT toolchain (PPU GCC 13 + SPU GCC 9.5; the
`ps3dev-image/env.sh` in the build notes sets it up). From `ports/ps3/`:

```sh
source ~/ps3dev-image/env.sh
PATH=~/workspace/ps3-tools/bin:$PATH make BUILD_TAG=v1.0 PROFILE_BUS=0
```

That produces `build/outrunners-v1.0.pkg`. Two things to know:

- The XMB icon is stored as base64 text (`ports/ps3/ICON0.PNG.b64`) because
  this repo is text-only; `make` decodes it to `ICON0.PNG` on first build,
  so a fresh clone builds as-is.
- The PKG carries no game assets — all five asset types (PCM, tilesets,
  sprites, program data, sound data) extract on-device from your ROM into
  a fast binary format, so there is no `assets/` directory in this repo.

## Notes

- Saves (EEPROM / bookkeeping) sit beside the assets in `USRDIR/`.
- Audio is resampled from the game's 55,555 Hz to the PS3's 48 kHz port.
- If a first boot fails, the reason is in the heartbeat log in `USRDIR/`
  (`heartbeat.log`, overwritten each boot).
- A corrupt extracted `.bin` is not self-healing: delete `assets/` to
  force a clean re-extract from `rom/`.

## Status

v1.0, hardware-tested on a real PS3 (full speed, clean quit). The game code
and SPU renderer are the same as the verified b42 build; v1.0 differs only
in packaging (app name, icon, log naming).

## License

Built on cheviman's OutRunners decompilation, BSD 3-Clause,
Copyright (c) 2026 Sebastian Toyos — see `LICENSE` for the full notice.
This repository contains no Sega game data; you supply your own ROM.
