/* ce158_file.c -- see ce158_file.h. */
#include "ce158_file.h"

#include <string.h>

#include "pc_exp.h"

static uint16_t be(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void put_be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

bool ce158_parse(const uint8_t *h, ce158_header_t *out) {
    if (h[0] != 0x01 || memcmp(h + 2, "COM", 3) != 0) return false;
    if (h[1] != CE158_BASIC && h[1] != CE158_RESERVE && h[1] != CE158_MACHINE && h[1] != CE158_VARIABLES)
        return false;
    out->type = h[1];
    out->load = be(h + 0x15);
    out->length = (uint32_t)be(h + 0x17) + 1u;
    out->last = be(h + 0x19);
    return true;
}

void ce158_build(uint8_t *h, const ce158_header_t *in, const uint8_t *name, uint8_t name_len) {
    uint8_t from = 0, to = name_len, i;
    for (i = 0; i < name_len; i++)
        if (name[i] == '/' || name[i] == '\\') from = (uint8_t)(i + 1);
    for (i = (uint8_t)(from + 1); i < name_len; i++)
        if (name[i] == '.') to = i;
    memset(h, 0, CE158_HEADER_LEN);
    h[0] = 0x01;
    h[1] = in->type;
    memcpy(h + 2, "COM", 3);
    if (to > from) memcpy(h + 5, name + from, (size_t)(to - from > CE158_NAME_LEN ? CE158_NAME_LEN : to - from));
    put_be(h + 0x15, in->load);
    put_be(h + 0x17, (uint16_t)(in->length - 1u));
    put_be(h + 0x19, in->last);
}

static struct {
    uint8_t held[CE158_HEADER_LEN];
    uint16_t held_at, held_n;
    bool at_end;  /* nothing in the file after held[] */
    bool limited, add_ff, drained, ended_early;
    uint8_t last; /* the last byte handed on */
    uint32_t left;
} load;

void ce158_load_reset(void) { memset(&load, 0, sizeof load); }

void ce158_load_unread(const uint8_t *bytes, uint16_t n, bool at_end) {
    ce158_load_reset();
    memcpy(load.held, bytes, n);
    load.held_n = n;
    load.at_end = at_end;
}

void ce158_load_limit(uint32_t length, bool add_ff) {
    ce158_load_reset();
    load.limited = true;
    load.left = length;
    load.add_ff = add_ff;
}

static uint8_t limited_read(uint8_t *data, uint8_t *length_port, ce158_raw_fn raw, void *ctx) {
    uint16_t want = be(length_port), got;
    uint8_t status;
    if (load.left > 0) {
        if (want > load.left) put_be(length_port, (uint16_t)load.left);
        status = raw(ctx);
        if (status != EXP_STATUS_SUCCESS) return status;
        got = be(length_port);
        if (got == 0) {
            load.ended_early = true;
            load.left = 0;
            load.drained = true;
            load.add_ff = false;
            return status;
        }
        load.left -= got;
        load.last = data[got - 1];
        return status;
    }
    /* Anything after it is read and dropped: a BLE transfer has to be read
     * to its end before CLOSE. */
    while (!load.drained) {
        put_be(length_port, EXP_MAX_TRANSFER_LEN);
        status = raw(ctx);
        if (status != EXP_STATUS_SUCCESS) return status;
        load.drained = be(length_port) == 0;
    }
    if (load.add_ff && load.last != 0xFF) {
        data[0] = 0xFF;
        put_be(length_port, 1);
    } else {
        put_be(length_port, 0);
    }
    load.add_ff = false;
    return EXP_STATUS_SUCCESS;
}

uint8_t ce158_load_read(uint8_t *data, uint8_t *length_port, ce158_raw_fn raw, void *ctx) {
    uint16_t want = be(length_port), n, got = 0;
    uint8_t status = EXP_STATUS_SUCCESS;
    if (load.limited) return limited_read(data, length_port, raw, ctx);
    n = (uint16_t)(load.held_n - load.held_at);
    if (n > want) n = want;
    if (n == want && want > 0) { /* all of it from what's held */
        memcpy(data, load.held + load.held_at, n);
        load.held_at = (uint16_t)(load.held_at + n);
        return status; /* the count is what was wanted */
    }
    if (!load.at_end) {
        if (n > 0) put_be(length_port, (uint16_t)(want - n));
        status = raw(ctx);
        if (status != EXP_STATUS_SUCCESS) return status;
        got = be(length_port);
    }
    if (n > 0) {
        memmove(data + n, data, got);
        memcpy(data, load.held + load.held_at, n);
        load.held_at = (uint16_t)(load.held_at + n);
    }
    put_be(length_port, (uint16_t)(n + got));
    return status;
}

bool ce158_load_end(void) {
    bool whole = !load.ended_early;
    ce158_load_reset();
    return whole;
}
