# Design decisions

Rationale behind non-obvious hardware/firmware choices across this repo,
kept at repo root because it's referenced from multiple sub-projects
(`GreenPak_Provision/main_provision.c`, `RP2350/`, and
others). Both dongle and internal-card boards have **running fabricated
prototype hardware** as of this writing -- entries here are confirmed,
working design intent from that hardware, captured during revision work
for the next fabrication round, not theoretical/undecided.

This file replaces an earlier version of itself that existed at some
point (referenced by the "repo-level plan doc" comments in both copies
of `main_provision.c`) but was never committed to git and has been lost.
Committing this one for real this time so that doesn't happen again.

## Why 4.7V is the PC-1500's native logic rail (Vcc/Vgg)

Sharp's own choice for this CMOS-based pocket computer, not something
either expansion board invented:

- **Easier to regulate down from a 4x1.5V (6V) alkaline/NiCd battery
  pack** than 5V -- less regulator dropout margin needed.
- **Lower power than 5V**, which matters for battery life on CMOS logic
  (power scales with V²).
- **Still close enough to 5V for TTL-style interfacing** -- the PC-1500
  Technical Reference Manual specifies the bus's minimum logic-high
  (`V_IH`) as a fixed **2.4V**, not a percentage of the bus's own supply
  (CMOS-style), so 4.7V clears standard TTL thresholds comfortably. This
  fixed-threshold fact is also what makes direct (un-level-shifted) GPIO
  connection to a 3.3V MCU work -- see
  `PC1500-RP2350B-BLE/no_level_shifters_investigation.md` for the full
  GPIO-tolerance/timing analysis that rests on it.

**Vcc vs Vgg, on the PC-1500 itself:** both are nominally ~4.7V, but
functionally different rails -- `Vcc` is the switched "On" power (dies
when the calculator powers off), `Vgg` is the **always-on** 4.7V rail
that keeps things like static RAM powered through power-off.

**On the expansion boards:** each board has its own onboard regulator
(`U7`, AP1117-ADJ, feedback-set via `R1`/`R2`) deliberately configured to
output **4.7V**, named `VGG` on these boards -- chosen specifically to
match the PC-1500's own native voltage domain, not an arbitrary pick.
This is *not* the same node as the PC-1500's own `+4V7` connector pins
(the PC-1500's own internal Vgg) -- see `CONNECTOR_PINOUT.md`'s note on
this; don't tie them together without checking whether the PC-1500 side
can source/sink current from an external board driving its own +4V7
pins.

## GreenPAK dual-chip provisioning (both boards: GP1/GP2)

Each board carries two Renesas SLG46826G GreenPAKs (GP1, GP2). Brand-new,
unprogrammed GreenPAKs all ship at the **same factory-default I2C slave
address (0x08)**, so both chips can't coexist live on one bus until at
least one has been reassigned a unique address. `GreenPak_Provision`
(standalone Pico 2 W firmware, separate image from normal board
operation) handles this:

- **Target addresses once provisioned:** GP1 -> `0x18`, GP2 -> `0x10`.
- On the **dongle board**, GP2's isolation from the shared bus is a
  physical jumper (SDA1/SCL1 -- see the dongle-specific section below)
  that must be disconnected for GP1-alone provisioning and reconnected
  for GP2's. The **internal card** does the same with two jumpers on
  J7 (see the card-specific section below). Its target addresses differ:
  GP1 -> `0x20`, GP2 -> `0x28` (control codes 4 and 5;
  `RP2350/greenpak_i2c.h`).
- **Every provisioning run checks target addresses first, not just the
  factory default** -- this is what makes a re-run idempotent/safe: any
  chip already answering at its own target address gets read back and
  compared against the expected image, and is only actually
  reprogrammed if the content doesn't already match (NVM write endurance
  is finite; don't re-erase/re-write a chip that's already correct just
  because the tool ran again, e.g. during repeated power-cycling in
  bring-up).
- Fallback logic handles all four real states (both provisioned already;
  neither provisioned yet; GP1 done/GP2 pending; GP2 done/GP1 pending)
  plus a recovery mode (full 7-bit address scan) if nothing answers at
  any known address. Recovery mode never writes unless built with
  `-DGREENPAK_NVM_ALLOW_RECOVERY_WRITE=1` -- a deliberately different
  build, not a runtime prompt.
