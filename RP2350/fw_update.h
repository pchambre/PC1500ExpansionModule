/* fw_update.h -- ECUPDATE's update file (2026-11-19): a 64-byte header,
 * then the firmware image exactly as the build's .bin has it (it runs from
 * the start of flash). tools/make_ecu.py writes it after each build, as
 * ECCARD.ECU, ECPICO2W.ECU or ECPLUSW.ECU.
 *
 * Header, little-endian:
 *    0  magic "PC15ECU" 1AH
 *    8  format (1), u16;  10  header size (64), u16
 *   12  board (FW_BOARD_*), u8; 13-15 zero
 *   16  version, 8 characters NUL-padded: the ECVER text's, "0.19"
 *   24  the image's length, u32
 *   28  the image's CRC-32, u32 (CRC-32/ISO-HDLC, as zlib.crc32)
 *   32-59 zero
 *   60  the CRC-32 of bytes 0-59, u32
 *
 * Portable: the firmware (monitor.c) and pc1500emu's ExpansionMock both
 * build it. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FW_HEADER_SIZE 64u
#define FW_FORMAT 1u
#define FW_VERSION_LEN 8u

/* Which board an image is for -- each needs its own. */
#define FW_BOARD_PICO2W 1 /* the Pico 2 W dongle */
#define FW_BOARD_PLUSW 2  /* the dongle on a RP2350B-Plus-W */
#define FW_BOARD_CARD 3   /* the internal card (RP2354B) */

typedef struct {
    uint8_t board;
    char version[FW_VERSION_LEN + 1]; /* NUL-terminated */
    uint32_t image_len;
    uint32_t image_crc;
} fw_header_t;

/* A header as the file has it: false unless the magic, format, size, header
 * CRC and version are all good. Doesn't look at the board. */
bool fw_header_parse(const uint8_t h[FW_HEADER_SIZE], fw_header_t *out);

/* CRC-32/ISO-HDLC, carried on: fw_crc32(0, ...) to start, then the result
 * back in for the next piece. */
uint32_t fw_crc32(uint32_t crc, const void *data, size_t len);

/* The board's name for the LCD ("CARD", "PICO 2 W", "PLUS-W"), "?" for an
 * unknown one. */
const char *fw_board_name(uint8_t board);

#ifdef __cplusplus
}
#endif
