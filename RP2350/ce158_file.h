/* ce158_file.h -- program files in the CE-158's format (2026-12-30).
 *
 * What the PC-1500 sends through a CE-158 with SETDEV CO and CSAVE or CSAVE
 * M: a 27-byte header, then the bytes. SDSAVE, BLSAVE and BLPUT write it,
 * and SDLOAD, BLLOAD and BLGET read it or the format they wrote before it
 * (BASIC's bytes with no header; M's [load][call]). High byte first:
 *
 *   00     01H
 *   01     type: 40H BASIC, 42H machine code (41H reserve memory, 48H
 *          variables: neither is loaded here)
 *   02-04  "COM"
 *   05-14  the name, filled up with 00H
 *   15-16  load address (BASIC: of the machine that saved it; not used)
 *   17-18  length - 1
 *   19-1A  machine code: the address to start at, FFFFH = none. BASIC: the
 *          address after the last byte
 *
 * A BASIC program's FFH after its last line isn't in the file: the loader
 * adds it.
 *
 * keywords.c recognizes the header as a load starts. READ_FROM_SD_FILE's
 * bytes then pass through ce158_load_read(), which stops at the header's
 * length, adds the FFH, and gives back the bytes looked at when there was
 * no header; so the ROM's LOAD is the same for either format.
 *
 * Portable C, no Pico SDK: pc1500emu compiles it too. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CE158_HEADER_LEN 27
#define CE158_NAME_LEN 16
#define CE158_BASIC 0x40
#define CE158_RESERVE 0x41
#define CE158_MACHINE 0x42
#define CE158_VARIABLES 0x48
#define CE158_NO_START 0xFFFF

typedef struct {
    uint8_t type;
    uint16_t load;
    uint32_t length; /* bytes after the header */
    uint16_t last;   /* 19-1A */
} ce158_header_t;

/* Is it one? CE158_HEADER_LEN bytes at `h`; fills in `out` if so. */
bool ce158_parse(const uint8_t *h, ce158_header_t *out);

/* Writes CE158_HEADER_LEN bytes at `h`. `name` (any path) goes in without
 * its directories and extension, cut to 16 characters. */
void ce158_build(uint8_t *h, const ce158_header_t *in, const uint8_t *name, uint8_t name_len);

/* ---- a load's bytes ---- */

/* Nothing held back, no limit: READ_FROM_SD_FILE as it is. */
void ce158_load_reset(void);

/* `n` bytes read off the front, to be read again; `at_end`: the file has
 * no more after them. */
void ce158_load_unread(const uint8_t *bytes, uint16_t n, bool at_end);

/* From here the file is `length` bytes; `add_ff`: and then an FFH. */
void ce158_load_limit(uint32_t length, bool add_ff);

/* READ_FROM_SD_FILE: the byte count wanted at `length_port`, big-endian,
 * the count read there after, and the bytes at `data`. `raw` is the read
 * itself, of the card or the BLE peer, in the same terms. */
typedef uint8_t (*ce158_raw_fn)(void *ctx);
uint8_t ce158_load_read(uint8_t *data, uint8_t *length_port, ce158_raw_fn raw, void *ctx);

/* CLOSE_SD_FILE: resets; false if the file ended before the limit. */
bool ce158_load_end(void);

#ifdef __cplusplus
}
#endif