- All real NVM writes are gated by `GREENPAK_NVM_DRY_RUN` (default 1).
- Full state-machine detail lives in `GreenPak_Provision/main_provision.c`'s
  own header comment -- this section is the "why," that file is the
  "exactly how."

### Dongle-specific: SDA1/SCL1 jumpers exist for this reason

On `PC1500-Pico2W-Dongle`, `U3`=GP1, `U4`=GP2, bridged via `U8`
(TCA9406 level shifter) to the MCU. `SDA1`/`SCL1` (formerly `JP1`/`JP2`)
jumper `SDA_GP`/`SCL_GP` (GP1's segment, always live) across to
`SDA_GP_U4`/`SCL_GP_U4` (GP2's segment, isolated when open):

1. **Jumpers open** -- GP2 electrically isolated. MCU programs GP1 alone
   at the factory default, reassigns it `0x18`.
2. **Jumpers closed** -- GP2 joins the bus. No collision (GP1's moved
   off default). MCU programs GP2, reassigns it `0x10`.
3. Jumpers **stay closed permanently** after this one-time step for
   normal operation. Always the same on-board MCU on both sides of this
   sequence -- never an external programmer.

**Pull-up placement consequence:** `R11`/`R12` (2K, added for I2C
fast-mode -- see below) sit on `VGG` -> `SDA_GP`/`SCL_GP` only. This
covers GP1 unconditionally and GP2 once the jumpers bridge the segments
together; GP2's isolated segment doesn't need its own pull-up since
nothing communicates with it while isolated.

### Internal card: J7's SDA/SCL jumpers exist for the same reason

On `PC1500-RP2354B-BLE-more-RAM`, `U3`=GP1, `U9`=GP2, bridged via `U10`
(TCA9406) to the MCU (GPIO28/29). GP1 sits on `SDA_GP`/`SCL_GP`, always
live; GP2's own `SDA_GP_U9`/`SCL_GP_U9` reach only header `J7`
(`SWD_I2C_HEADER`), whose pins pair them up for two jumpers:

- J7 pin 1 `SCL_GP` -- pin 2 `SCL_GP_U9`
- J7 pin 3 `SDA_GP` -- pin 4 `SDA_GP_U9`

Every new GreenPAK answers at the factory default, so GP2 must stay off
the bus until GP1 has been reprogrammed to its own address: jumpers off,
program GP1; jumpers on, program GP2; jumpers stay on from then on. This is
deliberate -- not a missing connection -- even though it leaves GP2's I2C
pins on a net with no other part. `R20`/`R21` (2K to `VGG`) pull up GP1's
side only, which covers GP2 once the jumpers are on (as on the dongle).

Found 2026-10-18: the `SCL_GP`/`SDA_GP` labels drawn for J7 pins 1 and 3
sat 2.54 mm short of the pin ends -- dangling (ERC `label_dangling`), so
the jumpers would have joined GP2 to nothing. Check those two before
building the board.

## The 3.3V regulator's enable comparator (internal card)

On `PC1500-RP2354B-BLE-more-RAM`, `U5` (MCP6541 comparator, powered from
`VGG`) compares the card edge's `VCC` (+ input) against `R22`/`R23`'s
divider of `VGG` (- input) and drives `U4`'s (AP2112K-3.3) `EN`. It's there
so a ghost voltage left on the rails with the PC-1500 off can't keep the
3.3V regulator -- and so the MCU -- from shutting off.

Neither `U5` nor `U10` (TCA9406) has its own bypass capacitor, by choice
(2026-10-18): the comparator only gates the regulator's enable, and the
TCA9406 circuit is the one already proven on the dongle. Don't flag these
two in a decoupling review.

## Decoupling on VGG and VREG_AVDD (internal card)

The GreenPAKs (`U3`, `U9`) each get one 100nF cap, at `VDD` (pin 1), and
none at `VDD2` (pin 14), by choice (2026-10-19). The SLG46826 datasheet asks
only for "Capacitor Value at VDD" of at least 0.1uF (Recommended Operating
Conditions) and says nothing about a capacitor on `VDD2`. On this board
`VDD2` is tied to `VDD` by a very short trace. The SRAM (`U2`) gets two
(`C30`, `C32`); `C28` was dropped.

`R29` (33R) with `C27` (4.7uF) filters `VREG_AVDD` from `+3V3`, kept by
choice (2026-10-19). Raspberry Pi's "Hardware design with RP2350" (Power
section) calls `VREG_AVDD` very sensitive to noise and recommends that RC
filter; it draws about 200uA, so `R29` drops about 7mV. The RP2350B dev
board used for prototyping has only 2.2uF to ground and works, but the card
follows the reference design. `FLG5` marks `VREG_AVDD` as driven for ERC
because it's fed only through `R29`.

## VREG_LX inductor (L2) orientation dot (internal card)

`L2`'s footprint (`Sharp-PC-Footprints:L_Abracon_AOTA-B201610`) marks pad 1
with a silkscreen dot, and on these boards pad 1 is `DVDD` (the regulator's
output). That's the side Raspberry Pi marks: in their
`RPI-RP2350A-MINIMAL_R4-S1` KiCad design, L1 (AOTA-B201610S3R3-101-T) has its
dot on pad 1 = `+1V1`, with pad 2 = `VREG_LX`. The RP2350 datasheet agrees
(Figure 28: dot on the "-" end, where the current leaves; Figure 26: the dotted
terminal runs to C_OUT/V_OUT). Checked 2026-10-26. Don't move it to
`VREG_LX`.

The board is being built with an unmarked substitute, Changjiang
FTC252010D3R3MBCA (JLC has no Abracon part), on the existing pads, by choice.
With no marking, orientation can't be controlled. The user's working RP2350B
dev board uses an unmarked inductor too.

## microSD socket: symbol numbering and shell (both boards)

Both boards use KiCad's `Connector:SD_Card_Device` (a full-size SD card
symbol) on the Molex 104031-0811 microSD footprint. KiCad joins them by
number, so the symbol's pin *names* are full-size SD names, while the nets
follow the real microSD pads: pad 1 DAT2 (own pull-up), pad 2 CD/DAT3 = CS,
pad 3 CMD = MOSI, 4 VDD, 5 CLK, 6 VSS, 7 DAT0 = MISO, 8 DAT1; pads 9/10 are
the card-detect switch. This wiring is proven on the dongle (after the
pad 1/2 rework, 2026-09-18). Trust the pad identity, not the symbol's pin
names ("VSS" on SD_MOSI is expected); ERC's power-pin warning on that pin is
the same quirk. Don't "fix" it by swapping symbols without checking every
pad.

