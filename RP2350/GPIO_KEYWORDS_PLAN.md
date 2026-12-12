# GPIO keywords (GP*): digital and analog I/O on the spare GPIOs

**Status 2026-12-09: implemented (ECVER 0.20), built for all three boards, emulator-tested
(testGpioKeywords, testGpioKeywordsCard, testGpioSleep); not yet on hardware.** Differences
from the plan below: the pin lists live in `gpio_user.c` (shared with pc1500emu's mock), not
the board headers; the pico-sdk side is `gpio_user_hw.c`; the commands are 0x95 GPIO,
0x96 FN_GPIN, 0x97 FN_GPADC; PWM is limited to 10-100000 Hz.

## Context
Each board has a few RP2350 GPIOs that nothing uses. BASIC programs should be able to use
them for digital in/out, analog in (the ADC) and "analog out" (PWM -- the RP2350 has no
DAC; an RC filter makes a voltage). Decisions are the user's, 2026-12-03.

## The keywords
| Keyword | Kind | Does |
|---|---|---|
| `GPOUT pin,v` | statement | pin an output, driven 0 or 1 (any non-zero = 1) |
| `X=GPIN(pin)` | function, 1 arg | pin an input (pull kept), reads 0/1 |
| `GPPULL pin,m` | statement | 0 none, 1 up, 2 down |
| `V=GPADC(pin)` | function, 1 arg | 12-bit reading 0-4095 (3.3 V full scale); ADC pins only |
| `GPPWM pin,duty[,freq]` | statement | duty 0-100 % (decimals allowed), freq Hz (default 1000); duty 0 = off, pin back to input |
| `GPLS` | statement | this board's pins: mode, level/duty, and "taken" (with why) |

- Pins are raw GPIO numbers (match the card's TP labels and the datasheet).
- Errors: **ERROR 19** (keywords.c `ERR_RANGE`, the CE-150's "out of range") for a GPIO not
  on the board's list, a listed pin taken right now, a value/duty/freq out of range, GPADC
  on a non-ADC pin, or a PWM frequency that clashes with the slice partner's. ERROR 1 for a
  missing or string argument.
- A cold MCU start (PC-1500 power cycle) leaves every pin an input: documented.
- Warning in docs/HELP: 3.3 V I/O; ADC pins are not 5 V tolerant.

## Pins per board (allow-list, in the board headers)
- **Pico 2 W dongle** (`board_pins_dongle.h`): GP28 (ADC2). Taken while MCONF BRIDGEINT=1
  (SD bridge INT) or BLDISP=1 (screen trigger) -- both share header J3 pin 1.
- **Plus-W dongle** (`PC1500_BOARD_PLUSW`, Waveshare pinout from the user's saved page):
  GPIO24-35 and GPIO43-45 on the bottom pads (43-45 = ADC3-5); GPIO42 on header pin 34
  (ADC2, taken under the same BRIDGEINT/BLDISP rule).
- **Card** (`board_pins_card.h`, from the schematic netlist): GPIO26 (TP5, digital only),
  GPIO44-47 (TP6/TP7/TP4/TP8, ADC4-7).
- Table form: `{gpio, adc_channel or -1}` as `USER_GPIO_PINS`, plus a "shared with
  BRIDGEINT/BLDISP" flag for PIN_DONGLE_HEADER_34.

## Implementation
1. **pc_exp.h**: `EXP_COMMAND_GPIO` (one command, sub-op in W[0]: OUT/IN/PULL/PWM/ADC/LIST),
   `EXP_COMMAND_FN_GPIN`, `EXP_COMMAND_FN_GPADC` -- pick free codes by listing every
   `EXP_COMMAND_*` first.
2. **RP2350/gpio_user.c/.h** (new, portable like `fl_store.c`): pin state table, allow-list
   checks, slice-frequency clash check, the HAL as callbacks (gpio set/get/pull, adc read,
   pwm config) so pc1500emu's ExpansionMock compiles it with a simulated pin model.
   Firmware HAL: pico-sdk `hardware_gpio`, `hardware_adc` (`adc_gpio_init`,
   `adc_select_input`), `hardware_pwm` (clkdiv/wrap from freq). Add `hardware_adc` and
   `hardware_pwm` to RP2350/CMakeLists.txt. Nothing in the firmware uses the ADC or PWM yet.
3. **monitor.c**: a `case EXP_COMMAND_GPIO` in the dispatch (no case = ERROR 40, see
   reference_monitor_dispatch_new_commands). Sleep gate beside ROMRPLC/screen_watching
   (~line 4516): any PWM running -> `g_sleep_requested = false`; any driven output or pull
   -> `powman_delay = 0xFFFF` (DORMANT only, as the BLE link does).
4. **keywords.c**: KW ids (statements E1E3-E1E6 for GPOUT/GPPULL/GPPWM/GPLS; functions
   E173/E174 for GPIN/GPADC -- check every `KW_*` and the CE-150 low bytes B5-BC, C0-C6
   first). Parse with `num_arg()` (ERROR 1/19), then `run(EXP_COMMAND_GPIO)`. Functions in
   `kw_function()` like `sdeof_value()` (`to_uint`, `int_to_decimal`). Add all six to
   `kModuleTokens` (BLLIST). GPLS prints like FLLS.
5. **rom.asm**: a G chain entry set after GRAPH/GLCURSOR (no name a prefix of another; the
   G index slot already points at GRAPH, so marker bit 4 stays on GRAPH only). Statements ->
   `KW_START`; `GPIN_FN`/`GPADC_FN` -> `FN_CALL` with their EXP_COMMAND_FN_*. ~2.2K ROM free
   (code ends 9720H). Regenerate MEMORY_MAP_8000_9FFF.md from rom.rst.
6. **help.c**: an entry per keyword (with the 3.3 V note).
7. **ECVER**: bump the minor (0.19 -> 0.20; check the ECUPDATE work hasn't already).
8. **DESIGN_DECISIONS.md**: raw GPIO numbers, ERROR 19, the sleep rule, slice clash = error.
9. **pc1500emu**: ExpansionMock links gpio_user.c with a simulated HAL (set input levels/ADC
   values, read outputs/PWM); refresh the expansion ROM in pc1500emu\expansion.

## Verification
- pc1500emu `tests/expansion_keyword_test.cpp`, new `testGpioKeywords` (26K RAM fixture):
  GPOUT then the mock's pin level; GPIN with a mock input level; GPPULL; GPADC with a mock
  value; GPPWM duty/freq and its slice clash (ERROR 19); a non-listed pin and a non-ADC GPADC
  -> ERROR 19; a string -> ERROR 1; GPLS output; sleep: PWM blocks it, an output caps at
  DORMANT (`setSleepEmulation`). Run the full suite, including testCe150Plotter (low-byte
  collisions).
- Build all three: `build`, `build-plusw`, `build-card`.
- Hardware: card first (TP6-TP8): LED on GPOUT, a pot on GPADC, a scope/LED on GPPWM,
  readings across a DORMANT sleep; then the Plus-W pads; then the Pico 2 W GP28 with
  BRIDGEINT=0.
