/* fw_update.c -- see fw_update.h. */
#include "fw_update.h"

#include <string.h>

static const uint8_t kMagic[8] = {'P', 'C', '1', '5', 'E', 'C', 'U', 0x1A};

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* A nibble at a time: a 64-byte table, and still well under a second for a
 * whole image. */
uint32_t fw_crc32(uint32_t crc, const void *data, size_t len) {
    static const uint32_t kNibble[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu};
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ kNibble[crc & 15u];
        crc = (crc >> 4) ^ kNibble[crc & 15u];
    }
    return ~crc;
}

bool fw_header_parse(const uint8_t h[FW_HEADER_SIZE], fw_header_t *out) {
    if (memcmp(h, kMagic, sizeof kMagic) != 0) return false;
    if (le16(h + 8) != FW_FORMAT || le16(h + 10) != FW_HEADER_SIZE) return false;
    if (le32(h + 60) != fw_crc32(0, h, 60)) return false;
    memset(out, 0, sizeof *out);
    out->board = h[12];
    for (unsigned i = 0; i < FW_VERSION_LEN && h[16 + i]; i++) {
        if (h[16 + i] < 0x20 || h[16 + i] > 0x7E) return false;
        out->version[i] = (char)h[16 + i];
    }
    if (!out->version[0]) return false;
    out->image_len = le32(h + 24);
    out->image_crc = le32(h + 28);
    return out->image_len > 0;
}

const char *fw_board_name(uint8_t board) {
    switch (board) {
        case FW_BOARD_PICO2W: return "PICO 2 W";
        case FW_BOARD_PLUSW: return "PLUS-W";
        case FW_BOARD_CARD: return "CARD";
        default: return "?";
    }
}