The socket's shell (`SH` pads) is meant to be grounded, and it is: GND vias
sit in the `SH` pads. No symbol and footprint pair could be found that
shows the shield's ground connection correctly, so the `SH` pads stay
without a net and DRC will always flag those vias. On the More-RAM card
that's a clearance, a hole-clearance and a solder-mask-bridge error for each
of the three `SH` pads (2026-10-19). These are expected: don't "fix" them by
moving the vias off the shell, and don't count them as new problems in a
DRC review.

The vias are placed by hand after every autoroute (Freerouting can't know
the shell is ground). On the More-RAM card and its TSSOP-GreenPAK fork
(`PC1500-RP2354B-BLE-more-RAM-SOICGP`) the full expected DRC signature is:
`shorting_items` "nets GND and <no net>" (GND via vs J1 pad `SH`),
`hole_clearance` with actual 0 mm or nearly 0 mm, `solder_mask_bridge` and
`clearance` on the same via/pad pairs, and a `via_dangling` for a shell via
that touches no copper other than the shell. The vias sit at about
(155.32, 78.99), (155.58, 78.2) and (161.3, 79.0). Don't report any of these,
and don't suggest giving `SH` a net: it was tried and no symbol/footprint
pair does it. Some `SH` pads may also be given GND on the board by hand, which
shows up as schematic-parity "No corresponding pin found in schematic" for
J1 `SH`. That's expected too, and so is the fact that Update PCB from Schematic
clears it. Don't report it.

## BGM220S unconnected pins (internal card)

Per the BGM220S datasheet (Rev. 1.4, pin definitions): `DECOUPLE` (pin 14)
is internally decoupled and must be left disconnected; `VREG` (pin 21) is
the module's internal regulated supply, not for external circuitry -- also
left open. `ANT_OUT` (pin 40) drives the antenna loop that is part of the
project's `Silabs_BGM220S` footprint (a second copper pad numbered 40), so
in the schematic its net reaches only the module pin. All three are correct
as drawn.

## I2C pull-up values (dongle, added 2026-09-20 revision)

Goal: run I2C fast mode for reasonable throughput over the level-shifted
bridge to the GreenPAKs.

