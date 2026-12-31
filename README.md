# PC1500 Expansion Modules

This project started originally using Cypress PSoC MCUs, since they had built-in BLE and were 5V capable. But there were other limitations in these devices, and eventual price increases, that prompted a pivot to the Raspberry Pi RP2350 family instead.

These are hardware expansion boards/modules for the Sharp PC-1500/PC-2 pocket
computer, adding SD-card storage, RAM expansion, and wireless capabilities, along with new ROM/BASIC keywords to support the features.

The external module plugs into the PC-1500's expansion port the same way a Sharp
CE-150/153/158 peripheral would. The internal module plugs in to the expansion socket that would be used by a CE-155, CE-163, etc.

Since BRQ is not exposed by the Sharp PC-1500 on either of these connectors, the expansion devices act as peripherals that listen to the bus and emulate RAM.

The two sides
communicate through a shared 2KB RAM window mapped into the PC-1500's
address space: the CPU writes a command byte to a fixed "instruction"
address, the microcontroller picks it up,
does the work, and writes its response into the same shared window. See
`PC_EXP.h` for the full wire protocol (command/status codes, buffer
layout).

## Companion emulator

[`pc1500emu`](https://github.com/pchambre/pc1500emu) is a from-scratch
PC-1500/LH5801 emulator with a matching `ExpansionMock` that implements this
same protocol against a real host directory — most of the modules' firmware
and expansion-ROM development happens against the emulator (fast, no
hardware round-trip needed) and is then verified on the real dongle and
internal card.

## Layout

### Boards (KiCad)

| Folder | What it is | Status |
|---|---|---|
| `PC1500-Pico2W-Dongle-no-level-shifters/` | The external dongle (Pocket Pi 1500) for the 60-pin expansion port. Takes a Raspberry Pi Pico 2 W or a Waveshare RP2350B-Plus-W. SD card through an SC18IS602B I2C-to-SPI bridge, two GreenPAKs for bus decode. | Active |
| `PC1500-RP2354B-BLE-more-RAM/` | The internal card (Pocket Pi 1500 Internal Module) for the CE-155/CE-163 socket. RP2354B, BGM220S BLE module, 128K SRAM (RAM expansion, banks, ROM replacement), SD card on SPI, two GreenPAKs. | Active |
| `PC1500-Pico2W-Dongle/` | The first dongle revision, with level shifters. | Superseded |
| `PC1500-RP2350B-BLE/`, `PC1500-RP2350B-BLE-no-level-shifters/` | Earlier internal-card designs. | Superseded |
| `PC1500-ROM-Replacement-Board/` | An EEPROM board that stands in for the PC-1500's own ROM. | Experimental |
| `PC-1500-40-pin-Breadboard-Adapter/` | A breadboard adapter for the internal 40-pin socket. | Bench tool |

The GreenPAK designs (`.gp6`) themselves are kept in the separate
[`PC1500ExpansionBoard`](https://github.com/pchambre/PC1500ExpansionBoard)
repo. `DESIGN_DECISIONS.md` records why the hardware is the way it is.

### Firmware and software

- `RP2350/` — the module firmware, one source tree for every board. The
  CMake variable `PC1500_TARGET` picks the board:

  | `PC1500_TARGET` | Board | Firmware |
  |---|---|---|
  | `dongle` (default) | Pico 2 W dongle | `build/pc1500_expansion_rp2350.uf2` |
  | `plusw` | Dongle with a Waveshare RP2350B-Plus-W | `build-plusw/pc1500_rp2350b_plus_w.uf2` |
  | `card` | RP2354B internal card | `build-card/pc1500_card_rp2354b.uf2` |

  It serves the bus with PIO and DMA, runs the command dispatcher
  (`monitor.c`) and the keywords (`keywords.c`), and uses FatFs for the SD
  card. The dongles do Wi-Fi and Bluetooth on the CYW43 (lwIP, BTstack);
  the card has no Wi-Fi and does Bluetooth through its BGM220S
  (`module_link.c`). `RP2350/README.md` has the build targets and
  toolchain details; `BLE_PROTOCOL.md` and `MODULE_PROTOCOL.md` there
  describe the BLE link and the card's MCU-to-module UART.
- `Design01_NonDMA_8K_PV_Swap.cydsn/rom/` — the expansion ROM that both
  boards present to the PC-1500 at 8000H-9FFFH. Hand-written LH5801
  assembly (`rom.asm`, `rom_defs.inc`) that adds the new BASIC keywords.
  `build.ps1` assembles it with
  [`sdaslh5801`](https://github.com/pchambre/sdcc-pc1500) into
  `rom_image.h`, which the RP2350 build includes, and `rom_8800.bin` for
  `pc1500emu`. It lives in the old PSoC design folder for historical
  reasons. `PC_EXP.h` next to it defines the wire protocol; `RP2350/pc_exp.h`
  is a hand-kept copy.
- `BGM220/` — the internal card's BGM220S BLE module firmware (Silicon
  Labs Simplicity SDK).
- `BGM220_Provision/` — RP2354B firmware that programs the card's BGM220S
  over SWD.
- `GreenPak_Provision/` — firmware that programs the two GreenPAKs (GP1,
  GP2) on a dongle or a card and moves them to their I2C addresses.
- `GreenPakTester/` — Pico 2 W firmware for bench-testing a GreenPAK on a
  breadboard.
- `ble_app/` — PC1500BLEHost, the Flutter host app (Windows, Android,
  macOS, iOS). It's the PC-1500's BLE file server, console, screen mirror,
  CE-150 plotter and printer.
- `zmachine/` — ZIP/1500, a version-3 Z-machine interpreter in LH5801
  assembly that plays Infocom games from the SD card. See `zmachine/DESIGN.md`.
- `tools/` — small helper scripts: a KiCad footprint generator and a
  GreenPAK `.gp6`-to-C-header converter.

### Documents

- `Pocket Pi 1500 User Manual.pdf` — the dongle's user manual.
- `Pi 1500 Internal Module User Manual.pdf` — the internal card's user manual.
- `DESIGN_DECISIONS.md` — hardware and firmware decisions, with reasons.
- `MEMORY_MAP_8000_9FFF.md` — how the module uses 8000H-9FFFH.
- `PC1500_BASIC_Keyword_Extension_Mechanism.md` — how the PC-1500 ROM
  finds keywords in an expansion ROM.
- `USER_KEYWORD_EXTENSIONS.md` — ideas for user-added keywords (not
  implemented).

### The original PSoC 5 designs

`PC1500-PSOC5.cywrk` and the `.cydsn` folders are the original PSoC 5
firmware and schematics. They are kept for reference and are no longer
maintained, apart from the expansion ROM in
`Design01_NonDMA_8K_PV_Swap.cydsn/rom/`. PSoC Creator regenerates
`Generated_Source/`, `CortexM3/`, `codegentemp/` and `Export/` on build, so
those aren't tracked.

## Keywords

The expansion ROM adds these keyword families to PC-1500 BASIC. The user
manuals have the full syntax. On the PC-1500 itself, `HELP <name>` shows a
one-line summary of any keyword, BASIC's own included, and `HELP <part>`
lists every keyword whose name holds that text.

| Family | Keywords | Boards |
|---|---|---|
| SD card files | `SDLS`, `SDLOAD`, `SDSAVE`, `SDCD`, `SDPWD`, `SDMKDIR`, `SDRMDIR`, `SDRM`, `SDCP`, `SDMV`, `SDDF`, `SDFMT` | All |
| SD data files | `SDOPEN`, `SDCLOSE`, `SDPRINT#`, `SDINPUT#`, `SDSKIP#`, `SDEOF`, `SDREAD`, `SDWRITE`, `SDLOF`, `SDPOS` | All |
| Bluetooth link | `BLSCAN`, `BLADV`, `BLCON`, `BLDISC`, `BLPAIR`, `BLUNPAIR`, `BLSTAT`, `BLSEND`, `BLRECV`, `BLMSGS`, `BLPRINT`, `BLLIST`, `BLCLC`, `BLCLS` | All |
| Bluetooth files | `BLLS`, `BLLOAD`, `BLSAVE`, `BLGET`, `BLPUT`, `BLCD`, `BLPWD`, `BLMKDIR`, `BLRMDIR`, `BLRM`, `BLCP`, `BLMV` | All |
| Host printing | `BLPRTC`, `BLPRTP`, `BLCLP` | All |
| Bluetooth keyboard | `BLKBD`, `BLKEY$` | All |
| Wi-Fi and SSH | `WFSCAN`, `WFCON`, `WFDISC`, `WFSTAT`, `WFCONFIG`, `WFFORGET`, `WFPING`, `SSH`, `SSHKEY`, `SSHFORGET` | Dongles |
| Flash store | `FLSET`, `FLGET`, `FLRM`, `FLLS`, `FLDF`, `FNSAVE`, `FNLOAD`, `FNCLR`, `STSAVE`, `STLOAD` | All |
| RAM banks | `BANK`, `BANKSUB`, `BANKRTN` | Card |
| Spare GPIOs | `GPOUT`, `GPIN`, `GPPULL`, `GPADC`, `GPPWM`, `GPLS` (3.3 V; the dongle's GP28 only with `MCONF BRIDGEINT=0` and `BLDISP=0`) | All |
| ROM | `ROMVER`, `ROMRPLC` (card only), `STAGE` | All |
| Module | `ECVER`, `ECINIT`, `ECUPDATE`, `MCONF`, `MLOG`, `MLOGMSG`, `HELP`, `HISTCLR` | All |

With a Bluetooth link to the host app and no real CE-150 attached, the
CE-150's printer and plotter keywords (`LPRINT`, `LLIST`, `LINE`, `RLINE`,
`GRAPH`, `TEXT`, `CSIZE`, `COLOR`, `TEST`, ...) draw on the app's plotter
paper. Commands typed at the BASIC prompt are kept in a history, recalled
with DEF and the up and down arrows (`MCONF HISTORY`).

### SD card notes

- **Paths.** Every name argument takes a plain name, a relative path
  (`"SUB/FILE.BAS"`, `"../FILE.BAS"`) or an absolute one (`"/SUB/FILE.BAS"`,
  `"/"`). `/` is the separator, because it's an unshifted key on the
  PC-1500.
- **Names you type are 8.3**: up to 8 characters, a dot and up to 3, folded
  to upper case. A segment that's too long, or has a second dot, gives
  `ERROR 1`. Cards are FAT or exFAT with long file names, and `SDLS` shows
  the long names.
- **`+` stands for `~`.** A file with a long name can also be reached by
  its short name, such as `MYAPPL~1.BAS`. The PC-1500 can't type `~`, so
  `+` stands in for it both ways (`MYAPPL+1.BAS`). `+` can't appear in a
  real 8.3 name, so the swap is never ambiguous.
- **`SDLOAD` looks at the file.** Without `M` it loads a BASIC program as
  BASIC and anything else as machine code at its header's address. `M`
  forces a machine-code load, and `M name,addr` loads it at an address of
  your own. On the card, a banked program's file loads each of its banks.
- **Program files are in the CE-158's format.** `SDSAVE`, `BLSAVE` and
  `BLPUT` write what `CSAVE` and `CSAVE M` send through a CE-158: a 27-byte
  header, then the program. `SDLOAD`, `BLLOAD` and `BLGET` read those files,
  and the ones earlier firmware saved. Earlier firmware can't read the new
  ones.
- **BASIC loads and saves follow the program area's real start** (7865H),
  so they work with any RAM module installed.
- **Errors:** a missing or malformed argument gives `ERROR 1`; a missing
  file, a channel that isn't open, or any other SD failure gives
  `ERROR 40`.

## Building

- **Firmware:** the Pico SDK 2.x with its Arm toolchain, CMake and Ninja.
  From `RP2350/`:

  ```
  cmake -G Ninja -B build -S .                              # Pico 2 W dongle
  cmake -G Ninja -B build-plusw -S . -DPC1500_TARGET=plusw  # RP2350B-Plus-W dongle
  cmake -G Ninja -B build-card -S . -DPC1500_TARGET=card    # internal card
  cmake --build build
  ```

  Copy the `.uf2` to the board in BOOTSEL mode. Each board needs its own
  build. A board that's already running can also take new firmware from the
  SD card with `ECUPDATE`; each build writes that update file too
  (`RP2350/tools/make_ecu.py`).
- **Expansion ROM:** run `Design01_NonDMA_8K_PV_Swap.cydsn/rom/build.ps1`
  (it needs `sdaslh5801`, `sdld` and `makebin` from
  [`sdcc-pc1500`](https://github.com/pchambre/sdcc-pc1500)) before building
  the firmware whenever `rom.asm` changes.
- **BGM220S firmware:** see `BGM220/README.md`.
- **Host app:** see `ble_app/README.md`.
- **ZIP:** `zmachine/build.ps1`.

## License

Apache License 2.0 — see `LICENSE`.