- **2K** on `VGG` (4.7V) -> `SDA_GP`/`SCL_GP` (`R11`/`R12`) -- the
  GreenPAK/level-shifter-B-side segment.
- **1.5K** on `3V3` -> `SDA`/`SCL` (`R13`/`R14`, at `U5`
  SC18IS602B pins 7/8) -- the MCU-side segment (`U1`, `U5`, `U8`'s
  A-side).

The internal card (RP2350B-BLE) may stay on slower I2C, and might split
out separate per-GreenPAK I2C connections instead of sharing one bridged
bus -- under consideration, not yet decided/implemented as of this
writing; revisit before assuming the dongle's jumper-bridge approach
applies there too.

## SRAM bank switching: the LH5801 decides (internal card)

The internal card's extra 64K of SRAM is reached through bus addresses
`0000H`-`3FFFH`. Card GP1 drives the high SRAM address lines (`U3`
IO7/8/9 -> `SRAM_A14`/`A15`/`A16`), so a bus access in that range lands
in the selected bank. Three GP1 virtual inputs select the bank
(`GP1_VI_SRAM_V16`/`V15`/`V14`, `RP2350/greenpak_i2c.h`):

- `000`: the base 16K
- `1bb`: bank `bb`
- `011`: the staging window onto the `C000H` copy

The MCU sets them over I2C. Card GP1's .gp6 is built and passes its bench
vectors and the full sweep (2026-10-16).

The MCU only switches banks; the LH5801 program decides when and which.
A program asks for a bank with a module command, and the MCU never
switches on its own. The reason: the bank is part of the LH5801's memory
map. Whatever runs in `0000H`-`3FFFH`, or keeps data or a stack there,
only works if that range doesn't change under it.

For a program that switches banks, this means its switching code, its
stack and anything it needs across a switch must live outside
`0000H`-`3FFFH`.

### The bank keywords (2026-11-09)

BASIC gets `BANK`, `BANKSUB` and `BANKRTN` (`RP2350/keywords.c`,
"Banked RAM"); machine code gets `BANK_RAW_ENTRY` at `8819H`, which
leaves BASIC alone. The board owner's choices:

- **A program per bank, pointers following.** `BANK n` saves BASIC's
  program start/end for the bank going out and puts back the one coming
  in, so each bank keeps its own program. The variables stay above
  `4000H`, shared.
- **The pointers are kept by the MCU**, in its config flash sector,
  written only when they change. The ROM doesn't trust them blindly: the
  end must hold the `FFH` after the last line, or the bank's lines are
  walked from the start to find it, and a bank with no program becomes an
  empty one. So a lost table never loses a program.
- **`BANKSUB`/`BANKRTN` instead of `BANK` inside a program.** A plain
  switch would pull the running program out from under the interpreter.
  `BANKSUB` jumps with BASIC's own `GOTO` (line numbers and labels both),
  run from `:GOTO target` written to the display buffer's last 16 bytes.
  The current line is set to 65279 first, so `GOTO` searches the new
  bank's program from its top. The return (statement, line, FOR/GOSUB
  stack pointers, ON ERROR) is kept in the MCU's RAM. While one is
  pending, the MCU sleeps in DORMANT, which keeps RAM, never in POWMAN.
- **No second keyword for raw switching.** BASIC users want the pointers
  to follow. C and assembly use the ROM entry point.

### Comparison with the PC-1600 (2026-11-10)

The PC-1600's BANKSET, BANKREAD and BANKCALL are Z80 IOCS routines, not
BASIC keywords (`O:\PC1600TechnicalReference.pdf` §3.12.3). The board
owner chose to keep our names and calls as they are. The two are close:

| PC-1600 | Ours |
|---|---|
| BANKSET `0190H`: A = bank, B = page 1-3; CF = bad page | `BANK_RAW` `8819H`: A = bank; CF = failure. One window (`0000H`), so no page argument. C: `bank_select()` |
| BANKREAD `0193H`: B = page in, A = bank out | `BANK_RAW` with A = `FFH`. C: `bank_current()` |
| BANKCALL `019FH` (A' = bank, HL' = address); BANKCALL2 = `RST 20H` + bank and address inline | SDCC's `___sdcc_bcall` with `.dw f` / `.db bank` inline |
| BANKJUMP `019CH` | none (not needed) |

PC-1600 BASIC has nothing like `BANK` or `BANKSUB`. Its interpreter loads
one program across the banks in a set order and follows it without the
program knowing (§3.12.2). Our program-per-bank model is a deliberate
difference.

PC-1600 BASIC does reach other banks directly, with `PEEK #(b,a)`,
`POKE #b,a,...` and `CALL #b,a[,var]` (§2.2). That syntax can't be copied:
on the PC-1500, `PEEK#` and `POKE#` already mean ME1. If direct bank access
from BASIC is added later, it should be new keywords that take the same
arguments.

## The BLE server's folders (2026-11-13)

The BL file keywords work in the host app's shared folder as the SD
keywords work on the card: `BLLS`, `BLCD`, `BLPWD`, `BLMKDIR`, `BLRMDIR`,
`BLRM`, `BLCP`, `BLMV`, and `BLLOAD` with no name browses. The wire side is
in `RP2350/BLE_PROTOCOL.md` ("Host folders"). The board owner chose:

- **Names follow the host's rules, not the card's.** BL names skip the
  8.3 check and keep their case, so a long or mixed-case host name can be
  listed, loaded and removed. The host refuses what its file system can't
  store (`ERR IO`). BLSAVE/BLLOAD changed with them: they used to go
  through the SD name check and be upper-cased.
- **The host keeps the current directory**, one per paired PC-1500 (by
  its link `id`), for as long as the app runs, so a reconnect carries on in
  the same place. The MCU keeps none, which is also why a bare `BLSAVE`
  asks the host for its current directory (`PWD`) to remember a full path.
- **The SD-style set, less two.** No `BLDF` (Dart has no portable
  free-space call) and no `BLOPEN` channels for now.

Two smaller choices: a BL folder keyword that fails raises ERROR 40,
unlike `SDCD`/`SDMKDIR`/`SDRMDIR`, which say nothing, because a link can
fail in ways a card can't. And `BLLOAD`'s browse loads the pick by its full
name, kept by keywords.c, since a listing record shows only 16 characters.

## SDLOAD and BLLOAD without M look at the file (2026-11-16)

Without `M`, `SDLOAD` and `BLLOAD` (browse or named) load a file as what
it is: BASIC when all of it is BASIC's own line layout ending in `FFH`
(TRM sec.5-3-5), otherwise M by its header. Before, they always loaded
BASIC, and an M file loaded without `M` came in as garbage.

- **No new header or file format.** The files are what the PC-1500 and
  this module have always written; the decision is made from their
  contents, so old files work too.
- **No ROM change.** The card's check is in the MCU (`keywords.c`
  `file_is_basic()`): it reads the file through once, then opens it again
  for the load. Over BLE the server already sends a `kind` with the file,
  which the app now fills in by the same rule.
- **`M` is unchanged**: `M` still forces an M load (the header's address)
  and `M name,addr` an address of your own, so raw memory saved with
  `SDSAVE M` (a ROM image, say) loads exactly as before.
- **Why the whole file**: an M file's 4-byte header can't be told from a
  BASIC line's first bytes, but raw bytes that chain into valid lines all
  the way to an `FFH` exactly at the end of the file aren't a realistic
  case.

## Printing on the host, and debug text to it (2026-11-14)

`BLPRTC` and `BLPRTP` have the host app print its console or its plotter
paper, `BLCLP` clears the paper, and `MCONF BLDEBUG=1` sends
the module's serial debug output and MLOG lines to a Debug pane in the app.
The wire side is in `RP2350/BLE_PROTOCOL.md` ("Paper", "Debug text"). The
board owner chose:

- **The printer comes from the app's Settings, with no dialog** (the
  system's default printer if none is set), so a running program can print
  with nobody at the host. Android can't print without its dialog, so there
  it opens.
- **The plotter paper prints at actual size by default** (the 58 mm roll
  down the page, onto more pages as needed), or scaled to the page's width,
  a setting.
- **BLDEBUG is an MCONF setting**, kept across resets like `BLDISP`, and
  its text has its own pane, apart from the console and the app's log.
  Only MCONF sets it, as with `BLDISP`: a `BLDEBUG ON/OFF` keyword setting
  the same thing was dropped (2026-11-15) as confusing to have both.
- **The app shows its panes as tabs on a wide screen too** (2026-11-15):
  Screen, Console, Debug and Log side by side left Console and Debug too
  small to use.
- **None of it goes to the emulator.** The emulator, as a server, answers
  PAPER and DEBUG with UNSUPPORTED; DEBUG is asked with an empty frame
  first on each link, so a peer that refuses it is sent no text at all.

Smaller choices: the app answers PAPER once the job has started, not once
it's printed, so the PC-1500 doesn't wait on the printer (the link's
answer timeout is 5 s), and "nothing to print" is not an error. Debug text
goes out between commands, as the screen mirror does, so it never delays a
keyword; what doesn't fit its 16 KB buffer is dropped and counted in a
"[n bytes dropped]" line, placed where the gap is. (2026-11-16: it was
4 KB with the notice first, and an SD card's start-up trace -- each ACMD41
retry's raw bytes, now quiet -- filled it, cutting off the lines that
mattered and making the text after the notice look like what was lost.)

## ROMRPLC STAGERAM: the base ROM from the card's SRAM (2026-11-17)

STAGERAM serves a replacement base ROM (C000H-FFFFH) from a copy in the
card's SRAM, so the PC-1500 needs nothing from the MCU and the MCU may
sleep. STAGEMCU stays as it was: the MCU serves it, and never sleeps.

- **The copy is made by the LH5801, through the staging window.** The MCU
  can't write the SRAM. GP1's V16-V14 = 011 shows the SRAM's C000H copy at
  bus 0000H-3FFFH; the ROM's COPY_OUT writes the image there 1K at a time,
  COPY_IN reads all of it back, and the MCU compares it with the image
  before anything is switched. The bank that was in is put back either way.
  Writes below 8000H don't need GP1's WE, which stays off, so the copy is
  write-protected once staged.
- **Switching** happens in APPLY, while the ROM waits at 8800H+ with
  interrupts off, then the PC-1500 resets: BASE_ROM_STAGED on GP2 (VI 3:
  no TRIG_RD for C000H-FFFFH) and GP1 (VI 5: the SRAM answers there), then
  ROM_REPLACEMENT on GP2 (VI 2). GP2 pulls INHIBIT low for
  `REPLACE & (MCU_READY | STAGED)`, so a staged ROM doesn't need the MCU.
- **The state lives on VGG** (both GreenPAKs and the SRAM): through the
  PC-1500 being switched off, it serves from the first fetch with the MCU
  unpowered. Card or batteries out: the GreenPAKs reload their NVM
  defaults (all 0) and the SRAM is lost together -- the flags and the copy
  can't part.
- **Boot reads the GreenPAKs and never switches a ROM on.** Both STAGED
  set: left alone (the PC-1500 may be running the copy). One of them: no
  ROM or two ROMs at C000H-FFFFH, so all off and logged. V16-V14 001-011
  at boot is a copy cut short: back to bank 0, logged.
- **MCU_READY stays in TRIG_RD's base-ROM term** (`REPLACE & MCU_READY &
  !STAGED`): with REPLACE kept through power-off in STAGEMCU, the MCU is
  unpowered or still starting when the PC-1500 runs its own ROM, and a
  trigger then would drive GPIO30 of an unpowered chip, or let the bus PIO
  answer against the PC-1500's ROM.
- INHIBIT is GP2's on the card and on the prototype; GP1 never drives it
  (the provisional GP1 VI 6 writes are gone).

## MCU log entries up to 80 characters, viewed in HELP's viewer (2026-11-18)

- A log message may be 80 characters, a BASIC line's length; it was 23,
  one display line after "W: ", which cut off the end of real messages.
- An entry is a 32-byte record holding its first 29 characters, then 0-2
  MORE records of 31, always in the same flash sector. Records stay 32
  bytes, so short entries cost what they did, and a log written by older
  firmware reads unchanged: no fresh log, nothing migrated. If the power
  goes between the records, the entry reads up to what was written.
- MLOG VIEW uses HELP's viewer (help.c, TERM's window): Up/Down step
  through the entries, newest first, then the count; Left/Right scroll an
  entry. The ROM's listing browser stays for SDLS and the pickers; it has
  no horizontal scrolling, and a listing holds only 66 rows, while the
  viewer reaches every entry.

## BLGET name and BLPUT SD copy in 4 KB steps (2026-11-18)

- The MCU copies between the card and the link 4 KB per keyword step,
  then returns a POLL showing "BLGET: 40960/87040" (or "BLPUT: n BYTES",
  the card file's size not being asked for). All in one step, an 85 KB
  BLGET from the app outran the MCU's 30 s command watchdog and ended in
  ERROR 1, though the file had arrived.
- 4 KB is about 2 s over BLE: the line moves often enough to show it's
  alive, and the step stays far inside the watchdog at any link speed.
- FILE_GET returns the file's size, as OFFER_GET does, for the total.
- BREAK during the copy abandons the transfer; BLGET then removes the
  part-file, as it now does when a transfer fails.

## STSAVE ALL: the card's banks too (2026-11-19)

- **An option, the board owner's choice**: plain `STSAVE` keeps 0000H-7FFFH
  as before; `STSAVE ALL`, on the card, adds the four banks besides the
  one in 0000H-3FFFH and each bank's BASIC pointers. `STLOAD` restores
  whichever kind the save is (a flag in its header), so it needs no option.
- **Their own 64K store** (`EXP_STORE_SLOT_STBANKS`, card only): the store
  commands' 16-bit offsets can't reach past 64K in one slot. It sits below
  the FL store; the log ring moved down 64K, which the card's 2 MB has
  room for (ECUPDATE's staging still fits).
- **Through the LH5801**, as all of STSAVE: the MCU can't read the SRAM,
  so each bank is switched into 0000H-3FFFH and copied 1K at a time, and
  the bank that was in is put back -- after a failure too. That is 64 more
  copies each way, so ALL takes about three times as long.
- `STLOAD` of an ALL save ends with the bank that was in at the save, its
  0000H-3FFFH written last with the rest of 0000H-7FFFH.

## ECUPDATE: new firmware from the SD card (2026-11-19)

`ECUPDATE "file"` (or `ECUPDATE` alone, to browse) installs new MCU
firmware from an update file on the card, on all three boards. The board
owner chose:

- **SD only, no BLE.** Everyone has a card in the module or the card.
- **A staged copy, not two A/B slots.** The RP2350's boot ROM can run two
  image slots with a fallback ("try before you buy"), but that needs a
  partition table flashed over USB once on every board, and every store at
  the top of flash rechecked against its address translation. Instead the
  new image goes into free flash first, and only then over the running one.
  If the power goes during that last copy (a few seconds), the board needs
  BOOTSEL over USB, as every update does today; that small risk was
  accepted.
- **Its own file format** (`RP2350/fw_update.h`): a 64-byte header (board,
  version, the image's length and CRC-32, the header's own CRC-32), then
  the build's `.bin`. A `.uf2` has neither a board nor a whole-file check,
  and the three boards each need their own image. The build writes
  `ECCARD.ECU`, `ECPICO2W.ECU` or `ECPLUSW.ECU` next to the `.uf2`
  (`RP2350/tools/make_ecu.py`); the version is the one ECVER shows, read
  from rom.asm, so there is one place to change it.
- **The file says what it is before anything happens**: "CARD FW 0.19.
  PROCEED?", and anything but Y cancels. A file for another board is
  refused ("ECUPDATE: FOR PICO 2 W").

How it runs:

1. **Stage**, 16 KB per keyword step with "ECUPDATE: n/size" between (the
   command watchdog, as BLGET's steps). The copy goes above both the
   running image and the new one's end, and below the log ring; the
   stores above it are never touched. A too-big MCONF LOGSIZE can leave
   no room ("ECUPDATE: LOGSIZE TOO BIG"). BREAK stops it, harmlessly.
   Over the dongle's SD bridge (~12 KB/s) an 850 KB image takes 1-2
   minutes; the bridge only makes it slow, since a read error stops the
   staging with the running firmware untouched.
2. **Check**: what was read and what now sits in flash, each against the
   header's CRC-32.
3. **Install**, while the ROM waits in REBOOT with interrupts off, as for
   ECINIT: the module ROM back on the MCU, an MCU-served ROMRPLC base ROM
   switched off (a STAGERAM one needs no MCU and stays), then a copier
   running from RAM -- core0 parked by flash_safe_execute's lockout --
   copies the staged image over the running one a 64K block at a time,
   checks each, writes the ROM's SUCCESS itself and restarts the chip. It
   never returns to flash code. The PC-1500 resets and the new firmware
   serves its own module ROM (AUTOSTAGE re-stages it).

## The GP* keywords: the spare GPIOs (2026-12-09)

`GPOUT`, `GPIN`, `GPPULL`, `GPADC`, `GPPWM`, `GPLS` (`RP2350/gpio_user.h`).
The board owner's choices, 2026-12-03:

- **Raw GPIO numbers**, matching the card's TP labels and the datasheet,
  checked against a per-board list in `gpio_user.c`: the Pico 2 W dongle's
  GP28; the Plus-W's GPIO24-35, 42 and 43-45; the card's GPIO26 and 44-47.
  No made-up pin numbering to translate.
- **ERROR 19** (the CE-150's "out of range", keywords.c `ERR_RANGE`) for a
  pin not on the list, a listed pin taken right now, a value out of range,
  `GPADC` on a pin with no ADC, or a PWM frequency the slice's other pin
  runs differently. ERROR 1 for a missing argument or a string, as every
  keyword.
- **A taken pin is refused, and let go when it becomes taken.** The
  dongle's header pin 34 (GP28, GPIO42 on the Plus-W) is the SD bridge's
  INT under MCONF BRIDGEINT (on by default) and the screen trigger under
  BLDISP; with either on it's taken, and `GPLS` says by which. Setting
  either one gives the pin back as an input, with the pull its owner uses.
- **Sleep**: a running PWM keeps the MCU awake, because DORMANT stops its
  clock. A driven output or a pull limits sleep to DORMANT, which keeps
  the pins; POWMAN's restart would leave them inputs. Input and ADC pins
  don't affect sleep. A cold MCU start (a PC-1500 power cycle) leaves
  every pin an input.
- **A slice clash is an error, not a silent retune.** The two channels of
  a PWM slice share its counter, so a second pin on the slice must use the
  first one's frequency. On the Plus-W, GPIO34, 35, 42 and 43 all share
  slice 9, and 34 and 42 are the same channel: one of each such pair at a
  time.
- **PWM range 10-100000 Hz, duty in hundredths of a percent**: below ~9 Hz
  the 16-bit counter with the largest divider can't go slow enough at
  150 MHz; above 100 kHz the duty's steps get coarse.
- **GPIN/GPADC are functions** (E173/E174, the low bytes of BASIC's ATN and
  COS: one argument), as SDEOF. A pin read by `GPIN` becomes an input,
  keeping its pull (the plan, 2026-12-03).

## Program files in the CE-158's format (2026-12-30)

`SDSAVE`, `BLSAVE` and `BLPUT` write what a PC-1500 sends through a CE-158
with `SETDEV CO` and `CSAVE` or `CSAVE M`: a 27-byte header (type, `COM`,
name, load address, length - 1, start address), then the bytes, without
BASIC's final `FFH`. `SDLOAD`, `BLLOAD` and `BLGET` read them. The PC-1500
build tools (SDCC's `build-lh5801.sh`, the VS Code extension, ZIP's
`build.ps1`) write the same header. `RP2350/ce158_file.h` has the layout.

- **Why**: a user's CE-158 files, given to `SDLOAD`, were taken for M files
  with the 4-byte header this module wrote, so their first four bytes
  became a load address of 0140H or 0142H and a CALL to 434FH ("CO"): a
  crash. The CE-158's format says what a file is and how long it is.
- **Old files still load.** The header is looked for first; without it the
  file is read by the rules above, from its first byte. Firmware before
  this can't read the new files.
- **No ROM change.** The ROM's LOAD reads until it gets 0 bytes and its
  SAVE takes an address range, so the MCU does the rest:
  `READ_FROM_SD_FILE`'s bytes stop at the header's length and BASIC's `FFH`
  is added there.
- **The header decides**, not `M` or a BLE peer's kind: a BASIC file loads
  as BASIC even with `SDLOAD M`. `M name,addr` loads any file's bytes at
  `addr`, without the header and without a CALL.
- **A file shorter than its header says** is ERROR 40. `SDLOAD` without `M`
  checks before loading anything over the program; `SDLOAD M` and `BLLOAD`
  find out at the end, and don't CALL.
- **Reserve memory (41H) and variables (48H)** are ERROR 40: nothing here
  loads them.
- **SDLOAD CALLs, the CE-158 jumps.** `CLOAD M` jumps to the start address,
  with no return address on the stack, so a program that ends in `RTN` (C's
  `main()` returning, say) works from `SDLOAD M` but can't return to BASIC
  when a CE-158 loads and starts it.
- **`--banks=card`'s one file for all banks** keeps its own format (`FFH`
  `B`): a CE-158 file holds one piece of memory.
- **A program with no lines** is saved as before, a lone `FFH`: the format
  has no way to write a length of 0.
