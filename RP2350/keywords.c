/* keywords.c -- see keywords.h.
 *
 * Each keyword's grammar and command sequence is what the LH5801 routines
 * in rom.asm used to do, moved here, with two changes (2026-09-25): every
 * keyword also works inside a running program, and its file names and
 * numbers are BASIC expressions ("X", F$, A*2, &4000) rather than only
 * literals.
 *
 * The statement: the ROM hands over the keyword's token and the bytes that
 * follow it, as BASIC stores them -- in DISP_BUFFER for a typed command, in
 * the program line for a running one. BASIC has already removed every
 * space outside quotes and tokenized its own keywords (detokenize() expands
 * those back); ':' or 0x0D ends the statement.
 *
 * Expressions: the MCU can't evaluate BASIC, so it asks the ROM to
 * (EXP_KW_ACTION_EVAL -- BASIC's own evaluator, which also says where the
 * expression ended). Parsing is replayed from the start after each
 * evaluation, with the results so far cached in order (expr()); every
 * keyword evaluates all of its expressions before it does anything with
 * side effects, so the replay is safe. SDPRINT is the exception: it writes
 * each value as it goes, so it evaluates them one at a time instead
 * (ST_PRINT_VALUE).
 *
 * A keyword either finishes in one EXP_COMMAND_KEYWORD (DONE, ERROR, SHOW
 * of a result, LOAD/SAVE/STAGE, which the ROM finishes by itself) or asks
 * the ROM for something only the LH5801 can do -- an evaluated expression,
 * a Y/N answer, a listing selection, a BASIC variable -- and picks up again
 * on EXP_COMMAND_KEYWORD_CONTINUE. `kw.step` says where.
 */
#include "keywords.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "basic_xlate.h"
#include "kbd_seq.h"
#include "mcu_config.h"
#include "pc_exp.h"
#include "ce158_file.h"
#include "fl_store.h"
#include "fw_update.h"
#include "gpio_user.h"
#include "help.h"
#include "plotter.h"
#include "screen.h"

#define W_LENGTH_PORT (EXP_LENGTH_PORT_PAGE * 256 + EXP_LENGTH_PORT_ADDRESS)
#define W_SCRATCH (EXP_SCRATCH_PAGE * 256)
#define W_ACTION (EXP_KW_ACTION_PAGE * 256 + EXP_KW_ACTION_ADDRESS)
#define LINE_WIDTH 26 /* one LCD line */
/* The external keyboard's driver, put on by BLKBD (kbd_arm()) */
#define KBD_ROM_LOOP_ADDR 0xE24Au   /* ROM1's wait loop (kbd_seq.h) */
#define KBD_DESCRIPTOR_ADDR (0x8800u + KBD_DESCRIPTOR_OFFSET)
#define KBD_HOOK_ADDR 0x880Eu       /* rom.asm KBD_HOOK, ROM_BASE + 0x0E */
#define BASIC_START_PTR 0x7865
#define CR 0x0D
#define FF 0x0C /* form feed: clears the BLE peer's console */
#define KEY_Y 0x59
#define NAME_SLOT EXP_TWO_NAME_SLOT_LEN /* [len hi][len lo][up to 40 chars] */
#define TOKEN_HIGH 0xE1                 /* this module's token codes: E1xx */

/* Arithmetic register type byte (+4), TRM sec.5-3 */
#define AR_BINARY 0xB2
#define AR_STRING 0xD0

/* Keyword ids: the low byte of each keyword's E1xx token code. */
enum {
    KW_SDMV = 0x80,
    KW_SDLS = 0x85,
    KW_SDSAVE = 0x86,
    KW_SDLOAD = 0x87,
    KW_SDRM = 0x88,
    KW_SDFMT = 0x89,
    KW_SDDF = 0x8A,
    KW_SDCP = 0x8B,
    KW_SDCD = 0x8C,
    KW_SDMKDIR = 0x8D,
    KW_SDRMDIR = 0x8E,
    KW_SDPWD = 0x8F,
    KW_SDOPEN = 0x90,
    KW_SDCLOSE = 0x91,
    KW_SDINPUT = 0x92,
    KW_SDPRINT = 0x93,
    KW_SDSKIP = 0x94,
    KW_SDREAD = 0xD4,  /* raw bytes at a byte position (2026-10-29) */
    KW_SDWRITE = 0xD5,
    KW_ECINIT = 0x83,  /* every flash store back to defaults, then a restart (2026-10-18) */
    KW_ECUPDATE = 0xE2, /* new firmware from an update file on the card (2026-11-19, fw_update.h) */
    KW_WFCONFIG = 0x84, /* the Wi-Fi interface's settings, as IFCONFIG (2026-10-18) */
    KW_BLCLC = 0x82,   /* clears the peer's console (2026-10-18; was BLCLS) */
    KW_ROMVER = 0x81,  /* which PC-1500 ROM revision is running (2026-10-16) */
    KW_ROMRPLC = 0x96, /* replacing the PC-1500's own ROM (2026-10-16, romrplc.h) */
    KW_STAGE = 0x97,
    KW_MLOG = 0x98,
    KW_MLOGMSG = 0x99,
    KW_MCONF = 0x9A,
    /* 0x9B is FNCLR, which runs in the ROM alone */
    KW_FNSAVE = 0x9C,
    KW_FNLOAD = 0x9D,
    KW_STSAVE = 0x9E,
    KW_STLOAD = 0x9F,
    KW_BLSCAN = 0xA0, /* BLE, BLE_PROTOCOL.md */
    KW_BLCON = 0xA1,
    KW_BLDISC = 0xA2,
    KW_BLPRINT = 0xA3,
    KW_BLLIST = 0xA4,
    KW_BLSAVE = 0xA5,
    KW_BLLOAD = 0xA6,
    KW_BLCLS = 0xA7,   /* clears the peer's screen pane (2026-10-18) */
    KW_BLADV = 0xA8, /* peer-to-peer (2026-09-28) */
    KW_BLPUT = 0xA9,
    KW_BLGET = 0xAA,
    KW_BLSEND = 0xAB, /* peer messaging (2026-09-29) */
    KW_BLRECV = 0xAC,
    KW_BLPAIR = 0xAD, /* pairing (2026-10-03, BLE_PROTOCOL.md sec.7) */
    KW_BLUNPAIR = 0xAE,
    KW_BLKBD = 0xAF, /* the external keyboard (2026-10-04) */
    /* BLSTAT is a function (E152): kw_function(), not begin() */
    KW_WFSCAN = 0xB0, /* Wi-Fi (2026-10-06, wifi_link.h) */
    KW_WFCON = 0xB1,
    KW_WFDISC = 0xB2,
    KW_WFFORGET = 0xB3,
    /* WFSTAT is a function (E154) */
    /* SSH (2026-10-07, ssh_session.h), and WFPING: D0-D3, clear of the CE-150 stand-in's
     * F0B5-F0BC below -- an id is only its code's low byte, whatever the high one
     * (they were B4-B7 at first, and COLOR ran SSHKEY) */
    KW_SSH = 0xD0,
    KW_SSHKEY = 0xD1,
    KW_SSHFORGET = 0xD2,
    KW_WFPING = 0xD3,
    KW_FLSET = 0xD6, /* the FL store (2026-11-02, fl_store.h) */
    KW_FLGET = 0xD7,
    KW_FLRM = 0xD8,
    KW_FLLS = 0xD9,
    KW_FLDF = 0xDA,
    KW_BANK = 0xDB, /* banked RAM (2026-11-09): the internal card's BANK 0-4 */
    KW_BANKSUB = 0xDC,
    KW_BANKRTN = 0xDD,
    KW_HISTCLR = 0xDE, /* clears the command history (2026-11-10, history_session.h) */
    KW_HELP = 0xDF,    /* a line of help per keyword (2026-11-10, help.h) */
    /* The BLE server's folders (2026-11-13, BLE_PROTOCOL.md "Host folders"):
     * C7-CE, just past the CE-150 stand-in's E1C0-E1C6 */
    KW_BLLS = 0xC7,
    KW_BLCD = 0xC8,
    KW_BLPWD = 0xC9,
    KW_BLMKDIR = 0xCA,
    KW_BLRMDIR = 0xCB,
    KW_BLRM = 0xCC,
    KW_BLCP = 0xCD,
    KW_BLMV = 0xCE,
    KW_BLPRTC = 0xCF, /* the host prints the console (2026-11-14, BLE_PROTOCOL.md "Paper") */
    KW_BLPRTP = 0xE0, /* ... the plotter's paper */
    KW_BLCLP = 0xE1,  /* ... clears the plotter's paper */
    /* The spare GPIOs (2026-12-09, gpio_user.h); GPIN and GPADC are
     * functions (E173/E174) */
    KW_GPOUT = 0xE3,
    KW_GPPULL = 0xE4,
    KW_GPPWM = 0xE5,
    KW_GPLS = 0xE6,
    /* The CE-150 printer/plotter's keywords (2026-09-30, plotter.h), for
     * when no CE-150 is attached. Eight keep the CE-150's own F0xx codes,
     * which BASIC finds on any module's page (the id is the low byte); the
     * other seven are E6xx on the CE-150, a code BASIC only looks for on the
     * CE-150's own page, so here they're E1C0-E1C6 in the same order
     * (E680-E686: CSIZE, GRAPH, GLCURSOR, LCURSOR, SORGN, ROTATE, TEXT). */
    KW_COLOR = 0xB5, /* F0B5 */
    KW_LF = 0xB6,
    KW_LINE = 0xB7,
    KW_LLIST = 0xB8,
    KW_LPRINT = 0xB9,
    KW_RLINE = 0xBA,
    KW_TAB = 0xBB,
    KW_TEST = 0xBC,
    KW_CSIZE = 0xC0, /* E1C0 */
    KW_GRAPH = 0xC1,
    KW_GLCURSOR = 0xC2,
    KW_LCURSOR = 0xC3,
    KW_SORGN = 0xC4,
    KW_ROTATE = 0xC5,
    KW_TEXT = 0xC6,
};
#define TOKEN_CE150 0xF0 /* the high byte of the CE-150's codes kept above */

/* What EXP_COMMAND_KEYWORD_CONTINUE resumes. */
enum {
    ST_NONE,
    ST_EVAL,          /* an expression was evaluated: cache it, parse again */
    ST_FINISH,        /* after a result SHOW: back to BASIC */
    ST_FMT_CONFIRM,   /* SDFMT's Y/N */
    ST_RM_CONFIRM,    /* SDRM's Y/N */
    ST_CPMV_CONFIRM,  /* SDCP/SDMV overwrite Y/N */
    ST_SAVE_CONFIRM,  /* SDSAVE overwrite Y/N */
    ST_SAVE_PTRS,     /* SDSAVE of the BASIC program: its start and end read */
    ST_LOAD_PICK,     /* SDLOAD browse selection */
    ST_PRINT_VALUE,   /* SDPRINT: next value evaluated */
    ST_INPUT_LOOKUP,  /* SDINPUT: variable looked up */
    ST_INPUT_VAR,     /* SDINPUT: variable stored */
    ST_SDREAD_CHUNK,  /* SDREAD: a chunk written to RAM */
    ST_SDWRITE_CHUNK, /* SDWRITE: a chunk read from RAM */
    ST_FN_SAVE_PTR,   /* FNSAVE: BASIC's program-start pointer read */
    ST_FN_SAVE_DATA,  /* FNSAVE: the function keys read */
    ST_FN_LOAD_PTR,   /* FNLOAD: BASIC's program-start pointer read */
    ST_STATE_SAVE,    /* STSAVE: the next 1K of RAM read */
    ST_STATE_LOAD,    /* STLOAD: the next 1K of RAM written */
    ST_STATE_FINAL,   /* STLOAD: 7C00H written, 7800H next (inline, see RESTORE) */
    ST_STATE_BANK_SAVE, /* STSAVE ALL: the next 1K of another bank read */
    ST_STATE_BANK_LOAD, /* STLOAD of an ALL save: the next 1K of another bank written */
    ST_BL_PICK,       /* BLSCAN: a peer picked from the listing */
    ST_BL_PRINT_VALUE,/* BLPRINT: the next value evaluated */
    ST_BL_LIST_PTRS,  /* BLLIST: BASIC's program start/end pointers read */
    ST_BL_LIST_CHUNK, /* BLLIST: the next piece of the program read */
    ST_LIST_LINE_DONE, /* BLLIST/LLIST: a line out, BREAK checked (2026-10-07) */
    ST_ADV_WAIT,      /* BLADV: one POLL done, waiting for a connector */
    ST_PUT_WAIT,      /* BLPUT: one POLL done, waiting for the answer */
    ST_GET_WAIT,      /* BLGET: one POLL done, waiting for an offer */
    ST_GET_CONFIRM,   /* BLGET name: overwrite Y/N */
    ST_PUT_SENDING,   /* BLPUT/BLSAVE: "SENDING..."/"SAVING..." is up, send the bytes */
    ST_GET_RECEIVING, /* BLGET/BLLOAD: "RECEIVING..."/"LOADING..." is up, take them */
    ST_SEND_VALUE,    /* BLSEND: the next value evaluated */
    ST_SEND_RETRY,    /* BLSEND: one POLL done while the peer's inbox is full */
    ST_RECV_WAIT,     /* BLRECV: one POLL done, waiting for a message */
    ST_RECV_LOOKUP,   /* BLRECV: a variable looked up */
    ST_RECV_VAR,      /* BLRECV: a variable stored */
    ST_PAIR_PICK,     /* BLPAIR: a peer picked from the listing */
    ST_PAIR_ANSWER,   /* BLPAIR: the code's Y/N */
    ST_PAIR_WAIT,     /* BLPAIR: one POLL done, waiting for the peer's user */
    ST_UNPAIR_ALL,    /* BLUNPAIR: "forget all" Y/N */
    ST_ADV_PAIR,      /* BLADV: a connector's pairing code's Y/N */
    ST_LINK_ERROR,    /* after a SHOW explaining a link failure: ERROR 40 */
    ST_CE150_ROM,     /* a BASIC load: A000H read, is a CE-150 there? */
    ST_CE150_PAGE,    /* ...and B000H */
    ST_KBD_WAIT,      /* BLKBD: one POLL done, pairing */
    ST_KBD_ROM,       /* BLKBD: E2B9H read, does this ROM's hook work? */
    ST_KBD_DESC,      /* BLKBD paired: the driver descriptor read (KBD_LOOP's address) */
    ST_KBD_ROM_BYTE,  /* ...ROM1's loop's first byte read */
    ST_KBD_SERVED,    /* ...the first byte served at KBD_LOOP read */
    ST_KBD_LOOP,      /* ...ROM1's loop read, for the MCU to put in */
    ST_KBD_ARM,       /* ...the hook's vector written */
    ST_KBD_ARMED,     /* ...79D4H written: the driver is on */
    ST_STAGE_MCU_HOOK, /* STAGE MCU: 79D4H read, is a keyboard hook armed? */
    ST_STAGE_MCU_LOOP, /* ...ROM1's loop read, for the MCU's own image */
    ST_STAGE_RAM_HOOK, /* STAGE RAM/DEBUG: the same, before the copy */
    ST_STAGE_RAM_LOOP,
    ST_WF_SCANNING,   /* WFSCAN: "SCANNING..." is up, scan */
    ST_WF_PICK,       /* WFSCAN: a network picked from the listing */
    ST_WF_CONNECTING, /* WFSCAN/WFCON: "CONNECTING..." is up, connect */
    ST_WF_PASSWORD,   /* the password prompt: a key */
    ST_WF_FORGET_ALL, /* WFFORGET: "forget all" Y/N */
    ST_SSH_OPENING,   /* SSH: "CONNECTING..." is up, connect */
    ST_SSH_WAIT,      /* SSH: one POLL done, the session getting there */
    ST_SSH_HOSTKEY,   /* SSH: a new host's key, Y/N */
    ST_SSH_PASSWORD,  /* SSH: the password prompt, a key */
    ST_SSH_TERM,      /* SSH: the terminal ended */
    ST_SSH_FORGET_ALL, /* SSHFORGET: "forget all" Y/N */
    ST_PING_START,    /* WFPING: "PING host..." is up, look it up */
    ST_PING_ROUND,    /* WFPING: a round's result is up, the next round */
    ST_PING_SUMMARY,  /* WFPING: the last round's result is up, the summary */
    ST_TIME_SET,      /* WFCON/BLCON: the clock set, "CONNECTED: ..." next */
    ST_RPLC_PICK,     /* ROMRPLC LOAD: a file picked from the listing */
    ST_RPLC_CONFIRM,  /* ROMRPLC: "RESETS PC-1500" Y/N */
    ST_RPLC_SWITCH,   /* ROMRPLC: the ROM waits in REBOOT, interrupts off */
    ST_RPLC_STAGED,   /* ROMRPLC STAGERAM: 1K of the image copied into the SRAM */
    ST_RPLC_CHECK,    /* ...1K of the SRAM's copy read back */
    ST_ROMVER_CHUNK,  /* ROMVER: the next 1K of C000H-FFFFH read */
    ST_INIT_CONFIRM,  /* ECINIT: "ERASE ALL SETTINGS" Y/N */
    ST_INIT_SWITCH,   /* ECINIT: the ROM waits in REBOOT, interrupts off */
    ST_UPD_PICK,      /* ECUPDATE: a file picked from the listing */
    ST_UPD_CONFIRM,   /* ECUPDATE: "CARD FW 0.19. PROCEED?" */
    ST_UPD_STAGE,     /* ECUPDATE: 16K staged, its progress line shown */
    ST_UPD_INSTALL,   /* ECUPDATE: all staged and checked, "INSTALLING" shown */
    ST_UPD_SWITCH,    /* ECUPDATE: the ROM waits in REBOOT, interrupts off */
    ST_BL_STATUS,     /* BLCON: the LCD's indicators read (screen.h), CONNECTED next */
    ST_FLSET_VALUE,   /* FLSET: the value evaluated */
    ST_FLGET_LOOKUP,  /* FLGET: the variable looked up */
    ST_BANK_PTRS,     /* BANK*: the program's pointers read */
    ST_BANK_STATE,    /* ...BASIC's FOR/GOSUB/variables/line/ON ERROR read */
    ST_BANK_CHECK,    /* ...the new bank's saved end read: FFH? */
    ST_BANK_WALK,     /* ...a piece of its lines read, to find the end */
    ST_BANK_EMPTY,    /* ...no program there: FFH written */
    ST_BANK_PTRS_SET, /* ...its pointers written to BASIC */
    ST_BANK_SUB_TRAMP, /* BANKSUB: ":GOTO target" written */
    ST_BANK_SUB_LINE, /* ...the line as 65279, its top the new bank's */
    ST_BANK_SUB_GO,   /* ...ON ERROR cleared: run it */
    ST_BANK_RTN_STACKS, /* BANKRTN: the FOR/GOSUB pointers back */
    ST_BANK_RTN_LINE, /* ...the line back */
    ST_BANK_RTN_ONERR, /* ...ON ERROR back: resume */
    ST_SEGLOAD,       /* SDLOAD M of a banked program: a piece copied out */
    ST_HELP_TERM,     /* HELP: the viewer closed */
    ST_BL_LOAD_PICK,  /* BLLOAD: a file picked from the server's listing */
    ST_BL_GET_PICK,   /* BLGET: a file picked from the app's listing, onto the card */
    ST_BL_RM_CONFIRM, /* BLRM's Y/N */
    ST_BL_CPMV_CONFIRM, /* BLCP/BLMV overwrite Y/N */
};

/* LOAD_AUTO (2026-11-16): no M typed -- the file says which (file_is_basic()
 * on the card, the server's kind over BLE). */
enum { LOAD_BASIC, LOAD_M_HEADER, LOAD_M_EXPLICIT, LOAD_AUTO };
enum { SAVE_BASIC, SAVE_M, PUT_SD }; /* PUT_SD: BLPUT SD, a file off the card */
enum { GET_MEMORY = 3, GET_SD };     /* BLGET's, until the offer's kind is known */

/* Room for the statement with every token expanded (a 2-byte token
 * becomes up to 8 characters). */
#define KW_TEXT_MAX 200
#define MAX_EVALS 16 /* LINE: six points, a line type and a colour */
#define VALUE_TEXT_MAX 80

/* One evaluated expression: where it started and ended in the statement
 * (offsets as BASIC stores it), the arithmetic register, a string's text. */
typedef struct {
    uint8_t start, end;
    bool literal_number;          /* parsed by the MCU itself: `number` holds it */
    uint32_t number;
    uint8_t reg[8];
    uint8_t len;
    uint8_t text[VALUE_TEXT_MAX];
} value_t;

static struct {
    uint8_t id;
    uint8_t step;
    uint8_t line[KW_TEXT_MAX + 1]; /* the statement, detokenized, ending in CR */
    uint8_t raw[KW_TEXT_MAX + 1];  /* each line[] byte's offset as BASIC stores it */
    uint8_t pos;
    bool yflag;
    uint8_t mode;
    uint16_t start, end, call;
    uint8_t channel;
    uint16_t var;
    uint8_t names[2 * NAME_SLOT]; /* staged names, kept across a Y/N prompt */
    value_t evals[MAX_EVALS];     /* this statement's evaluated expressions, in order */
    uint8_t nevals;
    uint8_t next_eval;            /* the next one this parse pass will use */
    bool eval_wanted;             /* this pass stopped at an expression not yet evaluated */
    uint8_t eval_at;
    uint8_t chunk;                /* STSAVE/STLOAD: which 1K of 0000H-7FFFH; ROMVER: of C000H-FFFFH */
    bool st_all;                  /* STSAVE ALL, or STLOAD of such a save: the card's banks too */
    uint8_t st_rec[1 + 4 * EXP_BANK_COUNT]; /* ...the bank that was in, each bank's BASIC pointers */
    uint32_t crc;                 /* ROMVER: the CRC-32 so far */
    uint8_t saved_pos[5];         /* STSAVE/STLOAD: KW_TEXT hi/lo, END, S hi/lo */
    uint16_t list_len;            /* BLLIST: bytes in the piece being read */
    uint16_t list_pos;            /* BLLIST/LLIST: where in that piece the next line starts */
    bool label_wanted;            /* LLIST "label": not found yet */
    bool label_open;              /* LLIST "label",: on to the end */
    uint8_t label_len;
    uint8_t label[VALUE_TEXT_MAX];
    uint16_t xfer_addr, xfer_left; /* SDREAD/SDWRITE: RAM still to move */
    uint32_t xfer_pos;             /* and the file position for the next chunk; BLGET name/BLPUT SD: bytes moved */
    uint32_t xfer_size;            /* BLGET name/BLPUT SD: the file's size, FFFFFFFFH unknown */
    uint8_t src[EXP_KW_LINE_LEN];  /* the statement as BASIC stored it (BANKSUB's target) */
    uint8_t stmt_len;              /* ...its length, to the ':' or CR */
} kw;

static uint8_t *W;
static kw_command_fn run_fn;
static void *run_ctx;

static uint8_t run(uint8_t command) { return run_fn(command, run_ctx); }

/* BLSAVE/BLLOAD share SDSAVE/SDLOAD's code, with the BLE peer in place of the card. */
static bool is_ble(void) { return kw.id >= KW_BLSCAN && kw.id <= KW_BLRECV; }

/* Names in the BLE server's folders (2026-11-13): paths as typed, for the
 * host's file system to judge -- no 8.3 rule, no upper-casing. */
static bool host_names(void) {
    return kw.id == KW_BLSAVE || kw.id == KW_BLLOAD || (kw.id >= KW_BLLS && kw.id <= KW_BLMV);
}

/* ---- action block ---- */

static uint8_t action(uint8_t act, uint8_t arg, uint16_t a, uint16_t b, uint8_t next) {
    uint8_t *p = W + W_ACTION;
    p[EXP_KW_ACT] = act;
    p[EXP_KW_ARG] = arg;
    p[EXP_KW_A_HI] = (uint8_t)(a >> 8);
    p[EXP_KW_A_LO] = (uint8_t)a;
    p[EXP_KW_B_HI] = (uint8_t)(b >> 8);
    p[EXP_KW_B_LO] = (uint8_t)b;
    kw.step = next;
    return EXP_STATUS_SUCCESS;
}

static uint8_t done(void) { return action(EXP_KW_ACTION_DONE, 0, 0, 0, ST_NONE); }
static uint8_t error(uint8_t n) { return action(EXP_KW_ACTION_ERROR, n, 0, 0, ST_NONE); }

static uint8_t eval_at(uint8_t offset, uint8_t next) {
    kw.eval_at = offset;
    return action(EXP_KW_ACTION_EVAL, 0, offset, 0, next);
}

/* A parse that stopped: either at an expression that still needs
 * evaluating, or at a real syntax error (ERROR 1). */
static uint8_t fail(void) { return kw.eval_wanted ? eval_at(kw.eval_at, ST_EVAL) : error(1); }

/* Same, for SDLOAD, whose malformed arguments have always just returned. */
static uint8_t fail_quietly(void) { return kw.eval_wanted ? eval_at(kw.eval_at, ST_EVAL) : done(); }

/* Shows `len` bytes padded to a full line -- every SHOW overwrites the
 * whole line, so nothing typed earlier stays visible past the text. */
static uint8_t show(const uint8_t *text, uint8_t len, uint8_t next) {
    uint8_t line[LINE_WIDTH];
    if (len > LINE_WIDTH) len = LINE_WIDTH;
    memset(line, ' ', sizeof line);
    memcpy(line, text, len);
    memcpy(W, line, sizeof line);
    screen_show(line, sizeof line); /* the ROM draws it straight onto the LCD */
    return action(EXP_KW_ACTION_SHOW, 0, 0, 0, next);
}

static uint8_t show_str(const char *text, uint8_t next) {
    return show((const uint8_t *)text, (uint8_t)strlen(text), next);
}

static uint8_t browse(uint8_t arg, uint8_t next) {
    screen_listing(W); /* the ROM draws it straight onto the LCD, a row at a time */
    return action(EXP_KW_ACTION_BROWSE, arg, 0, 0, next);
}

/* ---- argument parsing ---- */

static uint8_t cur(void) { return kw.line[kw.pos]; }

/* BASIC has already dropped the spaces; this only matters for text the
 * MCU gets some other way. */
static uint8_t skip(void) {
    while (kw.line[kw.pos] == ' ') kw.pos++;
    return kw.line[kw.pos];
}

/* Matches `rest` exactly (use "\r" to require the end of the statement);
 * consumes nothing on a mismatch. */
static bool word(const char *rest) {
    uint8_t start = kw.pos;
    for (; *rest; rest++) {
        if (cur() != (uint8_t)*rest) {
            kw.pos = start;
            return false;
        }
        kw.pos++;
    }
    return true;
}

/* A plain literal -- a quoted string, or a decimal or &hex number followed
 * by ',' or the end of the statement -- is read here with no round trip;
 * it's also the only form that can be followed by a word BASIC doesn't
 * know, like SDOPEN's AS (BASIC's evaluator stops only at its own
 * delimiters, and raises ERROR 1 at "AS"). */
static value_t literal;

static bool literal_arg(const value_t **out) {
    uint8_t p = kw.pos, c = kw.line[p];
    memset(&literal, 0, sizeof literal);
    if (c == '"') {
        for (p++; kw.line[p] != '"'; p++) {
            if (kw.line[p] == CR || literal.len == VALUE_TEXT_MAX) return false;
            literal.text[literal.len++] = kw.line[p];
        }
        p++;
        if (kw.line[p] != ',' && kw.line[p] != CR && !(kw.line[p] == 'A' && kw.line[p + 1] == 'S') &&
            !(kw.line[p] == 'F' && kw.line[p + 1] == 'O' && kw.line[p + 2] == 'R'))
            return false; /* part of a longer expression, "A"+B$ */
        literal.reg[4] = 0xD0; /* AR_STRING */
        kw.pos = p;
        *out = &literal;
        return true;
    }
    if (c == '&') {
        bool any = false;
        for (p++;; p++) {
            uint8_t d = kw.line[p];
            if (d >= '0' && d <= '9') d = (uint8_t)(d - '0');
            else if (d >= 'A' && d <= 'F') d = (uint8_t)(d - 'A' + 10);
            else break;
            literal.number = (literal.number << 4) | d;
            if (literal.number > 0xFFFF) return false;
            any = true;
        }
        if (!any) return false;
    } else if (c >= '0' && c <= '9') {
        for (; kw.line[p] >= '0' && kw.line[p] <= '9'; p++) {
            literal.number = literal.number * 10 + (uint32_t)(kw.line[p] - '0');
            if (literal.number > 0xFFFF) return false;
        }
    } else {
        return false;
    }
    if (kw.line[p] != ',' && kw.line[p] != CR && !(kw.line[p] == 'A' && kw.line[p + 1] == 'S')) return false;
    literal.literal_number = true;
    kw.pos = p;
    *out = &literal;
    return true;
}

/* The expression starting here: a literal (above), or else evaluated by the
 * ROM. False with kw.eval_wanted set if it hasn't been yet (fail() then
 * asks for it), plain false if there's no expression here at all. A caveat
 * of detokenizing: an expression that starts inside an expanded token
 * (SDOPEN F$,C is fine, but SDOPEN F$ AS C has BASIC store "ASC" as the ASC
 * token) can't be evaluated -- ERROR 1. */
static bool expr(const value_t **out) {
    uint8_t c = skip();
    if (c == CR || c == ',') return false;
    if (literal_arg(out)) return true;
    if (c == '"') { /* an unterminated string is ERROR 1, as before */
        uint8_t p = (uint8_t)(kw.pos + 1);
        while (kw.line[p] != '"' && kw.line[p] != CR) p++;
        if (kw.line[p] == CR) return false;
    }
    if (kw.pos > 0 && kw.raw[kw.pos] == kw.raw[kw.pos - 1]) return false;
    if (kw.next_eval < kw.nevals) {
        const value_t *v = &kw.evals[kw.next_eval++];
        if (v->start != kw.raw[kw.pos]) return false;
        while (kw.line[kw.pos] != CR && kw.raw[kw.pos] < v->end) kw.pos++;
        *out = v;
        return true;
    }
    if (kw.nevals < MAX_EVALS) {
        kw.eval_wanted = true;
        kw.eval_at = kw.raw[kw.pos];
    }
    return false;
}

static bool is_string(const value_t *v) { return v->reg[4] == AR_STRING; }

/* A non-negative whole number up to `max` (a fraction is truncated). */
static bool to_u32(const value_t *v, uint32_t max, uint32_t *out) {
    uint64_t n = 0;
    if (is_string(v)) return false;
    if (v->literal_number) {
        n = v->number;
    } else if (v->reg[4] == AR_BINARY) {
        int16_t b = (int16_t)((v->reg[5] << 8) | v->reg[6]);
        if (b < 0) return false;
        n = (uint32_t)b;
    } else {
        /* decimal: exponent, sign, 10 BCD mantissa digits (TRM sec.5-3-1) */
        int8_t exponent = (int8_t)v->reg[0];
        bool zero = true;
        for (int i = 2; i < 7; i++)
            if (v->reg[i]) zero = false;
        if (!zero) {
            if (v->reg[1] & 0x80) return false;
            if (exponent > 9) return false;
            for (int i = 0; i <= exponent; i++) {
                uint8_t pair = v->reg[2 + i / 2];
                n = n * 10 + ((i & 1) ? (pair & 0x0F) : (pair >> 4));
            }
        }
    }
    if (n > max) return false;
    *out = (uint32_t)n;
    return true;
}

static bool to_uint(const value_t *v, uint16_t max, uint16_t *out) {
    uint32_t n;
    if (!to_u32(v, max, &n)) return false;
    *out = (uint16_t)n;
    return true;
}

/* A whole number in min..max, of either sign; a fraction is truncated
 * towards 0. */
static bool to_int(const value_t *v, int32_t min, int32_t max, int32_t *out) {
    int32_t n = 0;
    if (is_string(v)) return false;
    if (v->literal_number) {
        n = (int32_t)v->number;
    } else if (v->reg[4] == AR_BINARY) {
        n = (int16_t)((v->reg[5] << 8) | v->reg[6]);
    } else {
        int8_t exponent = (int8_t)v->reg[0];
        if (exponent > 8) return false;
        for (int i = 0; i <= exponent; i++) {
            uint8_t pair = v->reg[2 + i / 2];
            n = n * 10 + ((i & 1) ? (pair & 0x0F) : (pair >> 4));
        }
        if (v->reg[1] & 0x80) n = -n;
    }
    if (n < min || n > max) return false;
    *out = n;
    return true;
}

static bool to_channel(const value_t *v) {
    uint16_t n;
    if (!to_uint(v, EXP_MAX_SD_CHANNELS, &n) || n == 0) return false;
    kw.channel = (uint8_t)n;
    return true;
}

/* A string value as [0][len][chars] at window offset 0, validated and
 * upper-cased by the MCU (EXP_COMMAND_VALIDATE_SD_NAME). */
static bool stage_name(const value_t *v) {
    if (!is_string(v) || v->len == 0 || v->len > EXP_PATH_ARG_LEN) return false;
    W[0] = 0;
    W[1] = v->len;
    memcpy(W + 2, v->text, v->len);
    return host_names() || run(EXP_COMMAND_VALIDATE_SD_NAME) == EXP_STATUS_SUCCESS;
}

/* A file-name expression, staged at window offset 0. */
static bool name_arg(void) {
    const value_t *v;
    return expr(&v) && stage_name(v);
}

/* "-Y" and then the end of the statement. */
static bool dash_y(void) {
    if (!word("-Y\r")) return false;
    kw.yflag = true;
    return true;
}

/* End of the statement, or ",-Y". */
static bool parse_yflag(void) {
    uint8_t c = skip();
    if (c == CR) return true;
    if (c != ',') return false;
    kw.pos++;
    return dash_y();
}

static bool fold_letter(uint8_t *out) {
    uint8_t c = cur();
    if (c >= 0x61 && c < 0x7B) c = (uint8_t)(c - 0x20);
    if (c < 'A' || c > 'Z') return false;
    *out = c;
    return true;
}

/* 1-2 letters and an optional '$' -> the D461H name code: high byte the
 * first letter, low byte the second letter & 0x1F (0 if none), | 0x20 for
 * a string variable. */
static bool parse_var(uint16_t *code) {
    uint8_t c1, c2, lo = 0;
    skip();
    if (!fold_letter(&c1)) return false;
    kw.pos++;
    if (cur() == '$') {
        lo = 0x20;
        kw.pos++;
    } else if (fold_letter(&c2)) {
        lo = (uint8_t)(c2 & 0x1F);
        kw.pos++;
        if (cur() == '$') {
            lo |= 0x20;
            kw.pos++;
        }
    }
    *code = (uint16_t)((c1 << 8) | lo);
    return true;
}

/* [#]n */
static bool channel_arg(void) {
    const value_t *v;
    if (skip() == '#') kw.pos++;
    return expr(&v) && to_channel(v);
}

/* ---- keywords ---- */

static uint8_t show_scratch_text(uint8_t command) {
    if (run(command) != EXP_STATUS_SUCCESS) return done();
    return show(W + W_SCRATCH + 1, W[W_SCRATCH], ST_FINISH);
}

/* SDCD/SDMKDIR/SDRMDIR name -- the command's own status is ignored. */
static uint8_t one_name_command(uint8_t command) {
    if (!name_arg()) return fail();
    run(command);
    return done();
}

static uint8_t sdrm_remove(void) {
    return run(EXP_COMMAND_REMOVE_SD_FILE) == EXP_STATUS_SUCCESS ? done() : error(40);
}

/* SDRM name[,-Y] */
static uint8_t sdrm(void) {
    if (!name_arg() || !parse_yflag()) return fail();
    if (kw.yflag) return sdrm_remove();
    memcpy(kw.names, W, NAME_SLOT);
    return show_str("DELETE FILE? Y/N", ST_RM_CONFIRM);
}

static uint8_t cpmv_run(void) {
    uint8_t command = kw.id == KW_SDCP ? EXP_COMMAND_COPY_SD_FILE : EXP_COMMAND_MOVE_SD_FILE;
    return run(command) == EXP_STATUS_SUCCESS ? done() : error(40);
}

/* SDCP/SDMV src,dest[,-Y] -- the two names go in the two fixed slots at
 * window offset 0 and NAME_SLOT; asks before overwriting an existing
 * destination unless -Y. */
static uint8_t cpmv(void) {
    if (!name_arg()) return fail();
    memcpy(kw.names, W, NAME_SLOT);
    if (skip() != ',') return fail();
    kw.pos++;
    if (!name_arg()) return fail();
    memmove(W + NAME_SLOT, W, NAME_SLOT);
    memcpy(W, kw.names, NAME_SLOT);
    if (!parse_yflag()) return fail();
    if (run(EXP_COMMAND_CHECK_SD_COPY_MOVE_DEST_EXISTS) == EXP_STATUS_SUCCESS && !kw.yflag) {
        memcpy(kw.names, W, 2 * NAME_SLOT);
        return show_str("FILE EXISTS. OVERWRITE Y/N", ST_CPMV_CONFIRM);
    }
    return cpmv_run();
}

/* Opens the staged name and hands the ROM a LOAD. Files are in the CE-158's
 * format (2026-12-30, ce158_file.h: its header says what they are), or the
 * one written before it: BASIC's bytes alone, or an M file's 4-byte header
 * -- load address, then CALL address (0 = none) -- and its bytes. An
 * explicit address (SDLOAD M name,addr) overrides the header's and never
 * calls. */
static uint8_t load_opened(void);
static uint8_t copy_in(uint16_t addr, uint16_t len, uint8_t next);
static uint8_t show_line(const char *text, uint8_t next);
static uint8_t bl_browse(uint8_t arg, uint8_t next);

/* SDSAVE with no name (2026-09-28) saves as the last BASIC program SDLOAD
 * loaded. Kept as a full path, so a later SDCD doesn't move it (as typed if
 * cwd + name won't fit a name slot), and only in RAM: gone once the MCU
 * loses power, and a bare SDSAVE is then ERROR 1 again. */
static uint8_t last_load[NAME_SLOT];
static bool have_last_load;

/* A name slot made a full path from the card's root: the current
 * directory in front, unless it starts at the root already or the two
 * won't fit a slot (then as it was). Uses the window. */
static void full_name(uint8_t *name) {
    uint16_t n = (uint16_t)((name[0] << 8) | name[1]);
    if (n > 0 && n <= EXP_PATH_ARG_LEN && name[2] != '/' && run(EXP_COMMAND_GET_SD_CWD) == EXP_STATUS_SUCCESS) {
        const uint8_t *cwd = W + W_SCRATCH + 1;
        uint8_t len = W[W_SCRATCH];
        uint8_t sep = (len > 0 && cwd[len - 1] == '/') ? 0 : 1;
        if (len > 0 && len + sep + n <= EXP_PATH_ARG_LEN) {
            uint8_t full[EXP_PATH_ARG_LEN];
            memcpy(full, cwd, len);
            if (sep) full[len] = '/';
            memcpy(full + len + sep, name + 2, n);
            n = (uint16_t)(len + sep + n);
            name[0] = 0;
            name[1] = (uint8_t)n;
            memcpy(name + 2, full, n);
        }
    }
}

/* The name slot just opened by a BASIC SDLOAD: remember it. */
static void remember_load(const uint8_t *opened) {
    uint8_t name[NAME_SLOT];
    memcpy(name, opened, NAME_SLOT);
    full_name(name);
    memcpy(last_load, name, NAME_SLOT);
    have_last_load = true;
}

/* Is the file open for READ_FROM_SD_FILE a BASIC program (2026-11-16, for
 * SDLOAD without M)? It is when all of it is BASIC's own layout --
 * [number hi][lo][length][length bytes, the last CR], numbers above 0 and
 * rising, then FF as its last byte (TRM sec.5-3-5, as basic_xlate.c follows
 * it) -- or it's empty. Anything else is an M file: its [load][call] header,
 * or a banked one's FF 'B', breaks the layout. Reads it to the end. */
static bool file_is_basic(void) {
    enum { HI, LO, LEN, BODY, END, BAD } s = HI;
    uint16_t num = 0, prev = 0;
    uint8_t left = 0;
    for (;;) {
        uint16_t n;
        W[W_LENGTH_PORT] = (uint8_t)(EXP_MAX_TRANSFER_LEN >> 8);
        W[W_LENGTH_PORT + 1] = (uint8_t)EXP_MAX_TRANSFER_LEN;
        if (run(EXP_COMMAND_READ_FROM_SD_FILE) != EXP_STATUS_SUCCESS) return false;
        n = (uint16_t)((W[W_LENGTH_PORT] << 8) | W[W_LENGTH_PORT + 1]);
        if (n == 0) return s == END || (s == HI && prev == 0); /* FF last, or empty */
        for (uint16_t i = 0; i < n && s != BAD; i++) {
            uint8_t b = W[i];
            switch (s) {
                case HI:
                    if (b == 0xFF) s = END;
                    else {
                        num = (uint16_t)(b << 8);
                        s = LO;
                    }
                    break;
                case LO:
                    num |= b;
                    s = num == 0 || num <= prev ? BAD : LEN;
                    prev = num;
                    break;
                case LEN:
                    left = b;
                    s = b ? BODY : BAD;
                    break;
                case BODY:
                    if (--left == 0) s = b == '\r' ? HI : BAD;
                    break;
                default: s = BAD; break; /* END: bytes after the FF */
            }
        }
        if (s == BAD) return false;
    }
}

/* The CE-158 header at the front of the file just opened, if it has one
 * (ce158_file.h); without one, what was read is there to be read again.
 * False with ce158_failed: it couldn't be read (the link dropped, say). */
static ce158_header_t ce158;
static bool ce158_failed;
static bool ce158_look(void) {
    uint8_t h[CE158_HEADER_LEN];
    uint16_t n = 0;
    bool at_end = false;
    ce158_failed = false;
    ce158_load_reset();
    while (n < CE158_HEADER_LEN) {
        uint16_t got;
        W[W_LENGTH_PORT] = 0;
        W[W_LENGTH_PORT + 1] = (uint8_t)(CE158_HEADER_LEN - n);
        if (run(EXP_COMMAND_READ_FROM_SD_FILE) != EXP_STATUS_SUCCESS) {
            ce158_failed = true;
            return false;
        }
        got = (uint16_t)((W[W_LENGTH_PORT] << 8) | W[W_LENGTH_PORT + 1]);
        if (got == 0) {
            at_end = true;
            break;
        }
        memcpy(h + n, W, got);
        n = (uint16_t)(n + got);
    }
    if (n == CE158_HEADER_LEN && ce158_parse(h, &ce158)) return true;
    ce158_load_unread(h, n, at_end);
    return false;
}

/* Is all the header promises there? Reads it to the end. */
static bool ce158_whole(void) {
    ce158_load_limit(ce158.length, false);
    do {
        W[W_LENGTH_PORT] = (uint8_t)(EXP_MAX_TRANSFER_LEN >> 8);
        W[W_LENGTH_PORT + 1] = (uint8_t)EXP_MAX_TRANSFER_LEN;
        if (run(EXP_COMMAND_READ_FROM_SD_FILE) != EXP_STATUS_SUCCESS) return false;
    } while ((W[W_LENGTH_PORT] | W[W_LENGTH_PORT + 1]) != 0);
    return ce158_load_end();
}

static void bl_full_name(uint8_t *name);
static uint8_t last_bl_load[NAME_SLOT]; /* bare BLSAVE's name: the last BASIC BLLOAD's, a full path */
static bool have_last_bl_load;
static uint8_t opened_name[NAME_SLOT]; /* what open_and_load() opened... */
static bool opened_named;              /* ...and it's a name to save under again */

/* A BASIC program is being loaded from it: the bare SDSAVE's/BLSAVE's name. */
static void remember_opened(void) {
    if (!opened_named) return;
    if (is_ble()) {
        memcpy(last_bl_load, opened_name, NAME_SLOT);
        have_last_bl_load = true;
    } else {
        remember_load(opened_name);
    }
}

static uint8_t open_and_load(void) {
    uint8_t name[NAME_SLOT];
    memcpy(name, W, NAME_SLOT);
    if (is_ble() && (kw.mode == LOAD_BASIC || kw.mode == LOAD_AUTO)) {
        /* before FILE_GET: nothing else may cross the transfer */
        bl_full_name(name); /* asks the server: the window's used */
        memcpy(W, name, NAME_SLOT);
    }
    W[EXP_BLE_FILE_ARGS] = 1; /* FILE_GET routed: the ROM's LOAD reads the peer */
    if (run(is_ble() ? EXP_COMMAND_BLE_FILE_GET : EXP_COMMAND_OPEN_SD_FILE_READ) != EXP_STATUS_SUCCESS)
        return error(40);
    memcpy(opened_name, name, NAME_SLOT);
    opened_named = !is_ble() || kw.mode == LOAD_BASIC || kw.mode == LOAD_AUTO; /* (BLLOAD M's isn't a full path) */
    if (kw.mode == LOAD_AUTO) {
        bool basic, whole = true;
        if (is_ble()) {
            basic = W[0] != EXP_BLE_KIND_M; /* the server's kind; unknown (FF) is BASIC, as before */
        } else {
            /* read it through once, then from the start again for the load */
            if (ce158_look()) {
                basic = ce158.type == CE158_BASIC;
                whole = ce158_whole(); /* nothing is loaded over the program if not */
            } else {
                basic = file_is_basic();
            }
            run(EXP_COMMAND_CLOSE_SD_FILE);
            if (!whole) return error(40);
            memcpy(W, name, NAME_SLOT);
            if (run(EXP_COMMAND_OPEN_SD_FILE_READ) != EXP_STATUS_SUCCESS) return error(40);
        }
        kw.mode = basic ? LOAD_BASIC : LOAD_M_HEADER;
    }
    if (kw.mode == LOAD_BASIC) remember_opened();
    /* BLE is slower than the card: say so (ST_GET_RECEIVING -> load_opened) */
    if (is_ble()) return show_line("BLLOAD: LOADING...", ST_GET_RECEIVING);
    return load_opened();
}

/* Is a CE-150 attached? Its ROM starts C0H at A000H and has a keyword page
 * (55H) at B000H (PV low, as this module runs): read both, then
 * load_basic(). basic_xlate.h says why a BASIC load needs to know. */
#define CE150_ROM 0xA000
#define CE150_PAGE 0xB000

/* The BASIC program's LOAD, its CE-150 codes made this module's own unless
 * a CE-150 is attached, and its INKEY$ BLKEY$ with MCONF BLKBD=1
 * (basic_xlate.h). */
static uint8_t load_basic(bool ce150) {
    uint8_t swaps = ce150 ? 0 : BASIC_XLATE_CE150;
    W[0] = MCU_CONFIG_BLKBD;
    if (run(EXP_COMMAND_CONFIG_GET) == EXP_STATUS_SUCCESS && (W[1] | W[2]) != 0) swaps |= BASIC_XLATE_BLKEY;
    basic_xlate_begin(BASIC_XLATE_LOAD, swaps);
    return action(EXP_KW_ACTION_LOAD, EXP_KW_XFER_BASIC, 0, 0, ST_NONE);
}

/* SDLOAD M of a banked program (2026-11-09): build-lh5801.sh --banks=card
 * writes the fixed code and every bank's in one file. Its header is FFH
 * 'B' (a load address no program has: ROM), the CALL address, a count,
 * then that many segments of 5 bytes -- bank (FFH: the fixed code, no
 * switch), address, length, big-endian -- and the segments' bytes follow
 * in the same order. Each bank's piece goes in raw (EXP_COMMAND_BANK_SELECT,
 * BASIC's pointers left alone), the bank that was in is put back, and the
 * ordinary LOAD, at the end of the file already, CALLs. */
#define SEGLOAD_MAX 8
static struct {
    uint8_t n, i;
    uint8_t home, cur; /* the bank that was in, the one that is */
    uint8_t seg[SEGLOAD_MAX][5];
    uint16_t addr, left;
} segload;

static uint8_t segload_fail(void) {
    if (segload.cur != segload.home) {
        W[0] = segload.home;
        run(EXP_COMMAND_BANK_SELECT);
    }
    run(EXP_COMMAND_CLOSE_SD_FILE);
    return error(40);
}

/* Reads `n` more bytes of the file into the window: false if fewer came. */
static bool segload_read(uint16_t n) {
    W[W_LENGTH_PORT] = (uint8_t)(n >> 8);
    W[W_LENGTH_PORT + 1] = (uint8_t)n;
    return run(EXP_COMMAND_READ_FROM_SD_FILE) == EXP_STATUS_SUCCESS &&
           ((W[W_LENGTH_PORT] << 8) | W[W_LENGTH_PORT + 1]) == n;
}

static uint8_t segload_next(void) {
    uint16_t chunk, at;
    while (segload.left == 0) {
        const uint8_t *g;
        if (segload.i == segload.n) {
            if (segload.cur != segload.home) {
                W[0] = segload.home;
                if (run(EXP_COMMAND_BANK_SELECT) != EXP_STATUS_SUCCESS) return segload_fail();
                segload.cur = segload.home;
            }
            /* the file's end: this LOAD reads nothing, closes it and CALLs */
            return action(EXP_KW_ACTION_LOAD, kw.call ? EXP_KW_LOAD_CALL : 0, 0, kw.call, ST_NONE);
        }
        g = segload.seg[segload.i++];
        segload.addr = (uint16_t)((g[1] << 8) | g[2]);
        segload.left = (uint16_t)((g[3] << 8) | g[4]);
        if (g[0] != 0xFF && g[0] != segload.cur) {
            if (segload.home == EXP_BANK_UNKNOWN) return segload_fail(); /* no banks here */
            W[0] = g[0];
            if (run(EXP_COMMAND_BANK_SELECT) != EXP_STATUS_SUCCESS) return segload_fail();
            segload.cur = g[0];
        }
    }
    chunk = segload.left < EXP_MAX_TRANSFER_LEN ? segload.left : EXP_MAX_TRANSFER_LEN;
    if (!segload_read(chunk)) return segload_fail();
    at = segload.addr;
    segload.addr = (uint16_t)(segload.addr + chunk);
    segload.left = (uint16_t)(segload.left - chunk);
    return action(EXP_KW_ACTION_COPY_OUT, 0, at, chunk, ST_SEGLOAD);
}

static uint8_t segload_begin(uint16_t call) {
    kw.call = call;
    segload.home = segload.cur = EXP_BANK_UNKNOWN;
    if (!segload_read(1) || W[0] == 0 || W[0] > SEGLOAD_MAX) return segload_fail();
    segload.n = W[0];
    if (!segload_read((uint16_t)(5 * segload.n))) return segload_fail();
    memcpy(segload.seg, W, 5u * segload.n);
    if (run(EXP_COMMAND_BANK_INFO) == EXP_STATUS_SUCCESS) segload.home = segload.cur = W[0];
    segload.i = 0;
    segload.left = 0;
    return segload_next();
}

/* The LOAD of a file already open for READ_FROM_SD_FILE (the card, or a
 * routed BLE transfer): as its CE-158 header says, or without one as
 * kw.mode does. */
static uint8_t load_opened(void) {
    uint16_t target = kw.start, call;
    uint8_t flags;
    if (ce158_look()) {
        if (kw.mode == LOAD_M_EXPLICIT) { /* whatever it is: its bytes, there */
            ce158_load_limit(ce158.length, false);
            return action(EXP_KW_ACTION_LOAD, 0, target, 0, ST_NONE);
        }
        if (ce158.type == CE158_MACHINE) {
            ce158_load_limit(ce158.length, false);
            call = ce158.last == CE158_NO_START ? 0 : ce158.last;
            return action(EXP_KW_ACTION_LOAD, call ? EXP_KW_LOAD_CALL : 0, ce158.load, call, ST_NONE);
        }
        if (ce158.type != CE158_BASIC) { /* reserve memory, variables */
            run(EXP_COMMAND_CLOSE_SD_FILE);
            return error(40);
        }
        /* BASIC, even for SDLOAD M or a peer that calls it an M file */
        if (kw.mode != LOAD_BASIC) {
            kw.mode = LOAD_BASIC;
            remember_opened();
        }
        ce158_load_limit(ce158.length, true);
    } else if (ce158_failed) {
        run(EXP_COMMAND_CLOSE_SD_FILE);
        return error(40);
    }
    if (kw.mode == LOAD_BASIC) return action(EXP_KW_ACTION_COPY_IN, 0, CE150_ROM, 1, ST_CE150_ROM);
    W[W_LENGTH_PORT] = 0;
    W[W_LENGTH_PORT + 1] = 4;
    if (run(EXP_COMMAND_READ_FROM_SD_FILE) != EXP_STATUS_SUCCESS || W[W_LENGTH_PORT + 1] != 4) {
        run(EXP_COMMAND_CLOSE_SD_FILE);
        return done();
    }
    call = (uint16_t)((W[2] << 8) | W[3]);
    flags = 0;
    if (kw.mode == LOAD_M_HEADER && W[0] == 0xFF && W[1] == 'B') return segload_begin(call);
    if (kw.mode == LOAD_M_HEADER) {
        target = (uint16_t)((W[0] << 8) | W[1]);
        if (call != 0) flags = EXP_KW_LOAD_CALL;
    }
    return action(EXP_KW_ACTION_LOAD, flags, target, call, ST_NONE);
}

/* An "M" mode flag: M followed by a quote, a comma or the end. BASIC drops
 * the space, so "SDLOAD M F$" would read as the variable MF$ -- write
 * SDLOAD M,F$ for that. */
static bool m_flag(void) {
    uint8_t next;
    if (skip() != 'M') return false;
    next = kw.line[kw.pos + 1];
    if (next != '"' && next != ',' && next != CR) return false;
    kw.pos++;
    if (cur() == ',') kw.pos++;
    return true;
}

/* SDLOAD               browse, load the pick as what it is (BASIC or M)
 * SDLOAD name          as what it is (2026-11-16; before, always BASIC)
 * SDLOAD M             browse, load the pick using its header
 * SDLOAD M name[,addr] header, or explicit address
 * Anything malformed just returns (no error), as before. */
static uint8_t sdload(void) {
    const value_t *v;
    kw.mode = m_flag() ? LOAD_M_HEADER : LOAD_AUTO;
    if (skip() == CR) {
        if (is_ble()) return bl_browse(EXP_KW_BROWSE_PICK_L, ST_BL_LOAD_PICK); /* the server's folder */
        run(EXP_COMMAND_LIST_SD_DIR);
        return browse(EXP_KW_BROWSE_PICK_L, ST_LOAD_PICK);
    }
    if (!name_arg()) return fail_quietly();
    if (kw.mode == LOAD_M_HEADER && skip() == ',') {
        kw.pos++;
        if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.start)) return fail_quietly();
        kw.mode = LOAD_M_EXPLICIT;
    }
    return open_and_load();
}

/* The listing entry the user picked, trailing spaces trimmed, not
 * validated (it came from the card). */
static uint8_t load_picked(uint8_t index) {
    const uint8_t *record = W + 2 + (uint16_t)index * EXP_DIR_RECORD_SIZE;
    uint8_t len = 0;
    for (uint8_t i = 0; i < EXP_DIR_NAME_LEN; i++)
        if (record[i] != ' ') len = (uint8_t)(i + 1);
    if (len == 0) return done();
    memmove(W + 2, record, len);
    W[0] = 0;
    W[1] = len;
    return open_and_load();
}

/* BLSAVE's "create": starts a save to the connected peer, which answers
 * EXISTS for a file it already has unless -Y (or the Y/N prompt) said to
 * overwrite. An M file's size is known; a BASIC one is streamed by the ROM
 * and isn't. True to go ahead; false with the keyword's result in *out
 * (the Y/N prompt, or ERROR 40). */
static bool ble_put(uint8_t *out) {
    uint8_t *args = W + EXP_BLE_FILE_ARGS;
    uint32_t size = kw.mode == SAVE_BASIC ? 0xFFFFFFFFu : (uint32_t)(kw.end - kw.start) + 1u + CE158_HEADER_LEN;
    memcpy(W, kw.names, NAME_SLOT);
    args[0] = kw.mode == SAVE_BASIC ? EXP_BLE_KIND_BASIC : EXP_BLE_KIND_M;
    args[1] = kw.yflag ? EXP_BLE_FLAG_OVERWRITE : 0;
    args[2] = (uint8_t)(size >> 24);
    args[3] = (uint8_t)(size >> 16);
    args[4] = (uint8_t)(size >> 8);
    args[5] = (uint8_t)size;
    if (run(EXP_COMMAND_BLE_FILE_PUT) == EXP_STATUS_SUCCESS) return true;
    if (W[0] == EXP_BLE_ERR_EXISTS && !kw.yflag) *out = show_str("FILE EXISTS. OVERWRITE Y/N", ST_SAVE_CONFIRM);
    else *out = error(40);
    return false;
}

static uint8_t save_opened(void);

static uint8_t save_create(void) {
    uint8_t result;
    if (is_ble()) {
        if (!ble_put(&result)) return result;
        return show_line("BLSAVE: SAVING...", ST_PUT_SENDING); /* -> save_opened */
    } else {
        memcpy(W, kw.names, NAME_SLOT);
        if (run(EXP_COMMAND_CREATE_SD_FILE) != EXP_STATUS_SUCCESS) return done();
    }
    return save_opened();
}

/* The CE-158 header (ce158_file.h) of what's about to be saved: from..to
 * inclusive. False, with the file closed, if it couldn't be written. */
static bool save_header(uint8_t type, uint16_t from, uint16_t to, uint16_t last) {
    ce158_header_t h;
    h.type = type;
    h.load = from;
    h.length = (uint32_t)(to - from) + 1u;
    h.last = last;
    ce158_build(W, &h, kw.names + 2, kw.names[1]);
    W[W_LENGTH_PORT] = 0;
    W[W_LENGTH_PORT + 1] = CE158_HEADER_LEN;
    if (run(EXP_COMMAND_WRITE_TO_SD_FILE) == EXP_STATUS_SUCCESS) return true;
    run(EXP_COMMAND_CLOSE_SD_FILE);
    return false;
}

/* The SAVE into a file already open for WRITE_TO_SD_FILE (the card, or a
 * routed BLE transfer): the BASIC program, once its start and end are here
 * for the header, or kw.start..kw.end. */
static uint8_t save_opened(void) {
    if (kw.mode == SAVE_BASIC) return copy_in(BASIC_START_PTR, 4, ST_SAVE_PTRS);
    if (!save_header(CE158_MACHINE, kw.start, kw.end, kw.call ? kw.call : CE158_NO_START))
        return is_ble() ? error(40) : done();
    return action(EXP_KW_ACTION_SAVE, 0, kw.start, kw.end, ST_NONE);
}

/* The BASIC program's SAVE: its start and end pointers are at window offset
 * 0, the end's the FFH after the last line, which the format leaves out. A
 * program with no lines has nothing to put a header on: the FFH alone, as
 * before. The CE-150's own codes and INKEY$, always (basic_xlate.h). */
static uint8_t save_basic_sized(void) {
    uint16_t start = (uint16_t)((W[0] << 8) | W[1]), end = (uint16_t)((W[2] << 8) | W[3]);
    bool lines = end > start;
    if (lines && !save_header(CE158_BASIC, start, (uint16_t)(end - 1), end)) return is_ble() ? error(40) : done();
    basic_xlate_begin(BASIC_XLATE_SAVE, BASIC_XLATE_CE150 | BASIC_XLATE_BLKEY);
    if (!lines) return action(EXP_KW_ACTION_SAVE, EXP_KW_XFER_BASIC, 0, 0, ST_NONE);
    return action(EXP_KW_ACTION_SAVE, 0, start, (uint16_t)(end - 1), ST_NONE);
}

/* Asks before overwriting an existing file unless -Y. */
static uint8_t create_and_write(void) {
    memcpy(kw.names, W, NAME_SLOT);
    if (is_ble()) return save_create(); /* the peer answers EXISTS itself */
    if (run(EXP_COMMAND_OPEN_SD_FILE_READ) == EXP_STATUS_SUCCESS) {
        run(EXP_COMMAND_CLOSE_SD_FILE);
        if (!kw.yflag) return show_str("FILE EXISTS. OVERWRITE Y/N", ST_SAVE_CONFIRM);
    }
    return save_create();
}

/* SDSAVE                                  the BASIC program, as the last
 *                                         one SDLOAD loaded (ERROR 1 if none)
 * SDSAVE name[,-Y]                        the BASIC program
 * SDSAVE M name,start,end[,call][,-Y]     start..end inclusive
 * In the CE-158's format (ce158_file.h). */
static uint8_t sdsave(void) {
    const value_t *v;
    if (skip() == CR) { /* BLSAVE: as the last BLLOAD (2026-11-13) */
        if (!(is_ble() ? have_last_bl_load : have_last_load)) return error(1);
        memcpy(W, is_ble() ? last_bl_load : last_load, NAME_SLOT);
        kw.mode = SAVE_BASIC;
        return create_and_write(); /* asks before overwriting, as it will be there */
    }
    if (!m_flag()) {
        if (!name_arg() || !parse_yflag()) return fail();
        kw.mode = SAVE_BASIC;
        return create_and_write();
    }
    if (!name_arg() || skip() != ',') return fail();
    kw.pos++;
    if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.start) || skip() != ',') return fail();
    kw.pos++;
    if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.end) || kw.end < kw.start) return fail();
    kw.call = 0;
    if (skip() == ',') {
        kw.pos++;
        if (cur() == '-') {
            if (!dash_y()) return fail();
        } else if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.call) || !parse_yflag()) {
            return fail();
        }
    } else if (cur() != CR) {
        return fail();
    }
    kw.mode = SAVE_M;
    return create_and_write();
}

/* SDOPEN                     browse the open channels
 * SDOPEN name [FOR W] AS n   (or name [FOR W],n -- the only form for a name
 *                            that isn't a quoted literal, see literal_arg())
 * Read-only unless FOR W: then the file is created if it isn't there, and
 * an existing one is kept. FOR R says read-only explicitly. */
static uint8_t sdopen(void) {
    const value_t *v;
    if (skip() == CR) {
        run(EXP_COMMAND_SD_LIST_CHANNELS);
        return browse(0, ST_NONE);
    }
    if (!name_arg()) return fail();
    uint8_t mode = EXP_SD_OPEN_READ;
    skip();
    if (word("FOR")) {
        skip();
        if (word("W")) mode = EXP_SD_OPEN_WRITE;
        else if (!word("R")) return fail();
        skip();
    }
    if (!word("AS")) {
        if (skip() != ',') return fail();
        kw.pos++;
    }
    if (!expr(&v) || !to_channel(v)) return fail();
    memmove(W + 1, W, NAME_SLOT);
    W[0] = kw.channel;
    W[3 + W[2]] = mode;
    return run(EXP_COMMAND_SD_OPEN_CHANNEL) == EXP_STATUS_SUCCESS ? done() : error(40);
}

/* SDCLOSE n | SDCLOSE ALL */
static uint8_t sdclose(void) {
    const value_t *v;
    if (word("ALL")) {
        kw.channel = 0;
    } else if (!expr(&v) || !to_channel(v)) {
        return fail();
    }
    W[0] = kw.channel;
    run(EXP_COMMAND_SD_CLOSE_CHANNEL);
    return done();
}

/* ---- BASIC variables and values ----
 *
 * VAR_LOOKUP leaves the variable's D461H type byte at window offset 0
 * (bit 7 set = number; clear = string, low 7 bits = capacity) and its raw
 * storage after it: a number is 8 bytes of packed-BCD float (TRM
 * sec.5-3-1, the arithmetic register's own format), a string is inline
 * ASCII zero-padded to its capacity, with no length field (confirmed live)
 * -- its length is up to the first 0x00. SD files and the MCU log hold
 * value chunks instead ('N' + the 8 bytes, or 'S' + length + characters --
 * see pc_exp.h). */

static uint8_t var_size(uint8_t type) { return (type & 0x80) ? 8 : (uint8_t)(type & 0x7F); }

/* SD_READ_VALUE's chunk at window offset 0 -> raw storage for a variable
 * of `type`, at offset 0. False (ERROR 42) if the chunk's type doesn't
 * match or a string is longer than the capacity -- only possible from a
 * corrupted or hand-made file. */
static bool chunk_to_storage(uint8_t type) {
    uint8_t len;
    if (W[0] == 'N') {
        if (!(type & 0x80)) return false;
        memmove(W, W + 1, 8);
        return true;
    }
    if (W[0] != 'S' || (type & 0x80)) return false;
    len = W[1];
    if (len > var_size(type)) return false;
    memmove(W, W + 2, len);
    memset(W + len, 0, (size_t)(var_size(type) - len));
    return true;
}

/* A whole number as an 8-byte decimal (TRM sec.5-3-1); 10 mantissa digits
 * hold any 32-bit one. */
static void magnitude_to_decimal(uint32_t n, bool negative, uint8_t out[8]) {
    uint8_t digits[10], count = 0;
    memset(out, 0, 8);
    if (n == 0) return;
    while (n) {
        digits[count++] = (uint8_t)(n % 10);
        n /= 10;
    }
    out[0] = (uint8_t)(count - 1);
    out[1] = negative ? 0x80 : 0x00;
    for (uint8_t i = 0; i < count; i++) {
        uint8_t d = digits[count - 1 - i];
        out[2 + i / 2] |= (i & 1) ? d : (uint8_t)(d << 4);
    }
}

static void int_to_decimal(int16_t value, uint8_t out[8]) {
    magnitude_to_decimal((uint32_t)(value < 0 ? -(int32_t)value : value), value < 0, out);
}

/* An EVAL result in the window -> a value chunk at window offset 1. */
static void result_to_chunk(void) {
    if (W[4] == AR_STRING) {
        uint8_t len = W[7];
        if (len > VALUE_TEXT_MAX) len = VALUE_TEXT_MAX;
        for (uint8_t i = 0; i < len; i++)
            if (W[8 + i] == 0) len = i;
        memmove(W + 3, W + 8, len);
        W[1] = 'S';
        W[2] = len;
    } else {
        uint8_t reg[8];
        if (W[4] == AR_BINARY) int_to_decimal((int16_t)((W[5] << 8) | W[6]), reg);
        else memcpy(reg, W, 8);
        memcpy(W + 2, reg, 8);
        W[1] = 'N';
    }
}

/* SDPRINT [#]n,value[,value...] -- any BASIC expression, number or string,
 * written to the file as it's evaluated. */
static uint8_t print_next(void) {
    if (skip() != ',') return error(1);
    kw.pos++;
    if (skip() == CR || cur() == ',') return error(1);
    return eval_at(kw.raw[kw.pos], ST_PRINT_VALUE);
}

static uint8_t print_value(void) {
    uint8_t end = W[W_ACTION + EXP_KW_B_LO];
    result_to_chunk();
    W[0] = kw.channel;
    if (run(EXP_COMMAND_SD_WRITE_VALUE) != EXP_STATUS_SUCCESS) return error(40);
    while (cur() != CR && kw.raw[kw.pos] < end) kw.pos++;
    return skip() == ',' ? print_next() : done();
}

/* SDINPUT [#]n,var[,var...] -- one variable per round trip; a malformed
 * later variable is ERROR 1 after the earlier ones are done. */
static uint8_t input_next(void) {
    if (skip() != ',') return error(1);
    kw.pos++;
    if (!parse_var(&kw.var)) return error(1);
    return action(EXP_KW_ACTION_VAR_LOOKUP, 0, kw.var, 0, ST_INPUT_LOOKUP);
}

/* Past the end of the file the variable becomes 0 / blank. */
static uint8_t input_looked_up(void) {
    uint8_t type = W[0], status;
    W[0] = kw.channel;
    status = run(EXP_COMMAND_SD_READ_VALUE);
    if (status == EXP_STATUS_EOF) {
        memset(W, 0, var_size(type));
    } else if (status != EXP_STATUS_SUCCESS) {
        return error(40);
    } else if (!chunk_to_storage(type)) {
        return error(42);
    }
    return action(EXP_KW_ACTION_VAR_STORE, 0, 0, 0, ST_INPUT_VAR);
}

static uint8_t sdinput_sdprint(void) {
    if (!channel_arg()) return fail();
    return kw.id == KW_SDPRINT ? print_next() : input_next();
}

/* SDSKIP [#]n,count */
static uint8_t sdskip(void) {
    const value_t *v;
    uint16_t n;
    if (!channel_arg() || skip() != ',') return fail();
    kw.pos++;
    if (!expr(&v) || !to_uint(v, 0xFFFF, &n)) return fail();
    W[0] = kw.channel;
    W[1] = (uint8_t)(n >> 8);
    W[2] = (uint8_t)n;
    return run(EXP_COMMAND_SD_SKIP_VALUES) == EXP_STATUS_SUCCESS ? done() : error(40);
}

/* SDREAD [#]n,addr,len[,pos] | SDWRITE [#]n,addr,len[,pos] (2026-10-29) --
 * len raw bytes between RAM at addr and channel n's file, at pos or at the
 * channel's byte position, which then moves past them; 1K per round trip.
 * A read stops at the end of the file, leaving the rest of the RAM as it
 * was (SDPOS shows how far it got). Not the module's own window. */
static uint8_t sdread_next(void);
static uint8_t sdwrite_chunk_next(void);
static uint8_t copy_out(uint16_t addr, uint16_t len, uint8_t next);

static uint8_t sdread_sdwrite(void) {
    const value_t *v;
    kw.xfer_pos = EXP_SD_POS_CURRENT;
    if (!channel_arg() || skip() != ',') return fail();
    kw.pos++;
    if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.xfer_addr) || skip() != ',') return fail();
    kw.pos++;
    if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.xfer_left)) return fail();
    if (skip() == ',') {
        kw.pos++;
        if (!expr(&v) || !to_u32(v, EXP_SD_POS_CURRENT - 1, &kw.xfer_pos)) return fail();
    }
    if (skip() != CR) return fail();
    if ((uint32_t)kw.xfer_addr + kw.xfer_left > 0x10000u ||
        (kw.xfer_left && kw.xfer_addr < 0x8800u && kw.xfer_addr + kw.xfer_left > 0x8000u))
        return error(1);
    return kw.id == KW_SDREAD ? sdread_next() : sdwrite_chunk_next();
}

static uint16_t xfer_chunk(void) {
    return kw.xfer_left > EXP_MAX_TRANSFER_LEN ? EXP_MAX_TRANSFER_LEN : kw.xfer_left;
}

/* [channel][pos][len] at window offset 0, for READ_BYTES/WRITE_BYTES. */
static uint8_t run_bytes(uint8_t command, uint16_t len) {
    W[0] = kw.channel;
    for (int i = 0; i < 4; i++) W[1 + i] = (uint8_t)(kw.xfer_pos >> (24 - 8 * i));
    W[5] = (uint8_t)(len >> 8);
    W[6] = (uint8_t)len;
    kw.xfer_pos = EXP_SD_POS_CURRENT; /* the next chunk follows on */
    return run(command);
}

static uint8_t sdread_next(void) {
    uint16_t want = xfer_chunk(), got;
    uint8_t status;
    if (want == 0) return done();
    status = run_bytes(EXP_COMMAND_SD_READ_BYTES, want);
    if (status == EXP_STATUS_EOF) return done();
    if (status != EXP_STATUS_SUCCESS) return error(40);
    got = (uint16_t)((W[W_LENGTH_PORT] << 8) | W[W_LENGTH_PORT + 1]);
    kw.xfer_left = got < want ? 0 : (uint16_t)(kw.xfer_left - got);
    kw.xfer_addr = (uint16_t)(kw.xfer_addr + got);
    return copy_out((uint16_t)(kw.xfer_addr - got), got, ST_SDREAD_CHUNK);
}

static uint8_t sdwrite_chunk_next(void) {
    if (kw.xfer_left == 0) return done();
    return copy_in(kw.xfer_addr, xfer_chunk(), ST_SDWRITE_CHUNK);
}

/* COPY_IN left the chunk at window offset 0; the header goes in front. */
static uint8_t sdwrite_chunk(void) {
    uint16_t n = xfer_chunk();
    memmove(W + EXP_SD_BYTES_DATA, W, n);
    if (run_bytes(EXP_COMMAND_SD_WRITE_BYTES, n) != EXP_STATUS_SUCCESS) return error(40);
    kw.xfer_addr = (uint16_t)(kw.xfer_addr + n);
    kw.xfer_left = (uint16_t)(kw.xfer_left - n);
    return sdwrite_chunk_next();
}

/* STAGE | STAGE RAM | STAGE DEBUG | STAGE MCU */
static uint8_t stage(void) {
    if (skip() == CR) {
        if (run(EXP_COMMAND_ROM_GET_MODE) != EXP_STATUS_SUCCESS) return show_str("STAGE: MODE UNKNOWN", ST_FINISH);
        return show_str(W[0] == 1 ? "STAGE: RAM" : "STAGE: MCU", ST_FINISH);
    }
    if (word("RAM\r")) {
        /* Always copies (2026-09-29, the board owner's request): with a copy
         * already staged this refreshes it -- after a firmware update the
         * SRAM still holds the old ROM -- in one step, no STAGE MCU first.
         * Safe while Remap is on: the copy runs from the data window, which
         * the MCU has just restored from its own (new) image, and doesn't
         * touch 0x8800+ until the copy is verified. What does run from the
         * OLD image is its KW_STAGE, which jumps to the new window's routine:
         * so STAGE_COPY_ROUTINE_ABS, STAGE_DEBUG_FLAG and STAGE_BOOT_FLAG
         * must keep their addresses in rom.asm. (The boot hook still skips
         * a verified copy; only STAGE RAM typed or in a program refreshes.)
         * The keyboard hook's loop first, as for STAGE MCU (below). */
        kw.mode = 0;
        return action(EXP_KW_ACTION_COPY_IN, 0, 0x79D4, 1, ST_STAGE_RAM_HOOK);
    }
    if (word("DEBUG\r")) {
        kw.mode = 1;
        return action(EXP_KW_ACTION_COPY_IN, 0, 0x79D4, 1, ST_STAGE_RAM_HOOK);
    }
    /* With a keyboard hook armed (history, BLKBD), the loop it runs goes into
     * the MCU's own image first (2026-10-29): the boot hook only installs it
     * where it's missing, and a staged copy that has it leaves the MCU's
     * image -- fresh from flash after any MCU restart -- without it. So for
     * STAGE RAM and DEBUG too (2026-10-30): a refresh after a POWMAN wake
     * (an MCU restart) staged that bare image, and history was gone -- ROM1's
     * own loop (rom.asm KBD_ENTRY) -- until the next power-on. */
    if (word("MCU\r")) return action(EXP_KW_ACTION_COPY_IN, 0, 0x79D4, 1, ST_STAGE_MCU_HOOK);
    return error(1);
}

static uint8_t stage_mcu(void) {
    run(EXP_COMMAND_ROM_FROM_MCU);
    return show_str("STAGE: MCU", ST_FINISH);
}

/* ROMRPLC (2026-10-16): the PC-1500's own ROM (C000H-FFFFH) replaced by a
 * 16K image kept in MCU flash -- romrplc.h.
 *   ROMRPLC                      the image's name, and whether it's on and from where
 *   ROMRPLC LOAD [name]          an image off the card (no name: browse, L loads)
 *   ROMRPLC ENABLE | DISABLE     switch to it or back: Y/N, then a reset
 *   ROMRPLC STAGEMCU | STAGERAM  where it's served from; switches now if it's on
 * BASIC tokenizes LOAD, and this module's own STAGE inside STAGEMCU and
 * STAGERAM; detokenize() has put them back. Every switch ends in a reset
 * (EXP_KW_ACTION_REBOOT): what's on the stack may point into code the new
 * ROM doesn't have. */
static uint8_t romrplc_load(void) {
    if (run(EXP_COMMAND_ROMRPLC_LOAD) == EXP_STATUS_SUCCESS) return show_str("ROMRPLC: LOADED", ST_FINISH);
    switch (W[0]) {
        case EXP_ROMRPLC_LOAD_ENABLED: return show_str("ROMRPLC: DISABLE FIRST", ST_FINISH);
        case EXP_ROMRPLC_LOAD_OPEN: return show_str("ROMRPLC: NO SUCH FILE", ST_FINISH);
        case EXP_ROMRPLC_LOAD_SIZE: return show_str("ROMRPLC: NOT A 16K ROM", ST_FINISH);
        case EXP_ROMRPLC_LOAD_READ: return show_str("ROMRPLC: SD READ ERROR", ST_FINISH);
        default: return show_str("ROMRPLC: FLASH ERROR", ST_FINISH);
    }
}

/* The listing entry picked, as load_picked() takes it. */
static uint8_t romrplc_picked(uint8_t index) {
    const uint8_t *record = W + 2 + (uint16_t)index * EXP_DIR_RECORD_SIZE;
    uint8_t len = 0;
    for (uint8_t i = 0; i < EXP_DIR_NAME_LEN; i++)
        if (record[i] != ' ') len = (uint8_t)(i + 1);
    if (len == 0) return done();
    memmove(W + 2, record, len);
    W[0] = 0;
    W[1] = len;
    return romrplc_load();
}

/* "ROMRPLC: ON MCU A04.BIN" -- the name cut to fit the line. */
static uint8_t romrplc_status(uint8_t flags) {
    char line[LINE_WIDTH + 1];
    uint8_t n = W[5], len;
    if (!(flags & EXP_ROMRPLC_LOADED)) return show_str("ROMRPLC: NO IMAGE", ST_FINISH);
    len = (uint8_t)snprintf(line, sizeof line, "ROMRPLC: %s %s ", (flags & EXP_ROMRPLC_ENABLED) ? "ON" : "OFF",
                            (flags & EXP_ROMRPLC_FROM_RAM) ? "RAM" : "MCU");
    if (n > LINE_WIDTH - len) n = (uint8_t)(LINE_WIDTH - len);
    memcpy(line + len, W + 6, n);
    return show((const uint8_t *)line, (uint8_t)(len + n), ST_FINISH);
}

/* A change to `want` (EXP_ROMRPLC_ENABLED | EXP_ROMRPLC_FROM_RAM) from
 * `flags`: saved straight away while replacement stays off, otherwise
 * asked about first, since it resets the PC-1500. */
static uint8_t romrplc_change(uint8_t flags, uint8_t want) {
    const uint8_t mask = EXP_ROMRPLC_ENABLED | EXP_ROMRPLC_FROM_RAM;
    if (!(flags & EXP_ROMRPLC_LOADED)) return show_str("ROMRPLC: NO IMAGE", ST_FINISH);
    if ((flags & mask) == want) return romrplc_status(flags);
    if (want & EXP_ROMRPLC_ENABLED) {
        if ((want & EXP_ROMRPLC_FROM_RAM) && !(flags & EXP_ROMRPLC_SRAM_OK))
            return show_str("ROMRPLC: NO SRAM ROM", ST_FINISH);
    }
    if (!(flags & EXP_ROMRPLC_ENABLED) && !(want & EXP_ROMRPLC_ENABLED)) {
        W[0] = want; /* only the source changed, nothing is switched */
        if (run(EXP_COMMAND_ROMRPLC_SET) != EXP_STATUS_SUCCESS) return show_str("ROMRPLC: FLASH ERROR", ST_FINISH);
        return show_str(want & EXP_ROMRPLC_FROM_RAM ? "ROMRPLC: SOURCE RAM" : "ROMRPLC: SOURCE MCU", ST_FINISH);
    }
    kw.mode = want;
    return show_str("RESETS PC-1500. OK? Y/N", ST_RPLC_CONFIRM);
}

static uint8_t romrplc_switch(void);
static uint8_t romrplc_stage_out(void);

static uint8_t romrplc_confirmed(uint8_t answer) {
    if (answer != KEY_Y) return done();
    /* The module ROM back on the MCU first, as STAGE MCU does it: now,
     * while the ROM waits here halted, not during the REBOOT action, whose
     * poll loop at 8800H+ would run off the bus in the moment between GP1
     * dropping the SRAM and GP2 handing the range to the MCU. A staged
     * copy holds the old ROM's keyboard loop anyway (monitor.c
     * RestoreModuleRom()). */
    run(EXP_COMMAND_ROM_FROM_MCU);
    if ((kw.mode & (EXP_ROMRPLC_ENABLED | EXP_ROMRPLC_FROM_RAM)) == (EXP_ROMRPLC_ENABLED | EXP_ROMRPLC_FROM_RAM)) {
        /* STAGERAM: the image into the SRAM first, checked (pc_exp.h
         * EXP_COMMAND_ROMRPLC_STAGE). Bus 0000H-3FFFH is the SRAM's C000H
         * copy meanwhile; nothing here touches it but these copies. */
        W[0] = EXP_ROMRPLC_STAGE_BEGIN;
        if (run(EXP_COMMAND_ROMRPLC_STAGE) != EXP_STATUS_SUCCESS) return show_str("ROMRPLC: CAN'T STAGE", ST_FINISH);
        kw.chunk = 0;
        return romrplc_stage_out();
    }
    return romrplc_switch();
}

/* The saved state changed, then the reset (EXP_KW_ACTION_REBOOT) with the
 * new base ROM switched in while the ROM waits (ST_RPLC_SWITCH). */
static uint8_t romrplc_switch(void) {
    W[0] = kw.mode;
    if (run(EXP_COMMAND_ROMRPLC_SET) != EXP_STATUS_SUCCESS) return show_str("ROMRPLC: FLASH ERROR", ST_FINISH);
    return action(EXP_KW_ACTION_REBOOT, 0, 0, 0, ST_RPLC_SWITCH);
}

#define RPLC_STAGE_CHUNK 1024u
#define RPLC_STAGE_CHUNKS 16u

/* The window back to the bank that was in, and why it stopped. */
static uint8_t romrplc_stage_fail(void) {
    W[0] = EXP_ROMRPLC_STAGE_END;
    run(EXP_COMMAND_ROMRPLC_STAGE);
    return show_str("ROMRPLC: STAGING FAILED", ST_FINISH);
}

/* The next 1K out to 0000H + 1K * kw.chunk. */
static uint8_t romrplc_stage_out(void) {
    if (run(EXP_COMMAND_ROMRPLC_STAGE_NEXT) != EXP_STATUS_SUCCESS) return romrplc_stage_fail();
    return copy_out((uint16_t)(kw.chunk * RPLC_STAGE_CHUNK), RPLC_STAGE_CHUNK, ST_RPLC_STAGED);
}

static uint8_t romrplc_staged(void) {
    if (++kw.chunk < RPLC_STAGE_CHUNKS) return romrplc_stage_out();
    kw.chunk = 0;
    return copy_in(0, RPLC_STAGE_CHUNK, ST_RPLC_CHECK); /* now all of it read back */
}

static uint8_t romrplc_checked(void) {
    if (run(EXP_COMMAND_ROMRPLC_STAGE_CHECK) != EXP_STATUS_SUCCESS) return romrplc_stage_fail();
    if (++kw.chunk < RPLC_STAGE_CHUNKS)
        return copy_in((uint16_t)(kw.chunk * RPLC_STAGE_CHUNK), RPLC_STAGE_CHUNK, ST_RPLC_CHECK);
    W[0] = EXP_ROMRPLC_STAGE_END;
    if (run(EXP_COMMAND_ROMRPLC_STAGE) != EXP_STATUS_SUCCESS) return show_str("ROMRPLC: STAGING FAILED", ST_FINISH);
    return romrplc_switch();
}

/* ROMVER (2026-10-16): the CRC-32 of the PC-1500's own ROM as it reads now
 * (C000H-FFFFH -- the replacement while ROMRPLC is on), and which revision
 * that is. Read 1K at a time with COPY_IN. Checksums from the dumps in
 * Documents/PC1500 (S1500ROM.BIN, PC-1500.ROM, ROM1.BIN); no A02 dump is
 * known yet -- add it here when one turns up. */
#define ROMVER_BASE 0xC000u
#define ROMVER_CHUNK 1024u
#define ROMVER_CHUNKS 16u

static const struct {
    uint32_t crc;
    const char *name;
} kRomRevisions[] = {
    {0xA4713655u, "A01"},
    {0xD480B50Du, "A03"},
    {0xDCA8F879u, "A04"},
};

static uint8_t romver_chunk(void) {
    char line[LINE_WIDTH + 1];
    const char *name = "UNKNOWN";
    uint32_t crc;
    for (uint16_t i = 0; i < ROMVER_CHUNK; i++) {
        kw.crc ^= W[i];
        for (int k = 0; k < 8; k++) kw.crc = (kw.crc >> 1) ^ (0xEDB88320u & (0u - (kw.crc & 1u)));
    }
    if (++kw.chunk < ROMVER_CHUNKS)
        return copy_in((uint16_t)(ROMVER_BASE + kw.chunk * ROMVER_CHUNK), ROMVER_CHUNK, ST_ROMVER_CHUNK);
    crc = ~kw.crc;
    for (size_t i = 0; i < sizeof kRomRevisions / sizeof kRomRevisions[0]; i++)
        if (kRomRevisions[i].crc == crc) name = kRomRevisions[i].name;
    snprintf(line, sizeof line, "ROMVER: %s %08lX", name, (unsigned long)crc);
    return show_str(line, ST_FINISH);
}

static uint8_t romrplc(void) {
    uint8_t flags, src;
    if (run(EXP_COMMAND_ROMRPLC_INFO) != EXP_STATUS_SUCCESS) return show_str("ROMRPLC: NOT ON THIS BOARD", ST_FINISH);
    flags = W[0];
    /* Saved as on but not really on (the GreenPAK lost it): off, so that
     * ENABLE switches it on again properly, with its reset. */
    if (!(flags & EXP_ROMRPLC_ACTIVE)) flags &= (uint8_t)~EXP_ROMRPLC_ENABLED;
    src = flags & EXP_ROMRPLC_FROM_RAM;
    if (skip() == CR) return romrplc_status(flags);
    if (word("LOAD")) {
        if (flags & EXP_ROMRPLC_ENABLED) return show_str("ROMRPLC: DISABLE FIRST", ST_FINISH);
        if (skip() == CR) {
            run(EXP_COMMAND_LIST_SD_DIR);
            return browse(EXP_KW_BROWSE_PICK_L, ST_RPLC_PICK);
        }
        if (!name_arg() || skip() != CR) return fail();
        return romrplc_load();
    }
    if (word("ENABLE\r")) return romrplc_change(flags, EXP_ROMRPLC_ENABLED | src);
    if (word("DISABLE\r")) return romrplc_change(flags, src);
    if (word("STAGEMCU\r")) return romrplc_change(flags, flags & EXP_ROMRPLC_ENABLED);
    if (word("STAGERAM\r")) return romrplc_change(flags, (flags & EXP_ROMRPLC_ENABLED) | EXP_ROMRPLC_FROM_RAM);
    return error(1);
}

/* ECUPDATE [name] (2026-11-19): new firmware for this board from an update
 * file on the card (fw_update.h; no name: browse, L picks). The file's
 * board and version are shown -- "CARD FW 0.19. PROCEED?" -- and anything
 * but Y leaves everything as it was. Then the image is staged in the MCU's
 * own flash a step at a time, with a progress line (BREAK stops it, still
 * harmless), checked, and installed while the ROM waits in REBOOT: the MCU
 * restarts into it and the PC-1500 resets, as ECINIT does. */
static uint8_t ecupdate_failed(uint8_t why, uint8_t board) {
    char line[LINE_WIDTH + 1];
    switch (why) {
        case EXP_FW_ERR_OPEN: return show_str("ECUPDATE: NO SUCH FILE", ST_FINISH);
        case EXP_FW_ERR_NOT_FW: return show_str("ECUPDATE: NOT AN UPDATE", ST_FINISH);
        case EXP_FW_ERR_BOARD:
            snprintf(line, sizeof line, "ECUPDATE: FOR %s", fw_board_name(board));
            return show_str(line, ST_FINISH);
        case EXP_FW_ERR_SIZE: return show_str("ECUPDATE: TOO BIG", ST_FINISH);
        case EXP_FW_ERR_ROOM: return show_str("ECUPDATE: LOGSIZE TOO BIG", ST_FINISH);
        case EXP_FW_ERR_READ: return show_str("ECUPDATE: SD READ ERROR", ST_FINISH);
        case EXP_FW_ERR_CRC: return show_str("ECUPDATE: BAD CRC", ST_FINISH);
        case EXP_FW_ERR_FLASH: return show_str("ECUPDATE: FLASH ERROR", ST_FINISH);
        default: return show_str("ECUPDATE: FAILED", ST_FINISH);
    }
}

static uint8_t ecupdate_open(void) {
    char line[LINE_WIDTH + 1], version[FW_VERSION_LEN + 1];
    if (run(EXP_COMMAND_FW_OPEN) != EXP_STATUS_SUCCESS) return ecupdate_failed(W[0], W[1]);
    memcpy(version, W + 1, FW_VERSION_LEN);
    version[FW_VERSION_LEN] = 0;
    snprintf(line, sizeof line, "%s FW %s. PROCEED?", fw_board_name(W[0]), version);
    return show_str(line, ST_UPD_CONFIRM);
}

/* The listing entry picked, as romrplc_picked() takes it. */
static uint8_t ecupdate_picked(uint8_t index) {
    const uint8_t *record = W + 2 + (uint16_t)index * EXP_DIR_RECORD_SIZE;
    uint8_t len = 0;
    for (uint8_t i = 0; i < EXP_DIR_NAME_LEN; i++)
        if (record[i] != ' ') len = (uint8_t)(i + 1);
    if (len == 0) return done();
    memmove(W + 2, record, len);
    W[0] = 0;
    W[1] = len;
    return ecupdate_open();
}

static uint8_t ecupdate(void) {
    if (skip() == CR) {
        run(EXP_COMMAND_LIST_SD_DIR);
        return browse(EXP_KW_BROWSE_PICK_L, ST_UPD_PICK);
    }
    if (!name_arg() || skip() != CR) return fail();
    return ecupdate_open();
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* A line shown, then on at `next` (one POLL; BREAK is its answer). */
static uint8_t ecupdate_line(const char *text, bool first, uint8_t next) {
    memset(W, ' ', LINE_WIDTH);
    memcpy(W, text, strlen(text));
    return action(EXP_KW_ACTION_POLL, (uint8_t)((first ? EXP_KW_POLL_CLEAR : 0) | EXP_KW_POLL_SHOW), 0, 0, next);
}

/* The next 16K staged: "ECUPDATE: 16384/852848", or once it's all there
 * and checked, the install. */
static uint8_t ecupdate_step(bool first) {
    char line[LINE_WIDTH + 1];
    if (run(EXP_COMMAND_FW_STAGE) != EXP_STATUS_SUCCESS) return ecupdate_failed(W[0], W[1]);
    if (W[0]) return ecupdate_line("INSTALLING: KEEP POWER ON", false, ST_UPD_INSTALL);
    snprintf(line, sizeof line, "ECUPDATE: %lu/%lu", (unsigned long)be32(W + 1), (unsigned long)be32(W + 5));
    return ecupdate_line(line, first, ST_UPD_STAGE);
}

/* MLOG | MLOG VIEW | MLOG VERBOSE | MLOG QUIET | MLOG CLEAR (or RESET, its first name)
 * | MLOG MODULE (the card: a diagnostic BGM220S build's log, read over SWD) */
static uint8_t mlog(void) {
    if (skip() == CR) {
        run(EXP_COMMAND_LOG_GET_INFO_ENABLED);
        return show_str(W[0] ? "MLOG: VERBOSE" : "MLOG: QUIET", ST_FINISH);
    }
    if (word("VIEW\r")) { /* in HELP's viewer (2026-11-18): Left/Right scroll an entry */
        if (run(EXP_COMMAND_LOG_LIST) != EXP_STATUS_SUCCESS) return error(1);
        return action(EXP_KW_ACTION_TERM, 0, 0, 0, ST_HELP_TERM);
    }
    if (word("VERBOSE\r") || word("QUIET\r")) {
        W[0] = kw.line[0] == 'V';
        run(EXP_COMMAND_LOG_SET_INFO_ENABLED);
        return done();
    }
    if (word("CLEAR\r") || word("RESET\r")) {
        run(EXP_COMMAND_LOG_CLEAR);
        return done();
    }
    if (word("MODULE\r")) {
        static const char *const why[] = {"", "NO SWD", "NO LOG", "READ FAILED"};
        char line[32];
        if (run(EXP_COMMAND_LOG_MODULE) != EXP_STATUS_SUCCESS) return error(1);
        if (W[0] == 0)
            snprintf(line, sizeof line, "MLOG MODULE: %u NEW, %u LOST", W[1] | W[2] << 8, W[3] | W[4] << 8);
        else
            snprintf(line, sizeof line, "MLOG MODULE: %s", W[0] < 4 ? why[W[0]] : "?");
        return show_str(line, ST_FINISH);
    }
    return error(1);
}

/* MLOGMSG text -- any string expression; the log command takes a string
 * chunk ('S', length, characters) at window offset 1. */
static uint8_t mlogmsg(void) {
    const value_t *v;
    if (!expr(&v) || !is_string(v) || skip() != CR) return fail();
    if (v->len == 0) return error(1);
    W[1] = 'S';
    W[2] = v->len;
    memcpy(W + 3, v->text, v->len);
    run(EXP_COMMAND_LOG_USER_MESSAGE);
    return done();
}

/* ---- MCONF ---- */

/* Setting names as typed, with their MCU_CONFIG_* numbers (mcu_config.h).
 * The functions below take an index into this table. */
static const struct {
    uint8_t id;
    const char *name;
    uint16_t max;
    bool minus_one; /* -1 is allowed too, stored as 0xFFFF */
} kSettings[] = {
#ifndef PC1500_NO_CYW43
    {MCU_CONFIG_LED, "LED", 1}, /* the Pico 2 W's LED, on the CYW43: not on the card */
#endif
    {MCU_CONFIG_SLEEPWAIT, "SLEEPWAIT", 60000, true}, /* ms awake after a keyword; -1 never sleeps */
    {MCU_CONFIG_LOGSIZE, "LOGSIZE", 65535}, /* KB; the MCU checks the real range (multiple of 4,
                                               8 up to what fits in its flash) and starts a fresh log */
    {MCU_CONFIG_AUTOSTAGE, "AUTOSTAGE", 1}, /* STAGE RAM at power-on/reset */
    {MCU_CONFIG_BLKBD, "BLKBD", 1},         /* the external keyboard's driver at power-on/reset */
    {MCU_CONFIG_POWMANDELAY, "POWMANDELAY", 65534, true}, /* s after SLEEPWAIT to POWMAN sleep;
                                                             0 at once, -1 never */
    {MCU_CONFIG_KBDLAYOUT, "KBDLAYOUT", KBD_COUNTRY_US}, /* the external keyboard's layout as its HID
                                                           country code: 33 US, 8 French, 9 German,
                                                           25 Spanish, 2 Belgian (and 0, US) */
    {MCU_CONFIG_HISTORY, "HISTORY", 1}, /* the command history (from the next power-on/reset) */
#ifndef PC1500_SD_SPI
    {MCU_CONFIG_BRIDGEINT, "BRIDGEINT", 1}, /* the SD bridge's INT pin (from the next power-on/reset);
                                               no bridge on the card */
#endif
    {MCU_CONFIG_TIMESYNC, "TIMESYNC", 1},   /* WFCON/BLCON set the clock */
    {MCU_CONFIG_BLDISP, "BLDISP", 1},       /* the screen to the app's Screen pane: ZIP's game
                                               BASIC's, ZIP's, SSH's (screen.h) */
    {MCU_CONFIG_BLDEBUG, "BLDEBUG", 1},     /* debug output and MLOG lines to the app's Debug pane
                                               (debug_fwd.h) */
};
#define SETTING_COUNT (sizeof kSettings / sizeof kSettings[0])

static bool config_get(uint8_t id, uint16_t *value) {
    W[0] = kSettings[id].id;
    if (run(EXP_COMMAND_CONFIG_GET) != EXP_STATUS_SUCCESS) return false;
    *value = (uint16_t)((W[1] << 8) | W[2]);
    return true;
}

/* "NAME=value" into `out`; returns its length. */
static uint8_t format_setting(uint8_t id, uint16_t value, uint8_t *out) {
    char digits[6];
    uint8_t len = (uint8_t)strlen(kSettings[id].name), n = 0;
    memcpy(out, kSettings[id].name, len);
    out[len++] = '=';
    if (kSettings[id].minus_one && value == 0xFFFF) {
        out[len++] = '-';
        out[len++] = '1';
        return len;
    }
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (n) out[len++] = (uint8_t)digits[--n];
    return len;
}

/* The settings that are text rather than numbers (mcu_config.h): MCONF
 * HOSTNAME (2026-09-28), the BLE name, and TZ (2026-10-08), the time
 * zone for the clock set from SNTP -- an IANA name or a POSIX rule, which
 * the MCU checks. */
static const struct {
    const char *name;
    uint8_t get, set;
} kTextSettings[] = {
    {"HOSTNAME", EXP_COMMAND_CONFIG_HOSTNAME_GET, EXP_COMMAND_CONFIG_HOSTNAME_SET},
    {"TZ", EXP_COMMAND_CONFIG_TZ_GET, EXP_COMMAND_CONFIG_TZ_SET},
};
#define TEXT_SETTING_COUNT (sizeof kTextSettings / sizeof kTextSettings[0])

/* "NAME=text" into `out` (cut to a line), or 0 if the MCU can't say. */
static uint8_t text_setting_line(uint8_t id, uint8_t *out) {
    uint8_t len, n = (uint8_t)strlen(kTextSettings[id].name);
    if (run(kTextSettings[id].get) != EXP_STATUS_SUCCESS) return 0;
    len = W[0] > LINE_WIDTH - n - 1 ? (uint8_t)(LINE_WIDTH - n - 1) : W[0];
    memmove(out + n + 1, W + 1, len);
    memcpy(out, kTextSettings[id].name, n);
    out[n] = '=';
    return (uint8_t)(n + 1 + len);
}

/* MCONF                      browse every setting
 * MCONF NAME                 show one
 * MCONF NAME=value           set one (saved in the MCU's flash)
 * MCONF HOSTNAME="name"      the BLE name, 1-15 characters
 * MCONF TZ="zone"            the time zone, e.g. "America/Los_Angeles" */
static uint8_t mconf(void) {
    const value_t *v;
    uint8_t id, text[LINE_WIDTH];
    uint16_t value;
    if (skip() == CR) {
        /* A listing in LIST_SD_DIR's shape: count, 30-byte records (the
         * first 26 bytes are the displayed line), then a summary line. */
        uint8_t line[LINE_WIDTH], count = 0, texts[TEXT_SETTING_COUNT][LINE_WIDTH], text_len[TEXT_SETTING_COUNT];
        uint16_t values[SETTING_COUNT];
        bool have[SETTING_COUNT];
        /* all reads first: they use the window's first bytes */
        for (id = 0; id < SETTING_COUNT; id++) have[id] = config_get(id, &values[id]);
        for (id = 0; id < TEXT_SETTING_COUNT; id++) text_len[id] = text_setting_line(id, texts[id]);
        for (id = 0; id < SETTING_COUNT + TEXT_SETTING_COUNT; id++) {
            uint8_t *record = W + 2 + (uint16_t)count * EXP_DIR_RECORD_SIZE;
            if (id >= SETTING_COUNT) { /* the text ones last */
                uint8_t t = (uint8_t)(id - SETTING_COUNT);
                if (text_len[t] == 0) continue;
                memset(record, 0, EXP_DIR_RECORD_SIZE);
                memset(record, ' ', LINE_WIDTH);
                memcpy(record, texts[t], text_len[t]);
                count++;
                continue;
            }
            if (!have[id]) continue;
            memset(line, ' ', sizeof line);
            format_setting(id, values[id], line);
            memset(record, 0, EXP_DIR_RECORD_SIZE);
            memcpy(record, line, sizeof line);
            count++;
        }
        W[0] = 0;
        W[1] = count;
        memset(W + 2 + (uint16_t)count * EXP_DIR_RECORD_SIZE, ' ', EXP_DIR_SUMMARY_LEN);
        memcpy(W + 2 + (uint16_t)count * EXP_DIR_RECORD_SIZE, "MCONF NAME=VALUE TO SET", 23);
        return browse(0, ST_NONE);
    }
    for (id = 0; id < SETTING_COUNT; id++) {
        uint8_t start = kw.pos;
        if (word(kSettings[id].name) && (cur() == '=' || cur() == CR)) break;
        kw.pos = start;
    }
    if (id == SETTING_COUNT) {
        for (id = 0; id < TEXT_SETTING_COUNT; id++) {
            uint8_t start = kw.pos;
            if (word(kTextSettings[id].name) && (cur() == '=' || cur() == CR)) break;
            kw.pos = start;
        }
        if (id == TEXT_SETTING_COUNT) return error(1);
        if (cur() == CR) {
            uint8_t len = text_setting_line(id, text);
            return len ? show(text, len, ST_FINISH) : error(1);
        }
        kw.pos++; /* '=' */
        if (!expr(&v) || !is_string(v) || skip() != CR) return fail();
        W[0] = v->len;
        memcpy(W + 1, v->text, v->len);
        return run(kTextSettings[id].set) == EXP_STATUS_SUCCESS ? done() : error(1);
    }
    if (cur() == CR) {
        if (!config_get(id, &value)) return error(1);
        return show(text, format_setting(id, value, text), ST_FINISH);
    }
    kw.pos++; /* '=' */
    if (kSettings[id].minus_one) {
        int32_t n;
        if (!expr(&v) || !to_int(v, -1, kSettings[id].max, &n) || skip() != CR) return fail();
        value = n < 0 ? 0xFFFF : (uint16_t)n;
    } else if (!expr(&v) || !to_uint(v, kSettings[id].max, &value) || skip() != CR) {
        return fail();
    }
    if (kSettings[id].id == MCU_CONFIG_KBDLAYOUT && !kbd_seq_country_supported(value)) return error(1);
    W[0] = kSettings[id].id;
    W[1] = (uint8_t)(value >> 8);
    W[2] = (uint8_t)value;
    if (run(EXP_COMMAND_CONFIG_SET) != EXP_STATUS_SUCCESS) return error(1);
    if (kSettings[id].id == MCU_CONFIG_BLKBD && value == 0) {
        /* The keyboard's driver off at once: 79D4H = 0 (rom.asm KBD_ARM)
         * hands KEYSCAN_WAIT back to ROM1's own loop -- the driver would
         * otherwise go on reading a window byte nothing keeps up now (and a
         * sleeping MCU's window doesn't read as 0). */
        W[0] = 0;
        return action(EXP_KW_ACTION_COPY_OUT, 0, 0x79D4, 1, ST_FINISH);
    }
    return done();
}

/* ---- FNSAVE / FNLOAD / STSAVE / STLOAD ----
 *
 * Kept in the MCU's flash (mcu_store.h), one set of each. A store starts
 * with a header page -- a magic and, for the state, where to resume -- and
 * its data follows at offset 256. The header is written last, so a save
 * that fails part-way leaves no valid store. */

#define STORE_DATA 256
#define FN_KEYS_LEN 195 /* ending just before the BASIC program (FNCLR in rom.asm) */
#define STATE_CHUNK 1024
#define STATE_FINAL_A 30  /* 7800H: the stack page -- and 7C00H, which */
#define STATE_FINAL_B 31  /* mirrors it on a base PC-1500: both via RESTORE */

static bool store(uint8_t command, uint8_t slot, uint16_t offset, uint16_t len) {
    uint8_t *p = W + EXP_STORE_PARAMS;
    p[0] = slot;
    p[1] = (uint8_t)(offset >> 8);
    p[2] = (uint8_t)offset;
    p[3] = (uint8_t)(len >> 8);
    p[4] = (uint8_t)len;
    return run(command) == EXP_STATUS_SUCCESS;
}

static uint8_t copy_in(uint16_t addr, uint16_t len, uint8_t next) {
    return action(EXP_KW_ACTION_COPY_IN, 0, addr, len, next);
}

static uint8_t copy_out(uint16_t addr, uint16_t len, uint8_t next) {
    return action(EXP_KW_ACTION_COPY_OUT, 0, addr, len, next);
}

/* Writes the 16-byte header -- `magic`, then whatever the caller put at
 * window offset 4 -- at the start of the store. */
static bool write_header(uint8_t slot, const char *magic) {
    memcpy(W, magic, 4);
    return store(EXP_COMMAND_STORE_WRITE, slot, 0, 16);
}

/* Reads a store's header into the window; false if there's no valid one. */
static bool read_header(uint8_t slot, const char *magic) {
    return store(EXP_COMMAND_STORE_READ, slot, 0, 16) && memcmp(W, magic, 4) == 0;
}

static uint16_t basic_start(void) { return (uint16_t)((W[0] << 8) | W[1]); }

/* FNSAVE: the 195 bytes of function-key definitions (with the reserve
 * pointers), ending just before the BASIC program (whose start is at
 * 7865H). */
static uint8_t fn_save_data(void) {
    if (!store(EXP_COMMAND_STORE_ERASE, EXP_STORE_SLOT_FNKEYS, 0, 0)) return error(40);
    if (!store(EXP_COMMAND_STORE_WRITE, EXP_STORE_SLOT_FNKEYS, STORE_DATA, FN_KEYS_LEN)) return error(40);
    memset(W + 4, 0, 12);
    if (!write_header(EXP_STORE_SLOT_FNKEYS, "FNK1")) return error(40);
    return done();
}

/* FNLOAD: back to the same place relative to the program start (which may
 * have moved since, with different RAM fitted). ERROR 40 if nothing was
 * saved. */
static uint8_t fnload(void) {
    if (!read_header(EXP_STORE_SLOT_FNKEYS, "FNK1")) return error(40);
    return copy_in(BASIC_START_PTR, 2, ST_FN_LOAD_PTR);
}

static uint8_t fn_load_data(void) {
    uint16_t start = basic_start();
    if (!store(EXP_COMMAND_STORE_READ, EXP_STORE_SLOT_FNKEYS, STORE_DATA, FN_KEYS_LEN)) return error(40);
    return copy_out((uint16_t)(start - FN_KEYS_LEN), FN_KEYS_LEN, ST_FINISH);
}

/* STSAVE ALL (2026-11-19, the internal card): the four banks besides the
 * one in 0000H-3FFFH as well, 16K each in bank order in their own store
 * (EXP_STORE_SLOT_STBANKS), each switched in through 0000H-3FFFH for its
 * copies and the bank that was in put back after; and, in the state store
 * just past 0000H-7FFFH, a record: that bank, then each bank's BASIC
 * pointers (EXP_COMMAND_BANK_PTRS_GET). The header's byte 9 says it's an
 * ALL save, so STLOAD restores whichever kind is there. */
#define STATE_ALL 0x01 /* header byte 9 */
#define STATE_BANKS_REC (STORE_DATA + (STATE_FINAL_B + 1) * STATE_CHUNK)
#define BANK_CHUNKS (16384 / STATE_CHUNK)
#define OTHER_BANKS (EXP_BANK_COUNT - 1)

/* The n-th bank (0-3) besides the one that was in (st_rec[0]). */
static uint8_t other_bank(uint8_t n) { return (uint8_t)(n < kw.st_rec[0] ? n : n + 1); }

static bool select_bank(uint8_t bank) {
    W[0] = bank;
    return run(EXP_COMMAND_BANK_SELECT) == EXP_STATUS_SUCCESS;
}

/* A failure with another bank in: the one that was in back first. */
static uint8_t state_bank_fail(void) {
    select_bank(kw.st_rec[0]);
    return error(40);
}

/* STSAVE [ALL]: all of 0000H-7FFFH, 1K at a time, plus where this
 * statement is and the stack pointer (the ROM's KW_START left both in the
 * action block), so STLOAD can resume right after it. ALL only on a card,
 * whose banks it adds (above). */
static uint8_t stsave(void) {
    const uint8_t *a = W + W_ACTION;
    kw.saved_pos[0] = a[EXP_KW_TEXT_HI];
    kw.saved_pos[1] = a[EXP_KW_TEXT_LO];
    kw.saved_pos[2] = a[EXP_KW_END];
    kw.saved_pos[3] = a[EXP_KW_S_HI];
    kw.saved_pos[4] = a[EXP_KW_S_LO];
    kw.st_all = false;
    if (skip() != CR) {
        if (!word("ALL\r")) return error(1);
        if (run(EXP_COMMAND_BANK_INFO) != EXP_STATUS_SUCCESS || W[1] == 0) return error(1); /* no banks here */
        if (W[0] >= EXP_BANK_COUNT) return error(40); /* the staging window is in */
        kw.st_all = true;
        kw.st_rec[0] = W[0];
        if (!store(EXP_COMMAND_STORE_ERASE, EXP_STORE_SLOT_STBANKS, 0, 0)) return error(40);
    }
    if (!store(EXP_COMMAND_STORE_ERASE, EXP_STORE_SLOT_STATE, 0, 0)) return error(40);
    kw.chunk = 0;
    return copy_in(0, STATE_CHUNK, ST_STATE_SAVE);
}

/* The header, last: a save cut short leaves none. */
static uint8_t state_header(void) {
    memset(W + 4, 0, 12);
    memcpy(W + 4, kw.saved_pos, sizeof kw.saved_pos);
    W[9] = kw.st_all ? STATE_ALL : 0;
    if (!write_header(EXP_STORE_SLOT_STATE, "STA1")) return error(40);
    return done();
}

static uint8_t state_saved_chunk(void) {
    if (!store(EXP_COMMAND_STORE_WRITE, EXP_STORE_SLOT_STATE, (uint16_t)(STORE_DATA + kw.chunk * STATE_CHUNK),
               STATE_CHUNK))
        return error(40);
    if (++kw.chunk <= STATE_FINAL_B) return copy_in((uint16_t)(kw.chunk * STATE_CHUNK), STATE_CHUNK, ST_STATE_SAVE);
    if (!kw.st_all) return state_header();
    kw.chunk = 0;
    if (!select_bank(other_bank(0))) return state_bank_fail();
    return copy_in(0, STATE_CHUNK, ST_STATE_BANK_SAVE);
}

static uint8_t state_bank_saved_chunk(void) {
    if (!store(EXP_COMMAND_STORE_WRITE, EXP_STORE_SLOT_STBANKS, (uint16_t)(kw.chunk * STATE_CHUNK), STATE_CHUNK))
        return state_bank_fail();
    if (++kw.chunk < OTHER_BANKS * BANK_CHUNKS) {
        if (kw.chunk % BANK_CHUNKS == 0 && !select_bank(other_bank((uint8_t)(kw.chunk / BANK_CHUNKS))))
            return state_bank_fail();
        return copy_in((uint16_t)((kw.chunk % BANK_CHUNKS) * STATE_CHUNK), STATE_CHUNK, ST_STATE_BANK_SAVE);
    }
    if (!select_bank(kw.st_rec[0])) return error(40);
    for (uint8_t b = 0; b < EXP_BANK_COUNT; b++) {
        W[0] = b;
        if (run(EXP_COMMAND_BANK_PTRS_GET) != EXP_STATUS_SUCCESS) memset(W, 0xFF, 4);
        memcpy(kw.st_rec + 1 + 4 * b, W, 4);
    }
    memcpy(W, kw.st_rec, sizeof kw.st_rec);
    if (!store(EXP_COMMAND_STORE_WRITE, EXP_STORE_SLOT_STATE, STATE_BANKS_REC, sizeof kw.st_rec)) return error(40);
    return state_header();
}

/* A stored chunk into the window. */
static bool read_chunk(uint8_t chunk) {
    return store(EXP_COMMAND_STORE_READ, EXP_STORE_SLOT_STATE, (uint16_t)(STORE_DATA + chunk * STATE_CHUNK),
                 STATE_CHUNK);
}

/* STLOAD: 0000H-77FFH with ordinary copies, then the stack page (7C00H and
 * 7800H) by the ROM's RESTORE, which then resumes right after the STSAVE
 * that made the state -- in its program, if it ran in one. ERROR 40 if
 * nothing was saved. */
static uint8_t state_load_main(void) {
    kw.chunk = 0;
    if (!read_chunk(0)) return error(40);
    return copy_out(0, STATE_CHUNK, ST_STATE_LOAD);
}

/* An ALL save's next 1K of another bank, that bank switched in at the
 * start of each. */
static uint8_t state_bank_load_next(void) {
    if (kw.chunk % BANK_CHUNKS == 0 && !select_bank(other_bank((uint8_t)(kw.chunk / BANK_CHUNKS))))
        return state_bank_fail();
    if (!store(EXP_COMMAND_STORE_READ, EXP_STORE_SLOT_STBANKS, (uint16_t)(kw.chunk * STATE_CHUNK), STATE_CHUNK))
        return state_bank_fail();
    return copy_out((uint16_t)((kw.chunk % BANK_CHUNKS) * STATE_CHUNK), STATE_CHUNK, ST_STATE_BANK_LOAD);
}

/* The other banks done: their pointers back, the bank that was in, then
 * 0000H-7FFFH as for any save. */
static uint8_t state_bank_loaded_chunk(void) {
    if (++kw.chunk < OTHER_BANKS * BANK_CHUNKS) return state_bank_load_next();
    for (uint8_t b = 0; b < EXP_BANK_COUNT; b++) {
        W[0] = b;
        memcpy(W + 1, kw.st_rec + 1 + 4 * b, 4);
        run(EXP_COMMAND_BANK_PTRS_SET);
    }
    if (!select_bank(kw.st_rec[0])) return error(40);
    return state_load_main();
}

/* STLOAD: what the save holds -- an ALL save's banks first. */
static uint8_t stload(void) {
    if (skip() != CR) return error(1);
    if (!read_header(EXP_STORE_SLOT_STATE, "STA1")) return error(40);
    memcpy(kw.saved_pos, W + 4, sizeof kw.saved_pos);
    kw.st_all = (W[9] & STATE_ALL) != 0;
    if (!kw.st_all) return state_load_main();
    if (run(EXP_COMMAND_BANK_INFO) != EXP_STATUS_SUCCESS || W[1] == 0) return error(40); /* no banks here */
    if (!store(EXP_COMMAND_STORE_READ, EXP_STORE_SLOT_STATE, STATE_BANKS_REC, sizeof kw.st_rec)) return error(40);
    memcpy(kw.st_rec, W, sizeof kw.st_rec);
    if (kw.st_rec[0] >= EXP_BANK_COUNT) return error(40);
    kw.chunk = 0;
    return state_bank_load_next();
}

static uint8_t state_loaded_chunk(void) {
    uint8_t *a = W + W_ACTION;
    if (++kw.chunk < STATE_FINAL_A) {
        if (!read_chunk(kw.chunk)) return error(40);
        return copy_out((uint16_t)(kw.chunk * STATE_CHUNK), STATE_CHUNK, ST_STATE_LOAD);
    }
    /* STSAVE's own statement position and stack pointer, for RESTORE and
     * the KEYWORD_RETURN it ends with */
    a[EXP_KW_TEXT_HI] = kw.saved_pos[0];
    a[EXP_KW_TEXT_LO] = kw.saved_pos[1];
    a[EXP_KW_END] = kw.saved_pos[2];
    a[EXP_KW_S_HI] = kw.saved_pos[3];
    a[EXP_KW_S_LO] = kw.saved_pos[4];
    if (!read_chunk(STATE_FINAL_B)) return error(40);
    return action(EXP_KW_ACTION_RESTORE, 1, STATE_FINAL_B * STATE_CHUNK, STATE_CHUNK, ST_STATE_FINAL);
}

/* The last block. Nothing can be reported from here: the ROM is in
 * RESTORE with interrupts off, past the point of no return. */
static uint8_t state_final(void) {
    read_chunk(STATE_FINAL_A);
    return action(EXP_KW_ACTION_RESTORE, 0, STATE_FINAL_A * STATE_CHUNK, STATE_CHUNK, ST_NONE);
}

/* Parses the statement from the start (again, after each evaluation). */
/* BLE keywords -- defined after the detokenizer, whose token table
 * BLLIST uses. */
static uint8_t blscan(void);
static uint8_t blconnect(void);
static uint8_t blprint(void);
static uint8_t blcls(void);
static uint8_t blclc(void);
static uint8_t connected(const uint8_t *text, uint8_t len, uint8_t source);
static uint8_t bllist(void);
static uint8_t bl_pick(uint8_t index);
static uint8_t bl_print_value(void);
static uint8_t bl_list_ptrs(void);
static uint8_t bl_list_chunk(void);
static uint8_t bl_list_lines(uint16_t p);
static uint8_t list_stopped(void);
static uint8_t bladv(void);
static uint8_t blput(void);
static uint8_t blget(void);
static uint8_t adv_waited(uint8_t brk);
static uint8_t put_waited(uint8_t brk);
static uint8_t get_waited(uint8_t brk);
static uint8_t get_start(void);
static uint8_t put_send(uint8_t brk);
static uint8_t get_receive(uint8_t brk);
static uint8_t blsend(void);
static uint8_t blrecv(void);
static uint8_t send_value(void);
static uint8_t send_try(bool first);
static uint8_t recv_try(bool first);
static uint8_t recv_looked_up(void);
static uint8_t recv_stored(void);
static uint8_t plotter_keyword(void); /* the CE-150's, after the BLE ones */
static uint8_t gpio_keyword(void);    /* the GP* keywords, after the CE-150's */
static uint8_t blpair(void);
static uint8_t blunpair(void);
static uint8_t pair_begun(uint8_t status);
static uint8_t pair_confirm(bool first);
static uint8_t adv_pair_answered(uint8_t answer);
static uint8_t blkbd(void);
static uint8_t kbd_waited(uint8_t brk, bool first);
static uint8_t kbd_pair(void);
static uint8_t kbd_arm(void);
static uint8_t wfscan(void); /* Wi-Fi (2026-10-06) */
static uint8_t wfcon(void);
static uint8_t wfforget(void);
static uint8_t wf_scanned(uint8_t brk);
static uint8_t wf_picked(uint8_t index);
static uint8_t wf_connect(void);
static uint8_t wf_password_key(uint8_t key);
static uint8_t sshcon(void); /* SSH (2026-10-07) */
static uint8_t sshkey(void);
static uint8_t sshforget(void);
static uint8_t ssh_open(void);
static uint8_t ssh_step(bool first);
static uint8_t ssh_hostkey_key(uint8_t key);
static uint8_t ssh_password_key(uint8_t key);
static uint8_t ssh_closed(uint8_t err);
static uint8_t fl_keyword(void); /* 2026-11-02 */
static uint8_t flset_value(void);
static uint8_t flget_looked_up(void);
static uint8_t wfping(void); /* 2026-10-07 */
static uint8_t ping_start(void);
static uint8_t ping_round(uint8_t brk);
static uint8_t ping_summary(void);

/* ---- Banked RAM (2026-11-09) ----
 *
 * The internal card's BANK 0-4 at 0000H-3FFFH (pc_exp.h EXP_COMMAND_BANK_*):
 *   BANK                 shows the bank that's in
 *   BANK n               switches; BASIC's program pointers go with it
 *   BANKSUB n,target     a GOSUB into bank n's program: line or "label"
 *   BANKRTN              back to the bank and statement after the BANKSUB
 *
 * Each bank keeps a program of its own from 00C5H; the variables live
 * above 4000H, which doesn't switch, so the programs share them. A
 * program in fixed RAM (NEW &4xxx and up) stays put: BANK then switches
 * only the data under it. The MCU keeps each bank's pointers (start and
 * end, 7865H-7868H) in flash; switching in a bank checks them against what
 * is there (the end must hold the FFH that follows the last line) and, if
 * they don't hold, walks the lines from the start to find the end. A bank
 * with no BASIC program in it at all becomes an empty one (FFH at 00C5H).
 *
 * BANKSUB jumps with BASIC's own GOTO: it writes ":GOTO target" (its own
 * target text, as BASIC stored it) to the end of the display buffer and
 * ends the statement there, so BASIC runs it next -- line numbers, labels
 * and expressions alike, searched in the new bank's program. The return
 * point (statement, current line, FOR and GOSUB stack pointers, ON ERROR)
 * goes on a small stack here; the callee starts with no ON ERROR, and
 * BANKRTN puts all of it back, dropping whatever FOR or GOSUB the callee
 * left open. The stack is a ring of BANK_FRAMES: a BANKSUB deeper than
 * that forgets the oldest return, rather than an abandoned call (a program
 * stopped inside a callee) blocking new ones. */

#define BANK_PTRS 0x7865       /* program start hi, lo, end hi, lo */
#define BANK_STATE 0x7890      /* 7890H FOR, 7891H GOSUB, ... 7899H variables, 789CH line, ... */
#define BANK_STATE_LEN 0x2A    /* ... to 78B8H-78B9H, ON ERROR */
#define BANK_ST_FOR 0x00
#define BANK_ST_GOSUB 0x01
#define BANK_ST_VARS 0x09      /* 7899H-789AH: the variables' lowest address */
#define BANK_ST_LINE 0x0C      /* 789CH-789DH: the line running, 0 at the prompt */
#define BANK_LINES_LEN 10      /* 789CH-78A5H: that line, its program's top (789EH), the line before */
#define BANK_ST_ONERR 0x28     /* 78B8H-78B9H: bit 7 of the high byte set = none */
#define BANK_FOR_PTR 0x7890
#define BANK_LINE_PTR 0x789C
#define BANK_ONERR_PTR 0x78B8
#define BANK_TRAMPOLINE 0x7BF0 /* the display buffer's last 16 bytes */
#define BANK_TRAMPOLINE_LEN 16
#define BANK_TOP 0x4000
#define BANK_PROGRAM 0x00C5    /* where a bank's program starts after NEW0 */
#define BANK_WALK_CHUNK 256    /* longer than any line */
#define BANK_FRAMES 8
#define TOKEN_GOTO_HI 0xF1
#define TOKEN_GOTO_LO 0x92

typedef struct {
    uint8_t bank;
    uint8_t text[2], end; /* KEYWORD_RETURN's Y: the BANKSUB's arguments + its length */
    uint8_t lines[BANK_LINES_LEN]; /* 789CH-78A5H */
    uint8_t for_ptr, gosub_ptr;
    uint8_t onerr[2];
} bank_frame_t;

static bank_frame_t bank_frames[BANK_FRAMES];
static uint8_t bank_head, bank_depth;

static struct {
    uint8_t to, from;
    bool in_bank;              /* the program is in 0000H-3FFFH, so its pointers follow */
    uint8_t cur[4];            /* the program's pointers when the keyword started */
    uint8_t ptrs[4];           /* the new bank's */
    uint16_t walk;             /* where the piece being walked starts */
    uint8_t state[BANK_STATE_LEN];
    bank_frame_t frame;        /* the return being pushed (BANKSUB) or made (BANKRTN) */
    uint8_t tramp[BANK_TRAMPOLINE_LEN];
    uint8_t tramp_len;
} bank;

bool kw_bank_pending(void) { return bank_depth != 0; }

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint8_t bank_show(void) {
    char line[LINE_WIDTH + 1];
    if (bank.from == EXP_BANK_UNKNOWN) return show_str("BANK: STAGING", ST_FINISH);
    snprintf(line, sizeof line, "BANK %u", (unsigned)bank.from);
    return show_str(line, ST_FINISH);
}

/* HELP [name|part] (2026-11-10, help.h): the rest of the statement, as
 * typed (BASIC's tokens spelled out again), is the query; the MCU shows the
 * lines in TERM's window until ENTER, CL, DEF or BREAK. */
static uint8_t help(void) {
    uint8_t n = 0;
    skip();
    while (cur() != CR && n < HELP_QUERY_MAX) {
        W[1 + n++] = cur();
        kw.pos++;
    }
    if (cur() != CR) return error(1);
    W[0] = n;
    if (run(EXP_COMMAND_HELP) != EXP_STATUS_SUCCESS) return show_str("HELP: NO MATCH", ST_FINISH);
    return action(EXP_KW_ACTION_TERM, 0, 0, 0, ST_HELP_TERM);
}

static uint8_t bank_keyword(void) {
    const value_t *v;
    uint16_t n;
    uint8_t count;
    if (run(EXP_COMMAND_BANK_INFO) != EXP_STATUS_SUCCESS || W[1] == 0) return error(40); /* no banks here */
    bank.from = W[0];
    count = W[1];
    if (kw.id == KW_BANKRTN) {
        if (skip() != CR) return error(1);
        if (bank_depth == 0) return error(40);
    } else if (kw.id == KW_BANK && skip() == CR) {
        return bank_show();
    } else {
        if (!expr(&v) || !to_uint(v, (uint16_t)(count - 1), &n)) return fail();
        bank.to = (uint8_t)n;
        if (kw.id == KW_BANKSUB) {
            /* the target, as BASIC stored it, after ":GOTO" */
            uint8_t from, to = kw.stmt_len;
            if (skip() != ',') return fail();
            kw.pos++;
            if (skip() == CR) return error(1);
            from = kw.raw[kw.pos];
            if (to <= from || to - from + 4 > BANK_TRAMPOLINE_LEN) return error(1);
            bank.tramp[0] = ':';
            bank.tramp[1] = TOKEN_GOTO_HI;
            bank.tramp[2] = TOKEN_GOTO_LO;
            memcpy(bank.tramp + 3, kw.src + from, (size_t)(to - from));
            bank.tramp_len = (uint8_t)(to - from + 4);
            bank.tramp[bank.tramp_len - 1] = CR;
        } else if (skip() != CR) {
            return fail();
        }
    }
    return copy_in(BANK_PTRS, 4, ST_BANK_PTRS);
}

/* The program's pointers are in: where is it? Then BASIC's state. */
static uint8_t bank_ptrs_read(void) {
    uint16_t start = be16(W), end = be16(W + 2);
    memcpy(bank.cur, W, 4);
    if (start >= BANK_TOP) bank.in_bank = false;
    else if (end < BANK_TOP) bank.in_bank = true;
    else return error(40); /* the program runs past 3FFFH: it can't switch */
    return copy_in(BANK_STATE, BANK_STATE_LEN, ST_BANK_STATE);
}

static uint8_t bank_select_new(void);

static uint8_t bank_state_read(void) {
    uint16_t line;
    memcpy(bank.state, W, BANK_STATE_LEN);
    line = be16(bank.state + BANK_ST_LINE);
    if (be16(bank.state + BANK_ST_VARS) < BANK_TOP) return error(40); /* variables down in the bank */
    if (kw.id == KW_BANK && line != 0 && bank.in_bank) return error(1); /* BANKSUB, in a program */
    if (kw.id == KW_BANKSUB) {
        const uint8_t *a = W + W_ACTION;
        if (line == 0) return error(1); /* in a program only */
        bank.frame.bank = bank.from;
        bank.frame.text[0] = a[EXP_KW_TEXT_HI];
        bank.frame.text[1] = a[EXP_KW_TEXT_LO];
        bank.frame.end = a[EXP_KW_END];
        memcpy(bank.frame.lines, bank.state + BANK_ST_LINE, BANK_LINES_LEN);
        bank.frame.for_ptr = bank.state[BANK_ST_FOR];
        bank.frame.gosub_ptr = bank.state[BANK_ST_GOSUB];
        memcpy(bank.frame.onerr, bank.state + BANK_ST_ONERR, 2);
    }
    if (kw.id == KW_BANKRTN) {
        bank_head = (uint8_t)((bank_head + BANK_FRAMES - 1) % BANK_FRAMES);
        bank_depth--;
        bank.frame = bank_frames[bank_head];
        bank.to = bank.frame.bank;
        if (bank.to >= EXP_BANK_COUNT) return error(40);
    }
    if (kw.id == KW_BANK && bank.to == bank.from) return done();
    /* the outgoing bank's pointers, for when it comes back */
    if (bank.in_bank && bank.from < EXP_BANK_COUNT) {
        W[0] = bank.from;
        memcpy(W + 1, bank.cur, 4);
        run(EXP_COMMAND_BANK_PTRS_SET);
    }
    return bank_select_new();
}

static uint8_t bank_finish(void);
static uint8_t bank_walk_from(uint16_t addr);

static uint8_t bank_select_new(void) {
    uint16_t start, end;
    W[0] = bank.to;
    if (run(EXP_COMMAND_BANK_SELECT) != EXP_STATUS_SUCCESS) return error(40);
    if (!bank.in_bank) return bank_finish();
    W[0] = bank.to;
    if (run(EXP_COMMAND_BANK_PTRS_GET) != EXP_STATUS_SUCCESS) memset(W, 0xFF, 4);
    memcpy(bank.ptrs, W, 4);
    start = be16(bank.ptrs);
    end = be16(bank.ptrs + 2);
    if (start < BANK_TOP && end < BANK_TOP && start <= end) return copy_in(end, 1, ST_BANK_CHECK);
    return bank_walk_from(BANK_PROGRAM);
}

/* Lines from `addr` until the FFH after the last. */
static uint8_t bank_walk_from(uint16_t addr) {
    uint16_t len = (uint16_t)(BANK_TOP - addr);
    put16(bank.ptrs, addr);
    bank.walk = addr;
    if (len > BANK_WALK_CHUNK) len = BANK_WALK_CHUNK;
    return copy_in(addr, len, ST_BANK_WALK);
}

static uint8_t bank_set_ptrs(void) {
    memcpy(W, bank.ptrs, 4);
    return copy_out(BANK_PTRS, 4, ST_BANK_PTRS_SET);
}

static uint8_t bank_checked(void) {
    if (W[0] == 0xFF) return bank_set_ptrs();
    return bank_walk_from(be16(bank.ptrs) < BANK_TOP ? be16(bank.ptrs) : BANK_PROGRAM);
}

/* A walk's piece is in, from bank.walk. */
static uint8_t bank_walked(void) {
    uint16_t len = (uint16_t)(BANK_TOP - bank.walk), p = 0;
    bool bad = false;
    if (len > BANK_WALK_CHUNK) len = BANK_WALK_CHUNK;
    for (;;) {
        uint16_t number;
        uint8_t size;
        if (p < len && W[p] == 0xFF) { /* the end */
            put16(bank.ptrs + 2, (uint16_t)(bank.walk + p));
            return bank_set_ptrs();
        }
        if (p + 3 > len || p + 3 + W[p + 2] > len) break;
        number = be16(W + p);
        size = W[p + 2];
        if (number == 0 || number > 65279 || size == 0 || W[p + 2 + size] != CR) {
            bad = true; /* not a program line: no program here */
            break;
        }
        p = (uint16_t)(p + 3 + size);
    }
    if (!bad && p > 0 && bank.walk + p < BANK_TOP) { /* a line cut off: read on from it */
        uint16_t next = (uint16_t)(bank.walk + p), n = (uint16_t)(BANK_TOP - next);
        bank.walk = next;
        if (n > BANK_WALK_CHUNK) n = BANK_WALK_CHUNK;
        return copy_in(next, n, ST_BANK_WALK);
    }
    /* No program: an empty one where the walk began. */
    memcpy(bank.ptrs + 2, bank.ptrs, 2);
    W[0] = 0xFF;
    return copy_out(be16(bank.ptrs), 1, ST_BANK_EMPTY);
}

/* The new bank's pointers are in BASIC: remember them, then the rest. */
static uint8_t bank_ptrs_set(void) {
    W[0] = bank.to;
    memcpy(W + 1, bank.ptrs, 4);
    run(EXP_COMMAND_BANK_PTRS_SET);
    return bank_finish();
}

static uint8_t bank_finish(void) {
    if (kw.id == KW_BANKSUB) {
        bank_frames[bank_head] = bank.frame;
        bank_head = (uint8_t)((bank_head + 1) % BANK_FRAMES);
        if (bank_depth < BANK_FRAMES) bank_depth++;
        memcpy(W, bank.tramp, bank.tramp_len);
        return copy_out(BANK_TRAMPOLINE, bank.tramp_len, ST_BANK_SUB_TRAMP);
    }
    if (kw.id == KW_BANKRTN) {
        W[0] = bank.frame.for_ptr;
        W[1] = bank.frame.gosub_ptr;
        return copy_out(BANK_FOR_PTR, 2, ST_BANK_RTN_STACKS);
    }
    return done();
}

/* BANKSUB: the line running as 65279 and its program's top as the new
 * bank's start -- GOTO searches from that top for a target below the
 * current line, and otherwise onward from where it is, which is the
 * trampoline now. Then no ON ERROR in the callee, and on at the
 * trampoline. */
static uint8_t bank_sub_tramp(void) {
    W[0] = 0xFE; /* 65279, the highest line number (FFxxH reads as no program) */
    W[1] = 0xFF;
    memcpy(W + 2, bank.in_bank ? bank.ptrs : bank.cur, 2);
    return copy_out(BANK_LINE_PTR, 4, ST_BANK_SUB_LINE);
}

static uint8_t bank_sub_line(void) {
    W[0] = (uint8_t)(bank.state[BANK_ST_ONERR] | 0x80);
    return copy_out(BANK_ONERR_PTR, 1, ST_BANK_SUB_GO);
}

static uint8_t bank_resume_at(uint16_t text, uint8_t end) {
    uint8_t *a = W + W_ACTION;
    a[EXP_KW_TEXT_HI] = (uint8_t)(text >> 8);
    a[EXP_KW_TEXT_LO] = (uint8_t)text;
    a[EXP_KW_END] = end;
    return done();
}

/* BANKRTN: the line (and its program's top, the line before), ON ERROR,
 * then the statement after the BANKSUB. */
static uint8_t bank_rtn_stacks(void) {
    memcpy(W, bank.frame.lines, BANK_LINES_LEN);
    return copy_out(BANK_LINE_PTR, BANK_LINES_LEN, ST_BANK_RTN_LINE);
}

static uint8_t bank_rtn_line(void) {
    memcpy(W, bank.frame.onerr, 2);
    return copy_out(BANK_ONERR_PTR, 2, ST_BANK_RTN_ONERR);
}

/* ---- the BLE server's folders (2026-11-13) ----
 *
 * BLE_PROTOCOL.md "Host folders": the SD keywords' twins for the linked
 * server's file store (the host app's shared folder, or the emulator's).
 * The server keeps the current directory; names are paths as typed
 * (host_names()). Unlike SDCD and friends, which say nothing when the card
 * refuses, these raise ERROR 40: a link can fail in ways a card can't. */

/* The last listing, kept for BLLOAD's pick: the full names (a record shows
 * only EXP_DIR_NAME_LEN characters of one). */
static struct {
    uint8_t n;
    uint8_t flags[EXP_DIR_MAX_ENTRIES];
    uint8_t len[EXP_DIR_MAX_ENTRIES]; /* 0: too long for a name slot, can't be used */
    uint32_t size[EXP_DIR_MAX_ENTRIES];
    uint8_t name[EXP_DIR_MAX_ENTRIES][EXP_PATH_ARG_LEN];
} bl_dir;

/* FS with the names already at W and W + NAME_SLOT. */
static uint8_t bl_fs(uint8_t op, uint8_t flags) {
    W[EXP_BLE_FS_ARGS] = op;
    W[EXP_BLE_FS_ARGS + 1] = flags;
    return run(EXP_COMMAND_BLE_FS);
}

static void clear_names(void) { memset(W, 0, 2 * NAME_SLOT); }

/* The current directory's listing, page by page, into bl_dir. False if the
 * link or the server failed. */
static bool bl_dir_read(void) {
    uint16_t total = 0, start = 0;
    bl_dir.n = 0;
    do {
        const uint8_t *p = W + 2, *end;
        uint8_t count;
        clear_names();
        W[EXP_BLE_FILE_ARGS] = (uint8_t)(start >> 8);
        W[EXP_BLE_FILE_ARGS + 1] = (uint8_t)start;
        if (run(EXP_COMMAND_BLE_DIR) != EXP_STATUS_SUCCESS) return false;
        end = p + ((W[0] << 8) | W[1]);
        if (end - p < 3) return false;
        total = (uint16_t)(p[0] | p[1] << 8);
        count = p[2];
        p += 3;
        for (uint8_t i = 0; i < count && bl_dir.n < EXP_DIR_MAX_ENTRIES; i++) {
            uint8_t k = bl_dir.n, nlen;
            if (end - p < 6 || end - p < 6 + p[5]) return false;
            nlen = p[5];
            bl_dir.flags[k] = p[0];
            bl_dir.size[k] = (uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24;
            bl_dir.len[k] = nlen <= EXP_PATH_ARG_LEN ? nlen : 0;
            memcpy(bl_dir.name[k], p + 6, nlen < EXP_PATH_ARG_LEN ? nlen : EXP_PATH_ARG_LEN); /* too long: shown, not used */
            bl_dir.n++;
            p += 6 + nlen;
        }
        if (count == 0) break; /* a server that sends nothing more: what we have */
        start = (uint16_t)(start + count);
    } while (start < total && bl_dir.n < EXP_DIR_MAX_ENTRIES);
    return true;
}

/* `value` as B/K/M/G with two decimals above B, as the card's SDLS shows
 * it; returns the characters written (at most 8). */
static uint8_t human_bytes(uint32_t value, char *out) {
    static const char units[] = "BKMG";
    uint32_t div = 1;
    uint8_t u = 0;
    while (value / div >= 1024 && u < 3) {
        div *= 1024;
        u++;
    }
    if (u == 0) return (uint8_t)sprintf(out, "%luB", (unsigned long)value);
    return (uint8_t)sprintf(out, "%lu.%02lu%c", (unsigned long)(value / div),
                            (unsigned long)((uint64_t)(value % div) * 100 / div), units[u]);
}

/* bl_dir as a LIST_SD_DIR listing at W, for BROWSE. */
static void bl_dir_listing(void) {
    uint32_t total = 0;
    uint8_t *summary;
    char text[32];
    int n;
    W[0] = 0;
    W[1] = bl_dir.n;
    for (uint8_t k = 0; k < bl_dir.n; k++) {
        uint8_t *r = W + 2 + (uint16_t)k * EXP_DIR_RECORD_SIZE;
        uint8_t *size_text = r + EXP_DIR_NAME_LEN;
        bool dir = (bl_dir.flags[k] & EXP_BLE_DIR_FLAG_DIR) != 0;
        uint32_t size = dir ? 0 : bl_dir.size[k];
        uint8_t shown = bl_dir.len[k] ? bl_dir.len[k] : EXP_PATH_ARG_LEN;
        memset(r, ' ', EXP_DIR_NAME_LEN + EXP_DIR_SIZE_TEXT_LEN);
        memcpy(r, bl_dir.name[k], shown < EXP_DIR_NAME_LEN ? shown : EXP_DIR_NAME_LEN);
        n = dir ? sprintf(text, "<DIR>") : sprintf(text, "%lu", (unsigned long)size);
        if (n > EXP_DIR_SIZE_TEXT_LEN) n = EXP_DIR_SIZE_TEXT_LEN;
        memcpy(size_text + EXP_DIR_SIZE_TEXT_LEN - n, text, (size_t)n);
        r[EXP_DIR_NAME_LEN + EXP_DIR_SIZE_TEXT_LEN] = (uint8_t)(size >> 24);
        r[EXP_DIR_NAME_LEN + EXP_DIR_SIZE_TEXT_LEN + 1] = (uint8_t)(size >> 16);
        r[EXP_DIR_NAME_LEN + EXP_DIR_SIZE_TEXT_LEN + 2] = (uint8_t)(size >> 8);
        r[EXP_DIR_NAME_LEN + EXP_DIR_SIZE_TEXT_LEN + 3] = (uint8_t)size;
        total += size;
    }
    summary = W + 2 + (uint16_t)bl_dir.n * EXP_DIR_RECORD_SIZE;
    n = sprintf(text, "%u FILES ", (unsigned)bl_dir.n);
    n += human_bytes(total, text + n);
    memset(summary, ' ', EXP_DIR_SUMMARY_LEN);
    memcpy(summary, text, (size_t)(n < EXP_DIR_SUMMARY_LEN ? n : EXP_DIR_SUMMARY_LEN));
}

/* BLLS, and BLLOAD with no name: the current directory, browsed. */
static uint8_t bl_browse(uint8_t arg, uint8_t next) {
    if (!bl_dir_read()) return error(40);
    bl_dir_listing();
    return browse(arg, next);
}

/* BLLOAD's pick: its full name, loaded as kw.mode says. A directory is
 * ERROR 40, as SDLOAD's is. */
static uint8_t bl_load_picked(uint8_t index) {
    if (index >= bl_dir.n) return done();
    if ((bl_dir.flags[index] & EXP_BLE_DIR_FLAG_DIR) || bl_dir.len[index] == 0) return error(40);
    W[0] = 0;
    W[1] = bl_dir.len[index];
    memcpy(W + 2, bl_dir.name[index], bl_dir.len[index]);
    return open_and_load();
}

static uint8_t get_named(void);

/* BLGET's pick from the app's listing (2026-11-18): onto the card under the
 * same name, as BLGET "name" would -- G, not BLLOAD's L, which loaded it. */
static uint8_t bl_get_picked(uint8_t index) {
    if (index >= bl_dir.n) return done();
    if ((bl_dir.flags[index] & EXP_BLE_DIR_FLAG_DIR) || bl_dir.len[index] == 0) return error(40);
    W[0] = 0;
    W[1] = bl_dir.len[index];
    memcpy(W + 2, bl_dir.name[index], bl_dir.len[index]);
    kw.yflag = false;
    return get_named();
}

/* A name slot made a full path from the server's root, as full_name()
 * does for the card: the server's current directory in front, unless it
 * starts at the root already or the two won't fit. Uses the window. */
static void bl_full_name(uint8_t *name) {
    uint16_t n = (uint16_t)((name[0] << 8) | name[1]);
    uint8_t len;
    if (n == 0 || n > EXP_PATH_ARG_LEN || name[2] == '/') return;
    clear_names();
    if (bl_fs(EXP_BLE_FS_PWD, 0) != EXP_STATUS_SUCCESS) return;
    len = W[0];
    {
        uint8_t sep = (len > 0 && W[len] == '/') ? 0 : 1;
        uint8_t full[EXP_PATH_ARG_LEN];
        if (len == 0 || len + sep + n > EXP_PATH_ARG_LEN) return;
        memcpy(full, W + 1, len);
        if (sep) full[len] = '/';
        memcpy(full + len + sep, name + 2, n);
        n = (uint16_t)(len + sep + n);
        name[0] = 0;
        name[1] = (uint8_t)n;
        memcpy(name + 2, full, n);
    }
}

/* BLCD/BLMKDIR/BLRMDIR name */
static uint8_t bl_one_name(uint8_t op) {
    if (!name_arg() || skip() != CR) return fail();
    W[NAME_SLOT] = W[NAME_SLOT + 1] = 0;
    return bl_fs(op, 0) == EXP_STATUS_SUCCESS ? done() : error(40);
}

/* BLPWD: the server's current directory, from its root. */
static uint8_t blpwd(void) {
    if (skip() != CR) return fail();
    clear_names();
    if (bl_fs(EXP_BLE_FS_PWD, 0) != EXP_STATUS_SUCCESS) return error(40);
    return show(W + 1, W[0], ST_FINISH);
}

/* BLPRTC, BLPRTP, BLCLP (2026-11-14): the host prints its console or its
 * plotter's paper, or clears the paper (BLE_PROTOCOL.md "Paper"). */
static uint8_t blpaper(uint8_t op) {
    if (skip() != CR) return fail();
    W[0] = op;
    return run(EXP_COMMAND_BLE_PAPER) == EXP_STATUS_SUCCESS ? done() : error(40);
}

/* BLRM name[,-Y] */
static uint8_t blrm(void) {
    if (!name_arg() || !parse_yflag()) return fail();
    W[NAME_SLOT] = W[NAME_SLOT + 1] = 0;
    memcpy(kw.names, W, 2 * NAME_SLOT);
    if (kw.yflag) return bl_fs(EXP_BLE_FS_RM, 0) == EXP_STATUS_SUCCESS ? done() : error(40);
    return show_str("DELETE FILE? Y/N", ST_BL_RM_CONFIRM);
}

/* The names in kw.names: the server answers EXISTS for a destination file
 * it has, and then the user is asked (unless -Y), and it goes again with
 * the overwrite flag. */
static uint8_t bl_cpmv_run(void) {
    memcpy(W, kw.names, 2 * NAME_SLOT);
    if (bl_fs(kw.id == KW_BLCP ? EXP_BLE_FS_CP : EXP_BLE_FS_MV, kw.yflag ? EXP_BLE_FLAG_OVERWRITE : 0) ==
        EXP_STATUS_SUCCESS)
        return done();
    if (W[0] == EXP_BLE_ERR_EXISTS && !kw.yflag) return show_str("FILE EXISTS. OVERWRITE Y/N", ST_BL_CPMV_CONFIRM);
    return error(40);
}

/* BLCP/BLMV src,dest[,-Y] */
static uint8_t blcpmv(void) {
    if (!name_arg()) return fail();
    memcpy(kw.names, W, NAME_SLOT);
    if (skip() != ',') return fail();
    kw.pos++;
    if (!name_arg()) return fail();
    memcpy(kw.names + NAME_SLOT, W, NAME_SLOT);
    if (!parse_yflag()) return fail();
    return bl_cpmv_run();
}

static uint8_t begin(void) {
    kw.pos = 0;
    kw.yflag = false;
    kw.step = ST_NONE;
    kw.next_eval = 0;
    kw.eval_wanted = false;
#ifdef PC1500_NO_WIFI
    /* The internal card has no Wi-Fi (2026-10-09): its keywords stop here,
     * ERROR 40, before any of them reads an answer the MCU never wrote. */
    if ((kw.id >= KW_WFSCAN && kw.id <= KW_WFFORGET) || (kw.id >= KW_SSH && kw.id <= KW_WFPING) ||
        kw.id == KW_WFCONFIG)
        return error(40);
#endif
    switch (kw.id) {
        case KW_SDDF: return show_scratch_text(EXP_COMMAND_GET_SD_DF_TEXT);
        case KW_SDPWD: return show_scratch_text(EXP_COMMAND_GET_SD_CWD);
        case KW_SDLS:
            run(EXP_COMMAND_LIST_SD_DIR);
            return browse(0, ST_NONE);
        case KW_SDFMT: return show_str("FORMAT SD CARD? Y/N", ST_FMT_CONFIRM);
        case KW_SDCD: return one_name_command(EXP_COMMAND_CHANGE_SD_DIR);
        case KW_SDMKDIR: return one_name_command(EXP_COMMAND_MAKE_SD_DIR);
        case KW_SDRMDIR: return one_name_command(EXP_COMMAND_REMOVE_SD_DIR);
        case KW_SDRM: return sdrm();
        case KW_SDCP:
        case KW_SDMV: return cpmv();
        case KW_SDLOAD: return sdload();
        case KW_FLSET:
        case KW_FLGET:
        case KW_FLRM:
        case KW_FLLS:
        case KW_FLDF: return fl_keyword();
        case KW_BANK:
        case KW_BANKSUB:
        case KW_BANKRTN: return bank_keyword();
        case KW_HISTCLR: /* the command history forgotten, flash too (2026-11-10) */
            if (skip() != CR) return error(1);
            return run(EXP_COMMAND_HIST_CLEAR) == EXP_STATUS_SUCCESS ? done() : error(40);
        case KW_HELP: return help();
        case KW_GPOUT:
        case KW_GPPULL:
        case KW_GPPWM:
        case KW_GPLS: return gpio_keyword();
        case KW_SDSAVE: return sdsave();
        case KW_SDOPEN: return sdopen();
        case KW_SDCLOSE: return sdclose();
        case KW_SDINPUT:
        case KW_SDPRINT: return sdinput_sdprint();
        case KW_SDSKIP: return sdskip();
        case KW_SDREAD:
        case KW_SDWRITE: return sdread_sdwrite();
        case KW_STAGE: return stage();
        case KW_ROMRPLC: return romrplc();
        case KW_ROMVER:
            if (skip() != CR) return fail();
            kw.chunk = 0;
            kw.crc = 0xFFFFFFFFu;
            return copy_in(ROMVER_BASE, ROMVER_CHUNK, ST_ROMVER_CHUNK);
        case KW_MLOG: return mlog();
        case KW_MLOGMSG: return mlogmsg();
        case KW_MCONF: return mconf();
        case KW_FNSAVE: return copy_in(BASIC_START_PTR, 2, ST_FN_SAVE_PTR);
        case KW_FNLOAD: return fnload();
        case KW_STSAVE: return stsave();
        case KW_STLOAD: return stload();
        case KW_BLSCAN: return blscan();
        case KW_BLCON: return blconnect();
        case KW_BLDISC:
            run(EXP_COMMAND_BLE_DISCONNECT);
            return done();
        case KW_BLPRINT: return blprint();
        case KW_BLCLS: return blcls();
        case KW_BLCLC: return blclc();
        case KW_BLLIST: return bllist();
        case KW_BLSAVE: return sdsave();
        case KW_BLLOAD: return sdload();
        case KW_BLADV: return bladv();
        case KW_BLPUT: return blput();
        case KW_BLGET: return blget();
        case KW_BLSEND: return blsend();
        case KW_BLRECV: return blrecv();
        case KW_BLPAIR: return blpair();
        case KW_BLUNPAIR: return blunpair();
        case KW_BLKBD: return blkbd();
        case KW_BLLS:
            if (skip() != CR) return fail();
            return bl_browse(0, ST_NONE);
        case KW_BLCD: return bl_one_name(EXP_BLE_FS_CD);
        case KW_BLMKDIR: return bl_one_name(EXP_BLE_FS_MKDIR);
        case KW_BLRMDIR: return bl_one_name(EXP_BLE_FS_RMDIR);
        case KW_BLPWD: return blpwd();
        case KW_BLRM: return blrm();
        case KW_BLCP:
        case KW_BLMV: return blcpmv();
        case KW_BLPRTC: return blpaper(EXP_BLE_PAPER_PRINT_CONSOLE);
        case KW_BLPRTP: return blpaper(EXP_BLE_PAPER_PRINT_PLOT);
        case KW_BLCLP: return blpaper(EXP_BLE_PAPER_CLEAR_PLOT);
        case KW_WFSCAN: return wfscan();
        case KW_WFCON: return wfcon();
        case KW_WFCONFIG:
            if (skip() != CR) return error(1);
            if (run(EXP_COMMAND_WIFI_CONFIG) != EXP_STATUS_SUCCESS) return show_str("WIFI: NOT CONNECTED", ST_FINISH);
            return browse(0, ST_NONE);
        case KW_ECINIT:
            if (skip() != CR) return error(1);
            return show_str("ERASE ALL SETTINGS? Y/N", ST_INIT_CONFIRM);
        case KW_ECUPDATE: return ecupdate();
        case KW_WFDISC:
            if (skip() != CR) return fail();
            run(EXP_COMMAND_WIFI_DISCONNECT);
            return done();
        case KW_WFFORGET: return wfforget();
        case KW_SSH: return sshcon();
        case KW_SSHKEY: return sshkey();
        case KW_SSHFORGET: return sshforget();
        case KW_WFPING: return wfping();
        default: return kw.id >= KW_COLOR && kw.id <= KW_TEXT ? plotter_keyword() : EXP_STATUS_ERROR;
    }
}

/* Caches the EVAL result now in the window and parses again. */
static uint8_t evaluated(void) {
    value_t *v = &kw.evals[kw.nevals++];
    v->start = kw.eval_at;
    v->end = W[W_ACTION + EXP_KW_B_LO];
    memcpy(v->reg, W, 8);
    v->len = 0;
    if (v->reg[4] == AR_STRING) {
        uint8_t len = v->reg[7];
        if (len > VALUE_TEXT_MAX) len = VALUE_TEXT_MAX;
        memcpy(v->text, W + 8, len);
        while (v->len < len && v->text[v->len] != 0) v->len++; /* a variable's own zero padding */
    }
    return begin();
}

static uint8_t resume(uint8_t step, uint8_t answer) {
    switch (step) {
        /* No keyword running: the MCU started afresh while the ROM was in
         * one (2026-11-03). The PC-1500 only goes off in a key wait, so a
         * power cycle there resumes a SHOW or a Y/N prompt whose MCU side
         * is gone: its key ends the statement, quietly -- not ERROR 1. */
        case ST_NONE: return done();
        case ST_EVAL: return evaluated();
        case ST_FINISH: return done();
        case ST_HELP_TERM: return done();
        case ST_FMT_CONFIRM:
            if (answer == KEY_Y) {
                W[0] = 0;
                W[1] = 6;
                memcpy(W + 2, "PC1500", 6);
                run(EXP_COMMAND_FORMAT_SD_CARD);
            }
            return done();
        case ST_RM_CONFIRM:
            if (answer != KEY_Y) return done();
            memcpy(W, kw.names, NAME_SLOT);
            return sdrm_remove();
        case ST_CPMV_CONFIRM:
            if (answer != KEY_Y) return done();
            memcpy(W, kw.names, 2 * NAME_SLOT);
            return cpmv_run();
        case ST_SAVE_CONFIRM:
            if (answer != KEY_Y) return done();
            kw.yflag = true; /* BLSAVE asks the peer again, now to overwrite */
            return save_create();
        case ST_SAVE_PTRS: return save_basic_sized();
        case ST_LOAD_PICK: return load_picked(answer);
        case ST_BL_LOAD_PICK: return bl_load_picked(answer);
        case ST_BL_GET_PICK: return bl_get_picked(answer);
        case ST_BL_RM_CONFIRM:
            if (answer != KEY_Y) return done();
            memcpy(W, kw.names, 2 * NAME_SLOT);
            return bl_fs(EXP_BLE_FS_RM, 0) == EXP_STATUS_SUCCESS ? done() : error(40);
        case ST_BL_CPMV_CONFIRM:
            if (answer != KEY_Y) return done();
            kw.yflag = true;
            return bl_cpmv_run();
        case ST_SEGLOAD: return segload_next();
        case ST_FLSET_VALUE: return flset_value();
        case ST_FLGET_LOOKUP: return flget_looked_up();
        case ST_BANK_PTRS: return bank_ptrs_read();
        case ST_BANK_STATE: return bank_state_read();
        case ST_BANK_CHECK: return bank_checked();
        case ST_BANK_WALK: return bank_walked();
        case ST_BANK_EMPTY: return bank_set_ptrs();
        case ST_BANK_PTRS_SET: return bank_ptrs_set();
        case ST_BANK_SUB_TRAMP: return bank_sub_tramp();
        case ST_BANK_SUB_LINE: return bank_sub_line();
        case ST_BANK_SUB_GO: return bank_resume_at(BANK_TRAMPOLINE, 0);
        case ST_BANK_RTN_STACKS: return bank_rtn_stacks();
        case ST_BANK_RTN_LINE: return bank_rtn_line();
        case ST_BANK_RTN_ONERR: return bank_resume_at(be16(bank.frame.text), bank.frame.end);
        case ST_PRINT_VALUE: return print_value();
        case ST_INPUT_LOOKUP: return input_looked_up();
        case ST_INPUT_VAR: return skip() == ',' ? input_next() : done();
        case ST_SDREAD_CHUNK: return sdread_next();
        case ST_SDWRITE_CHUNK: return sdwrite_chunk();
        case ST_FN_SAVE_PTR: return copy_in((uint16_t)(basic_start() - FN_KEYS_LEN), FN_KEYS_LEN, ST_FN_SAVE_DATA);
        case ST_FN_SAVE_DATA: return fn_save_data();
        case ST_FN_LOAD_PTR: return fn_load_data();
        case ST_STATE_SAVE: return state_saved_chunk();
        case ST_STATE_LOAD: return state_loaded_chunk();
        case ST_STATE_FINAL: return state_final();
        case ST_STATE_BANK_SAVE: return state_bank_saved_chunk();
        case ST_STATE_BANK_LOAD: return state_bank_loaded_chunk();
        case ST_BL_PICK: return bl_pick(answer);
        case ST_BL_PRINT_VALUE: return bl_print_value();
        case ST_BL_LIST_PTRS: return bl_list_ptrs();
        case ST_BL_LIST_CHUNK: return bl_list_chunk();
        case ST_LIST_LINE_DONE: return answer ? list_stopped() : bl_list_lines(kw.list_pos);
        case ST_ADV_WAIT: return adv_waited(answer);
        case ST_PUT_WAIT: return put_waited(answer);
        case ST_GET_WAIT: return get_waited(answer);
        case ST_GET_CONFIRM: return answer == KEY_Y ? get_start() : done();
        case ST_PUT_SENDING: return put_send(answer);
        case ST_GET_RECEIVING: return get_receive(answer);
        case ST_SEND_VALUE: return send_value();
        case ST_SEND_RETRY: return answer ? done() : send_try(false); /* BREAK: not sent */
        case ST_RECV_WAIT: return answer ? done() : recv_try(false);  /* BREAK: unchanged */
        case ST_RECV_LOOKUP: return recv_looked_up();
        case ST_RECV_VAR: return recv_stored();
        case ST_PAIR_PICK:
            W[0] = 0;
            W[1] = answer;
            return pair_begun(run(EXP_COMMAND_BLE_PAIR_BEGIN));
        case ST_PAIR_ANSWER:
            kw.mode = answer == KEY_Y; /* this side's answer, kept for the retries */
            return pair_confirm(true);
        case ST_PAIR_WAIT:
            if (answer) kw.mode = 0; /* BREAK: refuse, and stop */
            return pair_confirm(false);
        case ST_UNPAIR_ALL:
            if (answer != KEY_Y) return done();
            W[0] = 0;
            return run(EXP_COMMAND_BLE_UNPAIR) == EXP_STATUS_SUCCESS ? done() : error(40);
        case ST_ADV_PAIR: return adv_pair_answered(answer);
        case ST_LINK_ERROR: return error(40);
        case ST_KBD_WAIT: return kbd_waited(answer, false);
        case ST_KBD_ROM: return kbd_pair();
        case ST_KBD_DESC:
            kw.start = (uint16_t)(W[0] << 8 | W[1]); /* KBD_LOOP */
            return action(EXP_KW_ACTION_COPY_IN, 0, KBD_ROM_LOOP_ADDR, 1, ST_KBD_ROM_BYTE);
        case ST_KBD_ROM_BYTE:
            kw.mode = W[0];
            return action(EXP_KW_ACTION_COPY_IN, 0, kw.start, 1, ST_KBD_SERVED);
        case ST_KBD_SERVED:
            if (W[0] == kw.mode) return kbd_arm(); /* the loop is already there */
            return action(EXP_KW_ACTION_COPY_IN, 0, KBD_ROM_LOOP_ADDR, KBD_LOOP_LEN, ST_KBD_LOOP);
        case ST_KBD_LOOP:
            if (run(EXP_COMMAND_KBD_INSTALL) != EXP_STATUS_SUCCESS) return show_str("BLKBD: DRIVER FAILED", ST_FINISH);
            run(EXP_COMMAND_ROM_FROM_MCU); /* a staged copy doesn't have the loop: serve the MCU's */
            return kbd_arm();
        case ST_KBD_ARM:
            W[0] = 0x55; /* BASWORD's flag: the hook is on */
            return action(EXP_KW_ACTION_COPY_OUT, 0, 0x79D4, 1, ST_KBD_ARMED);
        case ST_KBD_ARMED: return show(kw.label, kw.label_len, ST_FINISH);
        case ST_STAGE_MCU_HOOK:
            if (W[0] != 0x55) return stage_mcu(); /* BASWORD's flag: no hook on */
            return action(EXP_KW_ACTION_COPY_IN, 0, KBD_ROM_LOOP_ADDR, KBD_LOOP_LEN, ST_STAGE_MCU_LOOP);
        case ST_STAGE_MCU_LOOP:
            run(EXP_COMMAND_KBD_INSTALL); /* refused: the hook's own fallback, ROM1's loop */
            return stage_mcu();
        case ST_STAGE_RAM_HOOK:
            if (W[0] != 0x55) return action(EXP_KW_ACTION_STAGE, kw.mode, 0, 0, ST_NONE);
            return action(EXP_KW_ACTION_COPY_IN, 0, KBD_ROM_LOOP_ADDR, KBD_LOOP_LEN, ST_STAGE_RAM_LOOP);
        case ST_STAGE_RAM_LOOP:
            run(EXP_COMMAND_KBD_INSTALL); /* refused: as ST_STAGE_MCU_LOOP */
            return action(EXP_KW_ACTION_STAGE, kw.mode, 0, 0, ST_NONE);
        case ST_WF_SCANNING: return wf_scanned(answer);
        case ST_WF_PICK: return wf_picked(answer);
        case ST_WF_CONNECTING: return wf_connect();
        case ST_WF_PASSWORD: return wf_password_key(answer);
        case ST_WF_FORGET_ALL:
            if (answer != KEY_Y) return done();
            W[0] = 0;
            return run(EXP_COMMAND_WIFI_FORGET) == EXP_STATUS_SUCCESS ? done() : error(40);
        case ST_SSH_OPENING: return ssh_open();
        case ST_SSH_WAIT:
            if (answer) { /* BREAK */
                run(EXP_COMMAND_SSH_CLOSE);
                return done();
            }
            return ssh_step(false);
        case ST_SSH_HOSTKEY: return ssh_hostkey_key(answer);
        case ST_SSH_PASSWORD: return ssh_password_key(answer);
        case ST_SSH_TERM:
            run(EXP_COMMAND_SSH_STEP); /* CLOSED now: why */
            return ssh_closed(W[1]);
        case ST_SSH_FORGET_ALL:
            if (answer != KEY_Y) return done();
            W[0] = 0;
            return run(EXP_COMMAND_SSH_FORGET) == EXP_STATUS_SUCCESS ? done() : error(40);
        case ST_PING_START: return ping_start();
        case ST_PING_ROUND: return ping_round(answer);
        case ST_PING_SUMMARY: return ping_summary();
        case ST_TIME_SET: return show(kw.label, kw.label_len, ST_FINISH);
        case ST_RPLC_PICK: return romrplc_picked(answer);
        case ST_RPLC_CONFIRM: return romrplc_confirmed(answer);
        case ST_ROMVER_CHUNK: return romver_chunk();
        case ST_RPLC_STAGED: return romrplc_staged();
        case ST_RPLC_CHECK: return romrplc_checked();
        case ST_INIT_CONFIRM:
            if (answer != KEY_Y) return done();
            /* The module ROM back on the MCU (as ROMRPLC does): the MCU
             * restarts after the erase, and serves it from flash then. */
            run(EXP_COMMAND_ROM_FROM_MCU);
            return action(EXP_KW_ACTION_REBOOT, 0, 0, 0, ST_INIT_SWITCH);
        case ST_BL_STATUS: {
            uint8_t text[LINE_WIDTH];
            screen_status(W);
            memcpy(text, kw.label, kw.label_len);
            return connected(text, kw.label_len, EXP_TIME_SOURCE_BLE);
        }
        case ST_INIT_SWITCH:
            /* The ROM resets whatever this says: it only waits for the status. */
            run(EXP_COMMAND_FACTORY_RESET);
            return done();
        case ST_UPD_PICK: return ecupdate_picked(answer);
        case ST_UPD_CONFIRM:
            if (answer != KEY_Y) {
                run(EXP_COMMAND_FW_CANCEL);
                return done();
            }
            return ecupdate_step(true);
        case ST_UPD_STAGE:
            if (answer) { /* BREAK: nothing installed, the staged copy just forgotten */
                run(EXP_COMMAND_FW_CANCEL);
                return show_str("ECUPDATE: STOPPED", ST_FINISH);
            }
            return ecupdate_step(false);
        case ST_UPD_INSTALL:
            /* The module ROM back on the MCU now, while the ROM waits here,
             * as ECINIT and ROMRPLC do: the restart serves the new one. */
            run(EXP_COMMAND_ROM_FROM_MCU);
            return action(EXP_KW_ACTION_REBOOT, 0, 0, 0, ST_UPD_SWITCH);
        case ST_UPD_SWITCH:
            /* Back here only if the install couldn't start (the MCU logs
             * why); the ROM resets either way, on the old firmware. */
            run(EXP_COMMAND_FW_INSTALL);
            return done();
        case ST_RPLC_SWITCH:
            /* The ROM resets whatever this says: it only waits for the status. */
            run(EXP_COMMAND_ROMRPLC_APPLY);
            return done();
        case ST_CE150_ROM:
            if (W[0] != 0xC0) return load_basic(false);
            return action(EXP_KW_ACTION_COPY_IN, 0, CE150_PAGE, 1, ST_CE150_PAGE);
        case ST_CE150_PAGE: return load_basic(W[0] == 0x55);
        default: return EXP_STATUS_ERROR;
    }
}

/* BASIC tokenizes its own keywords even inside an extension keyword's
 * arguments (confirmed in pc1500emu: "MCONF SLEEPWAIT=1000" arrives as
 * "SLEEP", token F1B3 (WAIT), "=1000"); only quoted text is left alone. So
 * the statement is expanded back to the characters typed before parsing.
 * The base ROM's keywords (ROM1.BIN) plus the CE-150's (tokenized when it's
 * attached), taken from their own keyword tables. */
static const struct {
    uint16_t code;
    const char *text;
} kBasicTokens[] = {
    {0xE680,"CSIZE"}, {0xE681,"GRAPH"}, {0xE682,"GLCURSOR"}, {0xE683,"LCURSOR"}, {0xE684,"SORGN"},
    {0xE685,"ROTATE"}, {0xE686,"TEXT"}, {0xE7A9,"RMT"}, {0xF084,"CURSOR"}, {0xF085,"USING"},
    {0xF088,"CLS"}, {0xF089,"CLOAD"}, {0xF08F,"MERGE"}, {0xF090,"LIST"}, {0xF091,"INPUT"},
    {0xF093,"GCURSOR"}, {0xF095,"CSAVE"}, {0xF097,"PRINT"}, {0xF09F,"GPRINT"}, {0xF0B2,"CHAIN"},
    {0xF0B5,"COLOR"}, {0xF0B6,"LF"}, {0xF0B7,"LINE"}, {0xF0B8,"LLIST"}, {0xF0B9,"LPRINT"},
    {0xF0BA,"RLINE"}, {0xF0BB,"TAB"}, {0xF0BC,"TEST"}, {0xF150,"AND"}, {0xF151,"OR"},
    {0xF158,"MEM"}, {0xF15B,"TIME"}, {0xF15C,"INKEY$"}, {0xF15D,"PI"}, {0xF160,"ASC"},
    {0xF161,"STR$"}, {0xF162,"VAL"}, {0xF163,"CHR$"}, {0xF164,"LEN"}, {0xF165,"DEG"},
    {0xF166,"DMS"}, {0xF167,"STATUS"}, {0xF168,"POINT"}, {0xF16B,"SQR"}, {0xF16D,"NOT"},
    {0xF16E,"PEEK#"}, {0xF16F,"PEEK"}, {0xF170,"ABS"}, {0xF171,"INT"}, {0xF172,"RIGHT$"},
    {0xF173,"ASN"}, {0xF174,"ACS"}, {0xF175,"ATN"}, {0xF176,"LN"}, {0xF177,"LOG"}, {0xF178,"EXP"},
    {0xF179,"SGN"}, {0xF17A,"LEFT$"}, {0xF17B,"MID$"}, {0xF17C,"RND"}, {0xF17D,"SIN"},
    {0xF17E,"COS"}, {0xF17F,"TAN"}, {0xF180,"AREAD"}, {0xF181,"ARUN"}, {0xF182,"BEEP"},
    {0xF183,"CONT"}, {0xF186,"GRAD"}, {0xF187,"CLEAR"}, {0xF18A,"CALL"}, {0xF18B,"DIM"},
    {0xF18C,"DEGREE"}, {0xF18D,"DATA"}, {0xF18E,"END"}, {0xF192,"GOTO"}, {0xF194,"GOSUB"},
    {0xF196,"IF"}, {0xF198,"LET"}, {0xF199,"RETURN"}, {0xF19A,"NEXT"}, {0xF19B,"NEW"},
    {0xF19C,"ON"}, {0xF19D,"OPN"}, {0xF19E,"OFF"}, {0xF1A0,"POKE#"}, {0xF1A1,"POKE"},
    {0xF1A2,"PAUSE"}, {0xF1A4,"RUN"}, {0xF1A5,"FOR"}, {0xF1A6,"READ"}, {0xF1A7,"RESTORE"},
    {0xF1A8,"RANDOM"}, {0xF1AA,"RADIAN"}, {0xF1AB,"REM"}, {0xF1AC,"STOP"}, {0xF1AD,"STEP"},
    {0xF1AE,"THEN"}, {0xF1AF,"TRON"}, {0xF1B0,"TROFF"}, {0xF1B1,"TO"}, {0xF1B3,"WAIT"},
    {0xF1B4,"ERROR"}, {0xF1B5,"LOCK"}, {0xF1B6,"UNLOCK"},
};

/* A token's text: the base ROM's, the CE-150's, or this module's own (a
 * setting like AUTOSTAGE arrives as "AUTO" + the STAGE token). Below, with
 * BLLIST's table. */
static const char *token_text(uint16_t code);

/* The statement (src = window + 2, at most EXP_KW_LINE_LEN bytes) ->
 * kw.line, with kw.raw[] mapping each character back to its offset in src.
 * Stops at ':' or 0x0D outside quotes, and returns that offset: the
 * statement's length, where BASIC resumes. A token not in the table is kept
 * as its two bytes, which no parser accepts. */
static uint8_t detokenize(const uint8_t *src) {
    uint8_t in = 0, out = 0;
    bool quoted = false;
    while (in < EXP_KW_LINE_LEN && src[in] != CR && (quoted || src[in] != ':') && out < KW_TEXT_MAX) {
        uint8_t c = src[in];
        if (c == '"') quoted = !quoted;
        if (!quoted && c >= 0xE0 && in + 1 < EXP_KW_LINE_LEN) {
            const char *text = token_text((uint16_t)((c << 8) | src[in + 1]));
            if (text) {
                while (*text && out < KW_TEXT_MAX) {
                    kw.raw[out] = in;
                    kw.line[out++] = (uint8_t)*text++;
                }
                in += 2;
                continue;
            }
        }
        kw.raw[out] = in;
        kw.line[out++] = c;
        in++;
    }
    kw.raw[out] = in;
    kw.line[out] = CR;
    return in;
}

/* ---- BLE (2026-09-27) ----
 *
 * The PC-1500 Link, BLE_PROTOCOL.md. The link itself is the MCU's
 * (EXP_COMMAND_BLE_*); these only parse, and turn values and program lines
 * into text. BLSAVE/BLLOAD are SDSAVE/SDLOAD with the peer's file store in
 * place of the card (is_ble() above). */

#define BL_TEXT_MAX 1000 /* one EXP_COMMAND_BLE_TEXT: 2 length bytes + this fit the 1K area */
#define BL_ZONE 13       /* BLPRINT's ',' moves to the next 13-column zone */

static uint8_t bl_text[BL_TEXT_MAX];
static uint16_t bl_len;
static uint8_t bl_col; /* the column the peer's text is at, across BLPRINTs */
static bool bl_failed;
static uint16_t bl_frames; /* TEXT frames sent: BLLIST checks for BREAK after each */
static uint8_t bl_chunk[EXP_MAX_TRANSFER_LEN]; /* BLLIST: a copy, since sending text reuses the window */

/* Sends what's buffered as TEXT; false (and remembered) if it failed. */
static bool bl_flush(void) {
    if (bl_len == 0 || bl_failed) return !bl_failed;
    W[0] = (uint8_t)(bl_len >> 8);
    W[1] = (uint8_t)bl_len;
    memcpy(W + 2, bl_text, bl_len);
    bl_len = 0;
    bl_frames++;
    if (run(EXP_COMMAND_BLE_TEXT) != EXP_STATUS_SUCCESS) bl_failed = true;
    return !bl_failed;
}

static void bl_putc(uint8_t c) {
    if (bl_len == BL_TEXT_MAX && !bl_flush()) return;
    bl_text[bl_len++] = c;
    bl_col = c == CR || c == FF ? 0 : (uint8_t)(bl_col + 1); /* FF clears the console */
}

static void bl_puts(const char *text) {
    while (*text) bl_putc((uint8_t)*text++);
}

static uint8_t bl_finish(void) { return bl_flush() ? done() : error(40); }

/* A whole number as decimal digits into `out`; returns the length. */
static uint8_t format_uint(uint32_t n, char *out) {
    char digits[10];
    uint8_t count = 0, len = 0;
    do {
        digits[count++] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    while (count) out[len++] = digits[--count];
    out[len] = 0;
    return len;
}

/* The arithmetic register (TRM sec.5-3: decimal, or AR_BINARY) as text,
 * the way BASIC's STR$ writes it -- worked out from, and tested against,
 * STR$ in pc1500emu: up to 10 significant digits, trailing zeros dropped;
 * 0.5 with its leading zero, as long as at most 9 digits follow "0.";
 * otherwise, and from 1E10 up, 3.333333333E-01 / 1.5E 10 (a two-digit
 * exponent, a space for a positive one). */
static void format_number(const uint8_t *reg, char *out) {
    uint8_t digits[10], n = 0;
    int8_t exponent;
    if (reg[4] == AR_BINARY) {
        int16_t b = (int16_t)((reg[5] << 8) | reg[6]);
        if (b < 0) *out++ = '-';
        format_uint(b < 0 ? (uint32_t)(-(int32_t)b) : (uint32_t)b, out);
        return;
    }
    for (uint8_t i = 0; i < 10; i++) {
        uint8_t pair = reg[2 + i / 2];
        digits[i] = (i & 1) ? (uint8_t)(pair & 0x0F) : (uint8_t)(pair >> 4);
        if (digits[i]) n = (uint8_t)(i + 1);
    }
    if (n == 0) {
        strcpy(out, "0");
        return;
    }
    exponent = (int8_t)reg[0];
    if (reg[1] & 0x80) *out++ = '-';
    if (exponent >= 0 && exponent <= 9) {
        for (int8_t i = 0; i <= exponent; i++) *out++ = (char)('0' + (i < n ? digits[i] : 0));
        if (n > exponent + 1) {
            *out++ = '.';
            for (uint8_t i = (uint8_t)(exponent + 1); i < n; i++) *out++ = (char)('0' + digits[i]);
        }
    } else if (exponent < 0 && n - exponent - 1 <= 9) {
        *out++ = '0';
        *out++ = '.';
        for (int8_t i = -1; i > exponent; i--) *out++ = '0';
        for (uint8_t i = 0; i < n; i++) *out++ = (char)('0' + digits[i]);
    } else {
        uint8_t e = (uint8_t)(exponent < 0 ? -exponent : exponent);
        *out++ = (char)('0' + digits[0]);
        if (n > 1) {
            *out++ = '.';
            for (uint8_t i = 1; i < n; i++) *out++ = (char)('0' + digits[i]);
        }
        *out++ = 'E';
        *out++ = exponent < 0 ? '-' : ' ';
        *out++ = (char)('0' + e / 10);
        *out++ = (char)('0' + e % 10);
    }
    *out = 0;
}

/* The FL store (2026-11-02, fl_store.h): named values in the MCU's flash.
 * FLSET "key",value    a number or a string (any expression), kept
 * FLGET "key",var      into a variable: 0 / blank if there's no such key
 * FLRM "key"           gone (no error if it wasn't there)
 * FLLS                 browse the keys and their values
 * FLDF                 the room left
 * A key is 1-16 characters (no '"' or '='), any string expression. ERROR
 * 40 if the store is full or its flash fails, ERROR 42 for FLGET of a
 * number into a string variable or the other way round. */
static uint8_t fl_key[1 + FL_KEY_MAX]; /* [len][key], kept across the round trips */
static uint8_t fl_lines[EXP_DIR_MAX_ENTRIES][LINE_WIDTH];

static bool fl_key_arg(void) {
    const value_t *v;
    if (!expr(&v) || !is_string(v) || v->len == 0 || v->len > FL_KEY_MAX) return false;
    for (uint8_t i = 0; i < v->len; i++)
        if (v->text[i] < 0x20 || v->text[i] > 0x7E || v->text[i] == '"' || v->text[i] == '=') return false;
    fl_key[0] = v->len;
    memcpy(fl_key + 1, v->text, v->len);
    return true;
}

static void fl_key_to_window(void) { memcpy(W, fl_key, 1u + fl_key[0]); }

static uint8_t fl_chunk_len(const uint8_t *c) { return c[0] == 'N' ? 9 : (uint8_t)(2 + c[1]); }

/* One record as a listing line: KEY=value, a string in quotes. */
static void fl_line(const uint8_t *rec, uint8_t *line) {
    char text[2 * LINE_WIDTH + 24];
    uint8_t kl = rec[0], n = 0;
    const uint8_t *c = rec + 1 + kl;
    memcpy(text, rec + 1, kl);
    n = kl;
    text[n++] = '=';
    if (c[0] == 'N') {
        format_number(c + 1, text + n);
        n = (uint8_t)strlen(text);
    } else {
        uint8_t len = c[1] > LINE_WIDTH ? LINE_WIDTH : c[1];
        text[n++] = '"';
        memcpy(text + n, c + 2, len);
        n = (uint8_t)(n + len);
        text[n++] = '"';
    }
    memset(line, ' ', LINE_WIDTH);
    memcpy(line, text, n > LINE_WIDTH ? LINE_WIDTH : n);
}

static uint8_t flls(void) {
    uint16_t count = 0, total = 1;
    while (count < total && count < EXP_DIR_MAX_ENTRIES) {
        W[0] = (uint8_t)(count >> 8);
        W[1] = (uint8_t)count;
        if (run(EXP_COMMAND_FL_LIST) != EXP_STATUS_SUCCESS) return error(40);
        total = (uint16_t)(W[0] << 8 | W[1]);
        uint8_t got = W[2];
        if (got == 0) break;
        const uint8_t *rec = W + 3;
        for (uint8_t i = 0; i < got && count < EXP_DIR_MAX_ENTRIES; i++) {
            fl_line(rec, fl_lines[count++]);
            rec += 1 + rec[0] + fl_chunk_len(rec + 1 + rec[0]);
        }
    }
    if (run(EXP_COMMAND_FL_INFO) != EXP_STATUS_SUCCESS) return error(40);
    uint16_t used = (uint16_t)(W[0] << 8 | W[1]), capacity = (uint16_t)(W[2] << 8 | W[3]);
    char summary[EXP_DIR_SUMMARY_LEN + 8];
    snprintf(summary, sizeof summary, "%u KEYS, %u BYTES FREE", (unsigned)total, (unsigned)(capacity - used));
    W[0] = (uint8_t)(count >> 8);
    W[1] = (uint8_t)count;
    for (uint16_t i = 0; i < count; i++) {
        uint8_t *record = W + 2 + i * EXP_DIR_RECORD_SIZE;
        memset(record, 0, EXP_DIR_RECORD_SIZE);
        memcpy(record, fl_lines[i], LINE_WIDTH);
    }
    uint8_t *sum = W + 2 + count * EXP_DIR_RECORD_SIZE;
    memset(sum, ' ', EXP_DIR_SUMMARY_LEN);
    memcpy(sum, summary, strlen(summary) > EXP_DIR_SUMMARY_LEN ? EXP_DIR_SUMMARY_LEN : strlen(summary));
    return browse(0, ST_NONE);
}

static uint8_t fl_keyword(void) {
    if (kw.id == KW_FLLS || kw.id == KW_FLDF) {
        if (skip() != CR) return error(1);
        if (kw.id == KW_FLLS) return flls();
        if (run(EXP_COMMAND_FL_INFO) != EXP_STATUS_SUCCESS) return error(40);
        uint16_t used = (uint16_t)(W[0] << 8 | W[1]), capacity = (uint16_t)(W[2] << 8 | W[3]);
        char text[LINE_WIDTH + 8];
        snprintf(text, sizeof text, "%u OF %u BYTES FREE", (unsigned)(capacity - used), (unsigned)capacity);
        return show_str(text, ST_FINISH);
    }
    if (!fl_key_arg()) return fail();
    if (kw.id == KW_FLRM) {
        if (skip() != CR) return fail();
        fl_key_to_window();
        uint8_t status = run(EXP_COMMAND_FL_RM);
        return status == EXP_STATUS_SUCCESS || status == EXP_STATUS_EOF ? done() : error(40);
    }
    if (skip() != ',') return fail();
    kw.pos++;
    if (kw.id == KW_FLGET) {
        if (!parse_var(&kw.var) || skip() != CR) return error(1);
        return action(EXP_KW_ACTION_VAR_LOOKUP, 0, kw.var, 0, ST_FLGET_LOOKUP);
    }
    if (skip() == CR) return error(1);
    return eval_at(kw.raw[kw.pos], ST_FLSET_VALUE);
}

static uint8_t flset_value(void) {
    uint8_t end = W[W_ACTION + EXP_KW_B_LO];
    uint8_t kl = fl_key[0];
    result_to_chunk(); /* at W + 1 */
    memmove(W + 1 + kl, W + 1, fl_chunk_len(W + 1));
    fl_key_to_window();
    while (cur() != CR && kw.raw[kw.pos] < end) kw.pos++;
    if (skip() != CR) return error(1);
    return run(EXP_COMMAND_FL_SET) == EXP_STATUS_SUCCESS ? done() : error(40);
}

static uint8_t flget_looked_up(void) {
    uint8_t type = W[0], status;
    fl_key_to_window();
    status = run(EXP_COMMAND_FL_GET);
    if (status == EXP_STATUS_EOF) {
        memset(W, 0, var_size(type));
    } else if (status != EXP_STATUS_SUCCESS) {
        return error(40);
    } else if (!chunk_to_storage(type)) {
        return error(42);
    }
    return action(EXP_KW_ACTION_VAR_STORE, 0, 0, 0, ST_FINISH);
}

/* BLSCAN [seconds]     scan (default 3s), pick a peer from the listing
 * BLCON name           connect to the peer advertising that name (not the
 *                      emulator on Windows: it can't advertise its own name)
 * BLDISC               disconnect */
/* A link that failed: an unpaired or no-longer-paired peer says so (then
 * ERROR 40); anything else is just ERROR 40. */
static uint8_t link_failed(void) {
    if (W[0] == EXP_BLE_ERR_NOT_PAIRED) return show_str("BLE: NOT PAIRED - BLPAIR", ST_LINK_ERROR);
    if (W[0] == EXP_BLE_ERR_AUTH_FAILED) return show_str("BLE: PAIRING LOST - BLPAIR", ST_LINK_ERROR);
    return error(40);
}

/* WFCON/BLCON connected (2026-10-08): the clock set first if the MCU has
 * the time from `source` (EXP_TIME_SOURCE_*, time_sync.h -- not with
 * MCONF TIMESYNC=0, nor from another PC-1500), then `text` shown. */
static uint8_t connected(const uint8_t *text, uint8_t len, uint8_t source) {
    memcpy(kw.label, text, len);
    kw.label_len = len;
    W[0] = source;
    if (run(EXP_COMMAND_TIME_GET) == EXP_STATUS_SUCCESS) return action(EXP_KW_ACTION_SETTIME, 0, 0, 0, ST_TIME_SET);
    return show(kw.label, kw.label_len, ST_FINISH);
}

static uint8_t bl_connected(uint8_t status) {
    uint8_t text[LINE_WIDTH], len = W[0];
    if (status != EXP_STATUS_SUCCESS) return link_failed();
    if (len > LINE_WIDTH - 11) len = LINE_WIDTH - 11;
    memcpy(text, "CONNECTED: ", 11);
    memcpy(text + 11, W + 1, len);
    bl_col = 0;
    /* The Screen pane's indicators start from what the LCD shows now: the
     * bus watch only sees them change (screen.h drops them with BLDISP=0). */
    memcpy(kw.label, text, (size_t)(11 + len));
    kw.label_len = (uint8_t)(11 + len);
    return copy_in(0x764Eu, 2, ST_BL_STATUS);
}

static uint8_t blscan(void) {
    const value_t *v;
    uint16_t seconds = 3;
    if (skip() != CR && (!expr(&v) || !to_uint(v, 30, &seconds) || seconds == 0 || skip() != CR)) return fail();
    W[0] = (uint8_t)seconds;
    if (run(EXP_COMMAND_BLE_SCAN) != EXP_STATUS_SUCCESS) return error(40);
    if (W[0] == 0 && W[1] == 0) return show_str("BLE: NO PEERS FOUND", ST_FINISH);
    return browse(EXP_KW_BROWSE_PICK_C, ST_BL_PICK);
}

static uint8_t bl_pick(uint8_t index) {
    W[0] = index;
    return bl_connected(run(EXP_COMMAND_BLE_CONNECT));
}

/* BLCON [name] -- no name: the last host connected to (2026-10-18). */
static uint8_t blconnect(void) {
    if (skip() == CR) {
        W[0] = 0;
        W[1] = 0;
        return bl_connected(run(EXP_COMMAND_BLE_CONNECT_NAME));
    }
    if (!name_arg() || skip() != CR) return fail();
    return bl_connected(run(EXP_COMMAND_BLE_CONNECT_NAME));
}

/* ---- peer-to-peer (2026-09-28, BLE_PROTOCOL.md "Peer-to-peer files") ----
 *
 * Each of these waits for the other PC-1500, a POLL at a time, and BREAK
 * stops the wait and returns to BASIC. */

/* The first POLL of a wait, showing what it waits for. */
static uint8_t wait_start(const char *text, uint8_t next) {
    memset(W, ' ', LINE_WIDTH);
    memcpy(W, text, strlen(text));
    return action(EXP_KW_ACTION_POLL, EXP_KW_POLL_CLEAR | EXP_KW_POLL_SHOW, 0, 0, next);
}

static uint8_t wait_more(uint8_t next) { return action(EXP_KW_ACTION_POLL, 0, 0, 0, next); }

/* Shows `text` and carries on at `next` (one POLL): "SENDING..." once a
 * transfer is agreed, which for a big file would otherwise look like a
 * hang. A BREAK from before it is dropped; one during it is the answer,
 * which only BLGET/BLPUT SD's copying looks at. */
static uint8_t show_line(const char *text, uint8_t next) {
    memset(W, ' ', LINE_WIDTH);
    memcpy(W, text, strlen(text));
    return action(EXP_KW_ACTION_POLL, EXP_KW_POLL_CLEAR | EXP_KW_POLL_SHOW, 0, 0, next);
}

/* BLGET name / BLPUT SD copy between the card and the link a step of this
 * many bytes at a time (2026-11-18): about 2 s over BLE, then the progress
 * line and back. All in one step, an 85 KB BLGET outran the MCU's 30 s
 * command watchdog (monitor.c COMMAND_TIMEOUT_US) and ended in ERROR 1. */
#define XFER_STEP 4096u

/* "BLGET: 40960/87040", or "BLPUT: 40960 BYTES" with no size; BREAK
 * pressed while the step ran (or during this) is the next step's answer:
 * not cleared here. */
static uint8_t xfer_progress(const char *who, uint8_t next) {
    char line[LINE_WIDTH + 1];
    if (kw.xfer_size != 0xFFFFFFFFu)
        snprintf(line, sizeof line, "%s: %lu/%lu", who, (unsigned long)kw.xfer_pos, (unsigned long)kw.xfer_size);
    else
        snprintf(line, sizeof line, "%s: %lu BYTES", who, (unsigned long)kw.xfer_pos);
    memset(W, ' ', LINE_WIDTH);
    memcpy(W, line, strlen(line));
    return action(EXP_KW_ACTION_POLL, EXP_KW_POLL_SHOW, 0, 0, next);
}

/* EXP_BLE_STATUS_* (the peer's name at W+2, length W[1]), or 0. */
static uint8_t bl_status(void) { return run(EXP_COMMAND_BLE_STATUS) == EXP_STATUS_SUCCESS ? W[0] : 0; }

/* BLADV -- advertise, and wait for another PC-1500 to BLSCAN/BLCON. */
static uint8_t bladv(void) {
    if (skip() != CR) return error(1);
    W[0] = 1;
    if (run(EXP_COMMAND_BLE_ADVERTISE) != EXP_STATUS_SUCCESS) return error(40);
    if (bl_status() & EXP_BLE_STATUS_LINKED) return adv_waited(0);
    return wait_start("BLADV: WAITING", ST_ADV_WAIT);
}

static uint8_t adv_waited(uint8_t brk) {
    uint8_t s = bl_status();
    if (s & EXP_BLE_STATUS_PAIR_ASK) { /* a connector's BLPAIR: its code */
        uint8_t text[LINE_WIDTH];
        memcpy(text, "PAIR CODE ", 10);
        memcpy(text + 10, W + EXP_BLE_FILE_ARGS, 6);
        memcpy(text + 16, " Y/N", 4);
        return show(text, 20, ST_ADV_PAIR);
    }
    if (s & EXP_BLE_STATUS_LINKED) {
        W[0] = W[1]; /* STATUS's [len][name] -> CONNECT's */
        memmove(W + 1, W + 2, W[0]);
        return bl_connected(EXP_STATUS_SUCCESS);
    }
    if (brk) {
        W[0] = 0;
        run(EXP_COMMAND_BLE_ADVERTISE);
        return done();
    }
    return wait_more(ST_ADV_WAIT);
}

/* Closes BLPUT SD's file, if it has one open. */
static void put_close_card(void) {
    if (kw.mode == PUT_SD) run(EXP_COMMAND_CLOSE_SD_FILE);
}

/* BLPUT                     the BASIC program
 * BLPUT M start,end[,call]  memory, with SDSAVE M's header
 * BLPUT SD name             a file from the card, sent as BASIC...
 * BLPUT SD M name           ...or as an M file (the card doesn't say which)
 * The receiver's BLGET says where it goes; the offer's name is the file's
 * (none for memory). */
static uint8_t blput(void) {
    const value_t *v;
    uint8_t *args, kind = EXP_BLE_KIND_BASIC;
    uint32_t size = 0xFFFFFFFFu; /* unknown: BASIC is streamed; the card's isn't sized */
    memset(kw.names, 0, NAME_SLOT);
    if (skip() == CR) {
        kw.mode = SAVE_BASIC;
    } else if (word("SD")) {
        if (m_flag()) kind = EXP_BLE_KIND_M;
        if (!name_arg() || skip() != CR) return fail();
        memcpy(kw.names, W, NAME_SLOT);
        kw.mode = PUT_SD;
    } else if (cur() == 'M') {
        kw.pos++;
        if (cur() == ',') kw.pos++;
        if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.start) || skip() != ',') return fail();
        kw.pos++;
        if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.end) || kw.end < kw.start) return fail();
        kw.call = 0;
        if (skip() == ',') {
            kw.pos++;
            if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.call)) return fail();
        }
        if (skip() != CR) return fail();
        kind = EXP_BLE_KIND_M;
        size = (uint32_t)(kw.end - kw.start) + 1u + CE158_HEADER_LEN;
        kw.mode = SAVE_M;
    } else {
        return error(1);
    }
    if (kw.mode == PUT_SD) {
        memcpy(W, kw.names, NAME_SLOT);
        if (run(EXP_COMMAND_OPEN_SD_FILE_READ) != EXP_STATUS_SUCCESS) return error(40);
        kw.xfer_pos = 0;
        kw.xfer_size = 0xFFFFFFFFu; /* not asked: the progress counts up */
    }
    memcpy(W, kw.names, NAME_SLOT);
    args = W + EXP_BLE_FILE_ARGS;
    args[0] = kind;
    args[1] = 0;
    args[2] = (uint8_t)(size >> 24);
    args[3] = (uint8_t)(size >> 16);
    args[4] = (uint8_t)(size >> 8);
    args[5] = (uint8_t)size;
    if (run(EXP_COMMAND_BLE_OFFER) != EXP_STATUS_SUCCESS) {
        put_close_card();
        return error(40);
    }
    return wait_start("BLPUT: WAITING FOR BLGET", ST_PUT_WAIT);
}

/* BLPUT SD: the file, a piece at a time, from the card to the peer -- a
 * step (XFER_STEP) per call, then the progress line. BREAK abandons it. */
static uint8_t put_card(uint8_t brk) {
    uint32_t moved = 0;
    while (!brk && moved < XFER_STEP) {
        uint16_t n;
        W[W_LENGTH_PORT] = (uint8_t)(EXP_MAX_TRANSFER_LEN >> 8);
        W[W_LENGTH_PORT + 1] = (uint8_t)EXP_MAX_TRANSFER_LEN;
        if (run(EXP_COMMAND_READ_FROM_SD_FILE) != EXP_STATUS_SUCCESS) break;
        n = (uint16_t)(W[W_LENGTH_PORT] << 8 | W[W_LENGTH_PORT + 1]);
        if (n == 0) { /* the end */
            run(EXP_COMMAND_CLOSE_SD_FILE);
            W[0] = 0;
            return run(EXP_COMMAND_BLE_DATA_CLOSE) == EXP_STATUS_SUCCESS ? done() : error(40);
        }
        if (run(EXP_COMMAND_BLE_DATA_WRITE) != EXP_STATUS_SUCCESS) break; /* the length port: READ's count */
        kw.xfer_pos += n;
        moved += n;
    }
    if (moved >= XFER_STEP) return xfer_progress("BLPUT", ST_PUT_SENDING);
    run(EXP_COMMAND_CLOSE_SD_FILE);
    W[0] = 1; /* abandon */
    run(EXP_COMMAND_BLE_DATA_CLOSE);
    return brk ? done() : error(40);
}

static uint8_t put_send(uint8_t brk) { return kw.mode == PUT_SD ? put_card(brk) : save_opened(); }

static uint8_t put_waited(uint8_t brk) {
    uint8_t s = bl_status();
    if (s & EXP_BLE_STATUS_ANSWERED) {
        if (!(s & EXP_BLE_STATUS_ACCEPTED)) {
            put_close_card();
            return show_str("BLPUT: REFUSED", ST_FINISH);
        }
        W[0] = kw.mode != PUT_SD; /* routed: the ROM's SAVE moves the bytes */
        if (run(EXP_COMMAND_BLE_SEND) != EXP_STATUS_SUCCESS) {
            put_close_card();
            return error(40);
        }
        return show_line("BLPUT: SENDING...", ST_PUT_SENDING);
    }
    if (!(s & EXP_BLE_STATUS_LINKED)) {
        put_close_card();
        return error(40);
    }
    if (brk) {
        run(EXP_COMMAND_BLE_WITHDRAW);
        put_close_card();
        return done();
    }
    return wait_more(ST_PUT_WAIT);
}

/* BLGET              into memory: a BASIC file as the program, an M file
 *                    at its header's load address (CALLed if it has one)
 * BLGET name[,-Y]    onto the card as `name` (asks before overwriting)
 * From another PC-1500 these wait for its BLPUT. From the app (2026-11-17)
 * nothing waits: BLGET name fetches the app's file `name` (a path in its
 * folders, as BLLOAD's), and a bare BLGET browses the app's folder, G
 * getting the pick onto the card as BLGET "name" would (2026-11-18). */
static uint8_t get_host(void);

static uint8_t blget(void) {
    kw.mode = GET_MEMORY;
    if (skip() == CR && (bl_status() & EXP_BLE_STATUS_SERVER)) {
        return bl_browse(EXP_KW_BROWSE_PICK_G, ST_BL_GET_PICK);
    }
    if (skip() != CR) {
        if (!name_arg() || !parse_yflag()) return fail();
        return get_named();
    }
    return get_start();
}

/* BLGET "name" (or a pick), its name slot at W: onto the card, asking
 * before overwriting unless -Y. */
static uint8_t get_named(void) {
    memcpy(kw.names, W, NAME_SLOT);
    kw.mode = GET_SD;
    if (!kw.yflag && run(EXP_COMMAND_OPEN_SD_FILE_READ) == EXP_STATUS_SUCCESS) {
        run(EXP_COMMAND_CLOSE_SD_FILE);
        return show_str("FILE EXISTS. OVERWRITE Y/N", ST_GET_CONFIRM);
    }
    return get_start();
}

static uint8_t get_start(void) {
    uint8_t s = bl_status();
    if (!(s & EXP_BLE_STATUS_LINKED)) return error(40);
    if (s & EXP_BLE_STATUS_SERVER) return get_host();
    return wait_start("BLGET: WAITING FOR BLPUT", ST_GET_WAIT);
}

/* The size FILE_GET or OFFER_GET just gave, for the progress line. */
static void xfer_start(void) {
    const uint8_t *a = W + EXP_BLE_FILE_ARGS + 2;
    kw.xfer_pos = 0;
    kw.xfer_size = (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
}

/* BLGET name from the app: FILE_GET, unrouted, into a new card file --
 * asked for first, so a name the app hasn't got leaves the card alone. */
static uint8_t get_host(void) {
    memcpy(W, kw.names, NAME_SLOT);
    W[EXP_BLE_FILE_ARGS] = 0; /* unrouted: the SD commands stay on the card */
    if (run(EXP_COMMAND_BLE_FILE_GET) != EXP_STATUS_SUCCESS) return error(40);
    xfer_start();
    memcpy(W, kw.names, NAME_SLOT);
    if (run(EXP_COMMAND_CREATE_SD_FILE) != EXP_STATUS_SUCCESS) {
        W[0] = 1; /* abandon */
        run(EXP_COMMAND_BLE_DATA_CLOSE);
        return error(40);
    }
    return show_line("BLGET: RECEIVING...", ST_GET_RECEIVING);
}

/* BLGET name: the file, a piece at a time, from the peer to the card. */
static uint8_t get_card(void) {
    memcpy(W, kw.names, NAME_SLOT);
    if (run(EXP_COMMAND_CREATE_SD_FILE) != EXP_STATUS_SUCCESS) {
        W[0] = 0; /* refuse */
        W[1] = 0;
        run(EXP_COMMAND_BLE_ANSWER);
        return error(40);
    }
    W[0] = 1; /* accept, unrouted: the SD commands stay on the card */
    W[1] = 0;
    if (run(EXP_COMMAND_BLE_ANSWER) != EXP_STATUS_SUCCESS) {
        run(EXP_COMMAND_CLOSE_SD_FILE);
        return error(40);
    }
    return show_line("BLGET: RECEIVING...", ST_GET_RECEIVING);
}

/* ...and the pieces, once "RECEIVING..." is up: a step (XFER_STEP) per
 * call, then the progress line. BREAK abandons it, and the part-file goes
 * (as it does when the transfer fails). */
static uint8_t get_card_data(uint8_t brk) {
    uint32_t moved = 0;
    while (!brk && moved < XFER_STEP) {
        uint16_t n;
        W[W_LENGTH_PORT] = (uint8_t)(EXP_MAX_TRANSFER_LEN >> 8);
        W[W_LENGTH_PORT + 1] = (uint8_t)EXP_MAX_TRANSFER_LEN;
        if (run(EXP_COMMAND_BLE_DATA_READ) != EXP_STATUS_SUCCESS) break;
        n = (uint16_t)(W[W_LENGTH_PORT] << 8 | W[W_LENGTH_PORT + 1]);
        if (n == 0) { /* FILE_END */
            bool ok;
            W[0] = 0;
            ok = run(EXP_COMMAND_BLE_DATA_CLOSE) == EXP_STATUS_SUCCESS;
            ok = run(EXP_COMMAND_CLOSE_SD_FILE) == EXP_STATUS_SUCCESS && ok;
            return ok ? done() : error(40);
        }
        if (run(EXP_COMMAND_WRITE_TO_SD_FILE) != EXP_STATUS_SUCCESS) break; /* READ's count */
        kw.xfer_pos += n;
        moved += n;
    }
    if (moved >= XFER_STEP) return xfer_progress("BLGET", ST_GET_RECEIVING);
    W[0] = 1; /* abandon */
    run(EXP_COMMAND_BLE_DATA_CLOSE);
    run(EXP_COMMAND_CLOSE_SD_FILE);
    memcpy(W, kw.names, NAME_SLOT);
    run(EXP_COMMAND_REMOVE_SD_FILE);
    return brk ? done() : error(40);
}

static uint8_t get_receive(uint8_t brk) { return kw.mode == GET_SD ? get_card_data(brk) : load_opened(); }

static uint8_t get_waited(uint8_t brk) {
    uint8_t s = bl_status();
    if (s & EXP_BLE_STATUS_OFFER_IN) {
        uint8_t kind;
        if (run(EXP_COMMAND_BLE_OFFER_GET) != EXP_STATUS_SUCCESS) return error(40);
        kind = W[EXP_BLE_FILE_ARGS];
        xfer_start();
        if (kw.mode == GET_SD) return get_card();
        W[0] = 1; /* accept, routed: the ROM's LOAD moves the bytes */
        W[1] = 1;
        if (run(EXP_COMMAND_BLE_ANSWER) != EXP_STATUS_SUCCESS) return error(40);
        kw.mode = kind == EXP_BLE_KIND_M ? LOAD_M_HEADER : LOAD_BASIC;
        return show_line("BLGET: RECEIVING...", ST_GET_RECEIVING);
    }
    if (!(s & EXP_BLE_STATUS_LINKED)) return error(40);
    if (brk) return done();
    return wait_more(ST_GET_WAIT);
}

/* ---- pairing (2026-10-03, BLE_PROTOCOL.md sec.7) ----
 *
 * Once per pair of devices: BLPAIR here, the app's Accept (or BLADV's Y/N
 * on another PC-1500) there, after both people have checked the code is
 * the same at both ends. Every BLCON after that authenticates by itself. */

/* BLPAIR          scan, pick a peer with P, and pair with it
 * BLPAIR name     pair with the peer advertising that name */
static uint8_t blpair(void) {
    const value_t *v;
    if (skip() == CR) {
        W[0] = 3;
        if (run(EXP_COMMAND_BLE_SCAN) != EXP_STATUS_SUCCESS) return error(40);
        if (W[0] == 0 && W[1] == 0) return show_str("BLE: NO PEERS FOUND", ST_FINISH);
        return browse(EXP_KW_BROWSE_PICK_P, ST_PAIR_PICK);
    }
    if (!expr(&v) || !is_string(v) || v->len == 0 || skip() != CR) return fail();
    W[0] = 1;
    W[1] = v->len > EXP_PATH_ARG_LEN ? EXP_PATH_ARG_LEN : v->len;
    memcpy(W + 2, v->text, W[1]);
    return pair_begun(run(EXP_COMMAND_BLE_PAIR_BEGIN));
}

/* Keys exchanged: show the code, for this side's Y/N. */
static uint8_t pair_begun(uint8_t status) {
    uint8_t text[LINE_WIDTH];
    if (status != EXP_STATUS_SUCCESS) return W[0] == EXP_BLE_ERR_AUTH_FAILED ? show_str("BLPAIR: FAILED", ST_LINK_ERROR) : error(40);
    memcpy(text, "PAIR CODE ", 10);
    memcpy(text + 10, W, 6);
    memcpy(text + 16, " Y/N", 4);
    return show(text, 20, ST_PAIR_ANSWER);
}

/* This side's answer (kw.mode) to the peer; until the peer's user answers,
 * again after each POLL. */
static uint8_t pair_confirm(bool first) {
    W[0] = kw.mode ? 1 : 0;
    if (run(EXP_COMMAND_BLE_PAIR_CONFIRM) != EXP_STATUS_SUCCESS) return link_failed();
    if (W[0] == 1) { /* paired, and the link authenticated: as BLCON's */
        memmove(W, W + 1, (uint16_t)(1 + W[1]));
        return bl_connected(EXP_STATUS_SUCCESS);
    }
    if (W[0] == 2) return kw.mode ? show_str("BLPAIR: REFUSED", ST_FINISH) : done();
    return first ? wait_start("BLPAIR: WAITING FOR PEER", ST_PAIR_WAIT) : wait_more(ST_PAIR_WAIT);
}

/* BLUNPAIR        forget every pairing (asks first)
 * BLUNPAIR name   forget the one with that name (ERROR 40 if none) */
static uint8_t blunpair(void) {
    const value_t *v;
    if (skip() == CR) return show_str("FORGET ALL PAIRINGS Y/N", ST_UNPAIR_ALL);
    if (!expr(&v) || !is_string(v) || v->len == 0 || skip() != CR) return fail();
    W[0] = v->len > 16 ? 16 : v->len;
    memcpy(W + 1, v->text, W[0]);
    if (run(EXP_COMMAND_BLE_UNPAIR) != EXP_STATUS_SUCCESS || W[0] == 0) return error(40);
    return done();
}

/* BLADV's side: this user's answer to the connector's pairing; then on
 * waiting (the connector's next HELLO makes the link). */
static uint8_t adv_pair_answered(uint8_t answer) {
    W[0] = answer == KEY_Y ? 1 : 0;
    run(EXP_COMMAND_BLE_PAIR_ANSWER);
    return wait_more(ST_ADV_WAIT);
}

/* ---- the external keyboard (2026-10-04, MCONF BLKBD, kbd_host.h) ---- */

/* BLKBD          pair a keyboard (put it in pairing mode first), replacing
 *                any paired before; the code it asks for is shown, to type
 *                on the keyboard and end with Enter. BREAK stops. "NOT ON
 *                THIS ROM" on an older PC-1500 ROM whose hook doesn't work.
 * BLKBD FORGET   forget the paired keyboard
 * BLKBD ?        what the keyboard is sending: "S4 R37 L10 A1010004 P01" -- the
 *                state, reports received, the last one's length and first
 *                bytes, SET_PROTOCOL's answer (handshake, mode; FF none);
 *                after a failed pairing, "F2:0C" in place of the bytes: the
 *                step (1 search, 2 connect, 3 connection, 4 pairing) and
 *                BTstack's status */
static uint8_t blkbd(void) {
    if (word("?")) { /* what's arriving from the keyboard (2026-10-05, pc_exp.h KBD_STATUS) */
        static const char hex[] = "0123456789ABCDEF";
        char text[LINE_WIDTH + 1];
        uint8_t n = 0;
        if (skip() != CR) return error(1);
        if (run(EXP_COMMAND_KBD_STATUS) != EXP_STATUS_SUCCESS) return error(40);
        uint16_t reports = (uint16_t)(W[25] << 8 | W[26]);
        char digits[6];
        uint8_t d;
        text[n++] = 'S';
        text[n++] = (char)('0' + (W[0] % 10));
        text[n++] = ' ';
        text[n++] = 'R';
        d = 0;
        do digits[d++] = (char)('0' + reports % 10); while ((reports /= 10) != 0);
        while (d) text[n++] = digits[--d];
        text[n++] = ' ';
        text[n++] = 'L';
        d = 0;
        uint8_t len = W[27];
        do digits[d++] = (char)('0' + len % 10); while ((len /= 10) != 0);
        while (d) text[n++] = digits[--d];
        text[n++] = ' ';
        if (W[0] == EXP_KBD_FAILED) { /* where it failed instead: F step:status */
            text[n++] = 'F';
            text[n++] = (char)('0' + W[33] % 10);
            text[n++] = ':';
            text[n++] = hex[W[34] >> 4];
            text[n++] = hex[W[34] & 15];
        } else {
            for (int i = 0; i < 4; i++) {
                text[n++] = hex[W[28 + i] >> 4];
                text[n++] = hex[W[28 + i] & 15];
            }
        }
        text[n++] = ' ';
        text[n++] = W[35] ? 'E' : 'P'; /* the protocol mode -- E: a BLE keyboard (2026-10-06) */
        text[n++] = hex[W[32] >> 4];
        text[n++] = hex[W[32] & 15];
        return show((const uint8_t *)text, n, ST_FINISH);
    }
    if (word("FORGET")) {
        if (skip() != CR) return error(1);
        return run(EXP_COMMAND_KBD_FORGET) == EXP_STATUS_SUCCESS ? done() : error(40);
    }
    if (skip() != CR) return error(1);
    return action(EXP_KW_ACTION_COPY_IN, 0, KBD_HOOK_TEST_ADDR, 1, ST_KBD_ROM);
}

/* The driver on, after a pairing (2026-10-06): until then only the boot
 * hook put it on, and only with MCONF BLKBD=1 at that boot -- so a keyboard
 * paired after turning BLKBD on said OK but typed nothing until a power
 * cycle. The same as the boot hook (rom.asm KBD_BOOT_COPY, KBD_ARM): if
 * ROM1's loop isn't served at KBD_LOOP, the MCU puts it in and serves the
 * ROM itself (a staged copy predates it; with BLKBD on the MCU doesn't
 * sleep anyway); then the base ROM's keyboard hook is pointed at
 * KBD_HOOK and BASWORD's flag set. */

static uint8_t kbd_arm(void) {
    W[0] = (uint8_t)(KBD_HOOK_ADDR >> 8);
    W[1] = (uint8_t)KBD_HOOK_ADDR;
    return action(EXP_KW_ACTION_COPY_OUT, 0, 0x785B, 2, ST_KBD_ARM);
}

/* BLKBD, once E2B9H is in W[0]: an older PC-1500 ROM's keyboard hook
 * doesn't work (kbd_seq.h), so there's no driver to pair a keyboard for. */
static uint8_t kbd_pair(void) {
    if (W[0] != KBD_HOOK_TEST_OK) return show_str("BLKBD: NOT ON THIS ROM", ST_FINISH);
    W[0] = MCU_CONFIG_BLKBD;
    if (run(EXP_COMMAND_CONFIG_GET) != EXP_STATUS_SUCCESS || (W[1] | W[2]) == 0)
        return show_str("BLKBD: MCONF BLKBD=1 FIRST", ST_FINISH);
    if (run(EXP_COMMAND_KBD_PAIR) != EXP_STATUS_SUCCESS) return error(40);
    return kbd_waited(0, true);
}

/* One POLL at a time, showing how pairing is going, until it's done
 * (shown until a key: the new keyboard's own, if it likes) or BREAK. */
static uint8_t kbd_waited(uint8_t brk, bool first) {
    uint8_t text[LINE_WIDTH], n;
    if (brk) {
        run(EXP_COMMAND_KBD_STOP);
        return done();
    }
    if (run(EXP_COMMAND_KBD_STATUS) != EXP_STATUS_SUCCESS) return error(40);
    switch (W[0]) {
        case EXP_KBD_CONNECTED: /* "BLKBD OK", once the driver is on (kbd_arm()) */
            n = W[8] > EXP_KBD_NAME_MAX ? EXP_KBD_NAME_MAX : W[8];
            memcpy(kw.label, "BLKBD OK: ", 10);
            memcpy(kw.label + 10, W + 9, n);
            kw.label_len = (uint8_t)(10 + n);
            return action(EXP_KW_ACTION_COPY_IN, 0, KBD_DESCRIPTOR_ADDR, 2, ST_KBD_DESC);
        case EXP_KBD_NOT_FOUND: return show_str("BLKBD: NO KEYBOARD FOUND", ST_FINISH);
        case EXP_KBD_FAILED: return show_str("BLKBD: PAIRING FAILED", ST_FINISH);
        case EXP_KBD_NONE:
        case EXP_KBD_PAIRED: return done(); /* stopped elsewhere */
        case EXP_KBD_CODE:
            memcpy(text, "TYPE ", 5);
            memcpy(text + 5, W + 2, 6);
            memcpy(text + 11, " + ENTER", 8);
            n = 19;
            break;
        case EXP_KBD_CONNECTING:
            memcpy(text, "BLKBD: CONNECTING", 17);
            n = 17;
            break;
        default:
            memcpy(text, "BLKBD: SEARCHING", 16);
            n = 16;
            break;
    }
    memset(W, ' ', LINE_WIDTH);
    memcpy(W, text, n);
    return action(EXP_KW_ACTION_POLL, (uint8_t)((first ? EXP_KW_POLL_CLEAR : 0) | EXP_KW_POLL_SHOW), 0, 0,
                  ST_KBD_WAIT);
}

/* ---- peer messaging (2026-09-29, BLE_PROTOCOL.md "Peer messaging") ----
 *
 * A message is one BLSEND's values as SDPRINT-style chunks, taken by one
 * BLRECV. The peer's MCU keeps up to 8 until then. */

static uint8_t msg_buf[EXP_BLE_MSG_MAX];
static uint16_t msg_len, msg_pos;

/* BLSEND value[,value...] -- numbers and strings, any expressions. */
static uint8_t blsend(void) {
    msg_len = 0;
    if (skip() == CR || cur() == ',') return error(1);
    return eval_at(kw.raw[kw.pos], ST_SEND_VALUE);
}

static uint8_t send_value(void) {
    uint8_t end = W[W_ACTION + EXP_KW_B_LO], n;
    result_to_chunk(); /* at W+1 */
    n = (uint8_t)(W[1] == 'N' ? 9 : 2 + W[2]);
    if (msg_len + n > EXP_BLE_MSG_MAX) return error(40); /* too long for one message */
    memcpy(msg_buf + msg_len, W + 1, n);
    msg_len = (uint16_t)(msg_len + n);
    while (cur() != CR && kw.raw[kw.pos] < end) kw.pos++;
    if (skip() == ',') {
        kw.pos++;
        if (skip() == CR || cur() == ',') return error(1);
        return eval_at(kw.raw[kw.pos], ST_SEND_VALUE);
    }
    return skip() == CR ? send_try(true) : error(1);
}

/* Sends the message; while the peer's inbox is full, tries again after
 * each POLL until BREAK. */
static uint8_t send_try(bool first) {
    W[0] = (uint8_t)(msg_len >> 8);
    W[1] = (uint8_t)msg_len;
    memcpy(W + 2, msg_buf, msg_len);
    if (run(EXP_COMMAND_BLE_MSG_SEND) == EXP_STATUS_SUCCESS) return done();
    if (W[0] != 6) return error(40); /* BLE_PROTOCOL.md's ERR BUSY is the only wait */
    return first ? wait_start("BLSEND: PEER INBOX FULL", ST_SEND_RETRY) : wait_more(ST_SEND_RETRY);
}

/* BLRECV [#t,]var[,var...] -- the oldest message's values, in order; extra
 * variables become 0 / blank, a number for a string (or the reverse) is
 * ERROR 42. Waits for a message until BREAK, or up to t seconds (#0: not
 * at all); if none comes the variables are left as they were. */
static uint8_t blrecv(void) {
    const value_t *v;
    uint16_t t = 0xFFFF, code;
    uint8_t list;
    if (skip() == '#') {
        kw.pos++;
        if (!expr(&v) || !to_uint(v, 0xFFFE, &t) || skip() != ',') return fail();
        kw.pos++;
    }
    list = kw.pos;
    if (!parse_var(&code)) return error(1); /* at least one, checked before waiting */
    kw.pos = list;
    W[0] = (uint8_t)(t >> 8);
    W[1] = (uint8_t)t;
    run(EXP_COMMAND_BLE_MSG_WAIT);
    return recv_try(true);
}

static uint8_t recv_var(void) {
    if (!parse_var(&kw.var)) return error(1);
    return action(EXP_KW_ACTION_VAR_LOOKUP, 0, kw.var, 0, ST_RECV_LOOKUP);
}

static uint8_t recv_try(bool first) {
    if (run(EXP_COMMAND_BLE_MSG_RECV) == EXP_STATUS_SUCCESS) {
        msg_len = (uint16_t)((W[0] << 8) | W[1]);
        if (msg_len > EXP_BLE_MSG_MAX) msg_len = EXP_BLE_MSG_MAX;
        memcpy(msg_buf, W + 2, msg_len);
        msg_pos = 0;
        return recv_var();
    }
    if (W[0] == 1) return done();    /* the wait's time is up */
    if (W[0] == 2) return error(40); /* no link, so nothing can come */
    return first ? wait_start("BLRECV: WAITING", ST_RECV_WAIT) : wait_more(ST_RECV_WAIT);
}

/* The next chunk into the variable just looked up (type at W[0]). */
static uint8_t recv_looked_up(void) {
    uint8_t type = W[0];
    if (msg_pos >= msg_len) {
        memset(W, 0, var_size(type));
    } else {
        uint16_t n = msg_buf[msg_pos] == 'N' ? 9 : (uint16_t)(2 + msg_buf[msg_pos + 1]);
        if (msg_pos + n > msg_len) n = (uint16_t)(msg_len - msg_pos);
        memcpy(W, msg_buf + msg_pos, n);
        msg_pos = (uint16_t)(msg_pos + n);
        if (!chunk_to_storage(type)) return error(42);
    }
    return action(EXP_KW_ACTION_VAR_STORE, 0, 0, 0, ST_RECV_VAR);
}

static uint8_t recv_stored(void) {
    if (skip() == CR) return done();
    if (cur() != ',') return error(1);
    kw.pos++;
    return recv_var();
}

/* Functions (kw_function() below; rom.asm's FN_CALL). Each leaves its
 * value at W as the arithmetic register's 8 bytes, or returns 0 after
 * setting *error to the BASIC error number. */

/* BLSTAT -- the link, on WFSTAT's scale (2026-10-18): 0 off, 1 advertising
 * (BLADV), 2 linked. A connect (BLCON, BLSCAN's pick) runs inside its
 * keyword, so no program sees one under way. */
static uint8_t blstat_value(uint8_t *error) {
    uint8_t s;
    if (run(EXP_COMMAND_BLE_STATUS) != EXP_STATUS_SUCCESS) return (uint8_t)(*error = 40, 0);
    s = W[0] & EXP_BLE_STATUS_LINKED ? 2 : (W[0] & EXP_BLE_STATUS_ADVERTISING ? 1 : 0);
    int_to_decimal(s, W);
    return 1;
}

/* BLMSGS -- messages waiting (0-8), or -1 with no link and none waiting
 * (BLSTAT's value until 2026-10-18). */
static uint8_t blmsgs_value(uint8_t *error) {
    int16_t s;
    if (run(EXP_COMMAND_BLE_MSG_COUNT) != EXP_STATUS_SUCCESS) return (uint8_t)(*error = 40, 0);
    s = W[0] ? (int16_t)W[0] : (W[1] ? 0 : -1);
    int_to_decimal(s, W);
    return 1;
}

/* SDEOF(n) (2026-09-30) -- 1 once channel n has no value left for SDINPUT#
 * to read (it would get 0 / blank), else 0; so a program can stop a read
 * loop at the end of the file. A channel that isn't 1-16 is ERROR 1, one
 * that isn't open ERROR 40, as SDINPUT#. The argument arrives evaluated,
 * as the arithmetic register's 8 bytes at W. */
static uint8_t sdeof_value(uint8_t *error) {
    value_t v;
    uint16_t n;
    memset(&v, 0, sizeof v);
    memcpy(v.reg, W, 8);
    if (!to_uint(&v, EXP_MAX_SD_CHANNELS, &n) || n == 0) return (uint8_t)(*error = 1, 0);
    W[0] = (uint8_t)n;
    if (run(EXP_COMMAND_SD_CHANNEL_EOF) != EXP_STATUS_SUCCESS) return (uint8_t)(*error = 40, 0);
    int_to_decimal(W[0] ? 1 : 0, W);
    return 1;
}

/* SDLOF(n) -- channel n's file size in bytes; SDPOS(n) -- its SDREAD/
 * SDWRITE byte position (2026-10-29). Errors as SDEOF's. */
static uint8_t sdlof_sdpos_value(uint8_t command, uint8_t *error) {
    value_t v;
    uint16_t n;
    memset(&v, 0, sizeof v);
    memcpy(v.reg, W, 8);
    if (!to_uint(&v, EXP_MAX_SD_CHANNELS, &n) || n == 0) return (uint8_t)(*error = 1, 0);
    W[0] = (uint8_t)n;
    if (run(EXP_COMMAND_SD_CHANNEL_INFO) != EXP_STATUS_SUCCESS) return (uint8_t)(*error = 40, 0);
    const uint8_t *p = W + (command == EXP_COMMAND_FN_SDLOF ? 4 : 0);
    magnitude_to_decimal(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3], false, W);
    return 1;
}

/* BLPRINT [value[{;|,}value...][;|,]] -- to the peer's text window, like
 * PRINT: ';' runs values together, ',' moves to the next 13-column zone,
 * and a trailing separator leaves the line open. */
static uint8_t blprint(void) {
    bl_len = 0;
    bl_failed = false;
    if (skip() == CR) {
        bl_putc(CR);
        return bl_finish();
    }
    return eval_at(kw.raw[kw.pos], ST_BL_PRINT_VALUE);
}

/* BLCLS -- clears the peer's screen pane (2026-10-18): a DISPLAY CLEAR
 * record (BLE_PROTOCOL.md). */
static uint8_t blcls(void) {
    if (skip() != CR) return error(1);
    return run(EXP_COMMAND_BLE_DISPLAY_CLEAR) == EXP_STATUS_SUCCESS ? done() : error(40);
}

/* BLCLC -- clears the peer's console: FF in the text (BLE_PROTOCOL.md). */
static uint8_t blclc(void) {
    if (skip() != CR) return error(1);
    bl_len = 0;
    bl_failed = false;
    bl_putc(FF);
    return bl_finish();
}

static uint8_t bl_print_value(void) {
    uint8_t end = W[W_ACTION + EXP_KW_B_LO];
    char text[VALUE_TEXT_MAX + 1];
    if (W[4] == AR_STRING) {
        uint8_t len = W[7] > VALUE_TEXT_MAX ? VALUE_TEXT_MAX : W[7];
        for (uint8_t i = 0; i < len; i++)
            if (W[8 + i] == 0) len = i;
        memcpy(text, W + 8, len);
        text[len] = 0;
    } else {
        format_number(W, text);
    }
    bl_puts(text);
    while (cur() != CR && kw.raw[kw.pos] < end) kw.pos++;
    switch (skip()) {
        case ',':
            do bl_putc(' ');
            while (bl_col % BL_ZONE != 0);
            /* fall through */
        case ';':
            kw.pos++;
            if (skip() == CR) return bl_finish();
            return eval_at(kw.raw[kw.pos], ST_BL_PRINT_VALUE);
        case CR:
            bl_putc(CR);
            return bl_finish();
        default: return error(1);
    }
}

/* BLLIST [from[,to]] -- the BASIC program (or the lines from..to) as text,
 * "<line> <statement>" per line. Spacing is pc1500emu's own listing rule
 * (src/basic/basic_text.cpp), so the two agree: one space around each
 * keyword unless it would sit next to ( ) , ; : or a quote. (The ROM's own
 * LIST only draws the LCD.) */
static const struct {
    uint16_t code;
    const char *text;
} kModuleTokens[] = {
    {0xE180,"SDMV"}, {0xE185,"SDLS"}, {0xE186,"SDSAVE"}, {0xE187,"SDLOAD"}, {0xE188,"SDRM"},
    {0xE189,"SDFMT"}, {0xE18A,"SDDF"}, {0xE18B,"SDCP"}, {0xE18C,"SDCD"}, {0xE18D,"SDMKDIR"},
    {0xE18E,"SDRMDIR"}, {0xE18F,"SDPWD"}, {0xE190,"SDOPEN"}, {0xE191,"SDCLOSE"}, {0xE192,"SDINPUT"},
    {0xE193,"SDPRINT"}, {0xE194,"SDSKIP"}, {0xE1D4,"SDREAD"}, {0xE1D5,"SDWRITE"}, {0xE181,"ROMVER"}, {0xE195,"ECVER"}, {0xE196,"ROMRPLC"}, {0xE197,"STAGE"}, {0xE198,"MLOG"},
    {0xE199,"MLOGMSG"}, {0xE19A,"MCONF"}, {0xE19B,"FNCLR"}, {0xE19C,"FNSAVE"}, {0xE19D,"FNLOAD"},
    {0xE19E,"STSAVE"}, {0xE19F,"STLOAD"}, {0xE1A0,"BLSCAN"}, {0xE1A1,"BLCON"}, {0xE1A2,"BLDISC"},
    {0xE1A3,"BLPRINT"}, {0xE1A4,"BLLIST"}, {0xE1A5,"BLSAVE"}, {0xE1A6,"BLLOAD"}, {0xE1A7,"BLCLS"}, {0xE182,"BLCLC"}, {0xE183,"ECINIT"}, {0xE1E2,"ECUPDATE"}, {0xE184,"WFCONFIG"},
    {0xE1A8,"BLADV"}, {0xE1A9,"BLPUT"}, {0xE1AA,"BLGET"}, {0xE1AB,"BLSEND"}, {0xE1AC,"BLRECV"},
    {0xE1AD,"BLPAIR"}, {0xE1AE,"BLUNPAIR"}, {0xE1AF,"BLKBD"}, {0xE152,"BLSTAT"}, {0xE155,"BLMSGS"}, {0xE153,"BLKEY$"}, {0xE170,"SDEOF"}, {0xE171,"SDLOF"}, {0xE172,"SDPOS"},
    {0xE1B0,"WFSCAN"}, {0xE1B1,"WFCON"}, {0xE1B2,"WFDISC"}, {0xE1B3,"WFFORGET"}, {0xE154,"WFSTAT"},
    {0xE1D0,"SSH"}, {0xE1D1,"SSHKEY"}, {0xE1D2,"SSHFORGET"}, {0xE1D3,"WFPING"},
    {0xE1D6,"FLSET"}, {0xE1D7,"FLGET"}, {0xE1D8,"FLRM"}, {0xE1D9,"FLLS"}, {0xE1DA,"FLDF"},
    {0xE1DB,"BANK"}, {0xE1DC,"BANKSUB"}, {0xE1DD,"BANKRTN"}, {0xE1DE,"HISTCLR"}, {0xE1DF,"HELP"},
    {0xE1C7,"BLLS"}, {0xE1C8,"BLCD"}, {0xE1C9,"BLPWD"}, {0xE1CA,"BLMKDIR"}, {0xE1CB,"BLRMDIR"},
    {0xE1CC,"BLRM"}, {0xE1CD,"BLCP"}, {0xE1CE,"BLMV"}, {0xE1CF,"BLPRTC"}, {0xE1E0,"BLPRTP"}, {0xE1E1,"BLCLP"},
    {0xE1E3,"GPOUT"}, {0xE1E4,"GPPULL"}, {0xE1E5,"GPPWM"}, {0xE1E6,"GPLS"}, {0xE173,"GPIN"}, {0xE174,"GPADC"},
    {0xE1C0,"CSIZE"}, {0xE1C1,"GRAPH"}, {0xE1C2,"GLCURSOR"}, {0xE1C3,"LCURSOR"}, {0xE1C4,"SORGN"},
    {0xE1C5,"ROTATE"}, {0xE1C6,"TEXT"},
};

static const char *token_text(uint16_t code) {
    for (size_t i = 0; i < sizeof kBasicTokens / sizeof kBasicTokens[0]; i++)
        if (kBasicTokens[i].code == code) return kBasicTokens[i].text;
    for (size_t i = 0; i < sizeof kModuleTokens / sizeof kModuleTokens[0]; i++)
        if (kModuleTokens[i].code == code) return kModuleTokens[i].text;
    return NULL;
}

const char *kw_module_token_name(uint16_t code) {
    for (size_t i = 0; i < sizeof kModuleTokens / sizeof kModuleTokens[0]; i++)
        if (kModuleTokens[i].code == code) return kModuleTokens[i].text;
    return NULL;
}

static bool no_space_char(uint8_t c) { return c == '(' || c == ')' || c == ',' || c == ';' || c == ':' || c == '"'; }

/* A program line's statements as text, in list_text (BLLIST's and LLIST's). */
#define LIST_TEXT_MAX 1024 /* a 255-byte line of tokens, expanded */
static char list_text[LIST_TEXT_MAX];
static uint16_t list_len;

static void list_putc(uint8_t c) {
    if (list_len < LIST_TEXT_MAX) list_text[list_len++] = (char)c;
}

static void list_puts(const char *text) {
    while (*text) list_putc((uint8_t)*text++);
}

/* `content` is the line's bytes before the closing CR. */
static void list_line_text(const uint8_t *content, uint8_t len) {
    static const char kHex[] = "0123456789ABCDEF";
    char text[2];
    bool quoted = false, pending = false;
    uint8_t last = ' ';
    list_len = 0;
    for (uint8_t i = 0; i < len;) {
        uint8_t c = content[i];
        const char *unit;
        char hex[7];
        bool keyword = false, space;
        if (quoted) {
            list_putc(c);
            if (c == '"') quoted = false;
            last = c;
            i++;
            continue;
        }
        if (c == '"') {
            if (pending) list_putc(' ');
            list_putc(c);
            quoted = true;
            pending = false;
            last = c;
            i++;
            continue;
        }
        if (c < 0x80) {
            text[0] = (char)c;
            text[1] = 0;
            unit = text;
            i++;
        } else {
            uint16_t code;
            if (i + 1 >= len) break;
            code = (uint16_t)((c << 8) | content[i + 1]);
            unit = token_text(code);
            if (!unit) {
                hex[0] = '[';
                for (uint8_t d = 0; d < 4; d++) hex[1 + d] = kHex[(code >> (12 - 4 * d)) & 0x0F];
                hex[5] = ']';
                hex[6] = 0;
                unit = hex;
            }
            keyword = true;
            i += 2;
        }
        space = pending && !no_space_char((uint8_t)unit[0]);
        if (keyword && last != ' ' && !no_space_char(last)) space = true;
        if (space) list_putc(' ');
        list_puts(unit);
        last = (uint8_t)unit[strlen(unit) - 1];
        pending = keyword;
    }
}

/* BLLIST's line: "<number> <statements>". */
static void bl_list_line(uint16_t number, const uint8_t *content, uint8_t len) {
    char text[12];
    format_uint(number, text);
    bl_puts(text);
    bl_putc(' ');
    list_line_text(content, len);
    for (uint16_t i = 0; i < list_len; i++) bl_putc((uint8_t)list_text[i]);
    bl_putc(CR);
}

static void llist_line(uint16_t number, const uint8_t *content, uint8_t len);
static uint8_t plot_finish(void);

/* The end of a listing: BLLIST's text sent, or LLIST's drawing -- or
 * LLIST's ERROR 11 for a label no line has (p.119). */
static uint8_t list_finish(void) {
    if (kw.id != KW_LLIST) return bl_finish();
    return kw.label_wanted ? error(11) : plot_finish();
}

/* BREAK in a listing: what's out so far finished properly (BLLIST's last
 * text sent, LLIST's pen lifted), back to BASIC. */
static uint8_t list_stopped(void) { return kw.id == KW_LLIST ? plot_finish() : bl_finish(); }

/* LLIST "label": does this line start with it? */
static bool line_has_label(const uint8_t *content, uint8_t len) {
    return len >= kw.label_len + 2 && content[0] == '"' && memcmp(content + 1, kw.label, kw.label_len) == 0 &&
           content[kw.label_len + 1] == '"';
}

static uint8_t bllist(void) {
    const value_t *v;
    kw.start = 0;
    kw.end = 0xFFFF;
    if (skip() != CR) {
        if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.start)) return fail();
        if (skip() == ',') {
            kw.pos++;
            if (!expr(&v) || !to_uint(v, 0xFFFF, &kw.end)) return fail();
        }
        if (skip() != CR) return fail();
    }
    return copy_in(BASIC_START_PTR, 4, ST_BL_LIST_PTRS);
}

/* The next piece of the program: from kw.call up to its last byte, kw.var. */
static uint8_t bl_list_read(void) {
    uint32_t left;
    if (kw.call > kw.var) return list_finish();
    left =(uint32_t)kw.var - kw.call + 1;
    kw.list_len = left > EXP_MAX_TRANSFER_LEN ? EXP_MAX_TRANSFER_LEN : (uint16_t)left;
    return copy_in(kw.call, kw.list_len, ST_BL_LIST_CHUNK);
}

static uint8_t bl_list_ptrs(void) {
    kw.call = (uint16_t)((W[0] << 8) | W[1]);
    kw.var = (uint16_t)((W[2] << 8) | W[3]);
    bl_len = 0;
    bl_failed = false;
    return bl_list_read();
}

/* Whole lines from this piece, from `p` on; one cut off at its end is read
 * again from its start next time. A line is [number hi][lo][size][size
 * bytes ending in CR]; FF follows the last one (TRM sec.5-3-5).
 *
 * BREAK (2026-10-07): checked with a POLL (one timer wake) after each line
 * LLIST draws, and after each line during which BLLIST sent a TEXT frame;
 * the listing then carries on from the next line here, or stops. */
static uint8_t bl_list_lines(uint16_t p) {
    uint16_t len = kw.list_len;
    while (p < len && bl_chunk[p] != 0xFF) {
        uint16_t number;
        uint8_t size;
        if (p + 3 > len || p + 3 + bl_chunk[p + 2] > len) break;
        number = (uint16_t)((bl_chunk[p] << 8) | bl_chunk[p + 1]);
        size = bl_chunk[p + 2];
        if (kw.label_wanted && kw.id == KW_LLIST) {
            if (size == 0 || !line_has_label(bl_chunk + p + 3, (uint8_t)(size - 1))) {
                p = (uint16_t)(p + 3 + size);
                continue;
            }
            kw.label_wanted = false;
            kw.start = number;
            if (!kw.label_open) kw.end = number;
        }
        if (number > kw.end) return list_finish();
        if (number >= kw.start && size > 0) {
            uint16_t frames = bl_frames;
            if (kw.id == KW_LLIST) llist_line(number, bl_chunk + p + 3, (uint8_t)(size - 1));
            else bl_list_line(number, bl_chunk + p + 3, (uint8_t)(size - 1));
            if (bl_failed) return error(40);
            if (kw.id == KW_LLIST || bl_frames != frames) {
                /* not POLL_CLEAR, as a wait's first POLL: the first check comes a
                 * frame in, and a BREAK pressed before it must count */
                kw.list_pos = (uint16_t)(p + 3 + size);
                return action(EXP_KW_ACTION_POLL, 0, 0, 0, ST_LIST_LINE_DONE);
            }
        }
        p = (uint16_t)(p + 3 + size);
    }
    if (p < len && bl_chunk[p] == 0xFF) return list_finish();
    if (p == 0) return list_finish(); /* a line that can't be whole: malformed, stop */
    kw.call = (uint16_t)(kw.call + p);
    return bl_list_read();
}

static uint8_t bl_list_chunk(void) {
    memcpy(bl_chunk, W, kw.list_len);
    return bl_list_lines(0);
}

/* ---- Wi-Fi (2026-10-06, wifi_link.h) ----
 *
 * WFSCAN             scan, pick a network from the listing with C
 * WFCON              the strongest remembered network in range
 * WFCON ssid$[,pw$]  that network (any case; a hidden one too), with the
 *                    password given, else the remembered one
 * WFDISC             leave the network, the radio's Wi-Fi off
 * WFFORGET [ssid$]   forget one remembered network, or all after a Y/N
 * WFSTAT             a function: 0 off, 1 connecting (or lost), 2 connected
 *
 * A secured network with no password given or remembered asks for one,
 * shown as '*'s: the left arrow deletes the last character, CL all of
 * them, ENTER connects, BREAK (or ENTER with none) gives up. A network
 * that connects is remembered, with its password. */

static struct {
    bool by_index;      /* picked from WFSCAN's listing, else by name */
    uint8_t index;
    uint8_t ssid_len;   /* 0 = the strongest remembered network */
    uint8_t ssid[EXP_WIFI_SSID_MAX];
    bool pw_given;
    uint8_t pw_len;
    uint8_t pw[EXP_WIFI_PW_MAX];
} wf;

#define WF_KEY_LEFT 0x08 /* the left arrow (ROM1's FE00H table) */
#define WF_KEY_CL 0x18
#define WF_KEY_ENTER 0x0D

static uint8_t wfscan(void) {
    if (skip() != CR) return fail();
    return show_line("WIFI: SCANNING...", ST_WF_SCANNING);
}

static uint8_t wf_scanned(uint8_t brk) {
    if (brk) return done();
    if (run(EXP_COMMAND_WIFI_SCAN) != EXP_STATUS_SUCCESS) return show_str("WIFI: NO RADIO", ST_LINK_ERROR);
    if (W[0] == 0 && W[1] == 0) return show_str("WIFI: NO NETWORKS FOUND", ST_FINISH);
    return browse(EXP_KW_BROWSE_PICK_C, ST_WF_PICK);
}

static uint8_t wf_picked(uint8_t index) {
    memset(&wf, 0, sizeof wf);
    wf.by_index = true;
    wf.index = index;
    return show_line("WIFI: CONNECTING...", ST_WF_CONNECTING);
}

static uint8_t wfcon(void) {
    const value_t *v;
    memset(&wf, 0, sizeof wf);
    if (skip() != CR) {
        if (!expr(&v) || !is_string(v)) return fail();
        if (v->len == 0 || v->len > EXP_WIFI_SSID_MAX) return error(1);
        wf.ssid_len = v->len;
        memcpy(wf.ssid, v->text, v->len);
        if (skip() == ',') {
            kw.pos++;
            if (!expr(&v) || !is_string(v)) return fail();
            if (v->len > EXP_WIFI_PW_MAX) return error(1);
            wf.pw_given = true;
            wf.pw_len = v->len;
            memcpy(wf.pw, v->text, v->len);
        }
        if (skip() != CR) return fail();
    }
    return show_line("WIFI: CONNECTING...", ST_WF_CONNECTING);
}

/* The prompt, a '*' for each character typed (16 at most), and wait for a
 * key. */
static uint8_t wf_password_prompt(void) {
    uint8_t text[LINE_WIDTH];
    uint8_t n = wf.pw_len > LINE_WIDTH - 10 ? LINE_WIDTH - 10 : wf.pw_len;
    memcpy(text, "PASSWORD: ", 10);
    memset(text + 10, '*', n);
    return show(text, (uint8_t)(10 + n), ST_WF_PASSWORD);
}

static uint8_t wf_password_key(uint8_t key) {
    if (key == 0 || (key == WF_KEY_ENTER && wf.pw_len == 0)) { /* BREAK, or nothing typed */
        memset(wf.pw, 0, sizeof wf.pw);
        return done();
    }
    if (key == WF_KEY_ENTER) {
        wf.pw_given = true;
        return show_line("WIFI: CONNECTING...", ST_WF_CONNECTING);
    }
    if (key == WF_KEY_LEFT && wf.pw_len > 0) wf.pw_len--;
    else if (key == WF_KEY_CL) wf.pw_len = 0;
    else if (key >= 0x20 && key <= 0x7E && wf.pw_len < EXP_WIFI_PW_MAX) wf.pw[wf.pw_len++] = key;
    return wf_password_prompt();
}

static uint8_t wf_connect(void) {
    uint8_t status, len, text[LINE_WIDTH], *pw;
    if (wf.by_index) {
        W[0] = wf.index;
        pw = W + 1;
    } else {
        W[0] = wf.ssid_len;
        memcpy(W + 1, wf.ssid, wf.ssid_len);
        pw = W + 1 + EXP_WIFI_SSID_MAX;
    }
    pw[0] = wf.pw_given ? wf.pw_len : EXP_WIFI_PW_NONE;
    memcpy(pw + 1, wf.pw, wf.pw_len);
    status = run(wf.by_index ? EXP_COMMAND_WIFI_CONNECT : EXP_COMMAND_WIFI_CONNECT_NAME);
    len = W[0] > LINE_WIDTH - 11 ? LINE_WIDTH - 11 : W[0]; /* the IP address, or the error */
    memcpy(text, "CONNECTED: ", 11);
    memcpy(text + 11, W + 1, len);
    memset(pw + 1, 0, wf.pw_len); /* the password isn't left in the window, */
    memset(wf.pw, 0, sizeof wf.pw); /* or here */
    if (status == EXP_STATUS_SUCCESS) return connected(text, (uint8_t)(11 + len), EXP_TIME_SOURCE_WIFI);
    switch (len) {
        case EXP_WIFI_ERR_NEED_PASSWORD:
            wf.pw_len = 0;
            return wf_password_prompt();
        case EXP_WIFI_ERR_BAD_PASSWORD: return show_str("WIFI: WRONG PASSWORD", ST_LINK_ERROR);
        case EXP_WIFI_ERR_NOT_FOUND: return show_str("WIFI: NETWORK NOT FOUND", ST_LINK_ERROR);
        case EXP_WIFI_ERR_NONE_KNOWN: return show_str("WIFI: NO KNOWN NETWORK", ST_LINK_ERROR);
        case EXP_WIFI_ERR_WEP: return show_str("WIFI: WEP NOT SUPPORTED", ST_LINK_ERROR);
        default: return show_str("WIFI: CONNECT FAILED", ST_LINK_ERROR);
    }
}

static uint8_t wfforget(void) {
    const value_t *v;
    if (skip() == CR) return show_str("FORGET ALL NETWORKS Y/N", ST_WF_FORGET_ALL);
    if (!expr(&v) || !is_string(v) || v->len == 0 || skip() != CR) return fail();
    W[0] = v->len > EXP_WIFI_SSID_MAX ? EXP_WIFI_SSID_MAX : v->len;
    memcpy(W + 1, v->text, W[0]);
    if (run(EXP_COMMAND_WIFI_FORGET) != EXP_STATUS_SUCCESS || W[0] == 0) return error(40);
    return done();
}

/* ---- SSH (2026-10-07, ssh_session.h) ----
 *
 * SSH "user@host[:port]"[,pw$]  a shell on that host (on Wi-Fi: WFCON first)
 * SSHKEY                        the dongle's public key to SSHKEY.PUB, for the
 *                               host's ~/.ssh/authorized_keys
 * SSHFORGET [host$]             forget a host's key, or all of them after a Y/N
 *
 * A host never seen shows the start of its key's fingerprint for a Y/N, and
 * is remembered; one whose key has changed is refused (SSHFORGET it if that's
 * expected). The dongle's key is tried first, then the password given, else
 * one is asked for, as WFCON's. In the shell, the keys are ssh_keys.h's;
 * BREAK is Ctrl-C, DEF+CL ends the session. */

static struct {
    uint8_t user_len, user[EXP_SSH_USER_MAX];
    uint8_t host_len, host[EXP_SSH_HOST_MAX];
    uint16_t port;
    bool pw_given;
    uint8_t pw_len, pw[EXP_SSH_PW_MAX];
} sh;

static void ssh_wipe_password(void) {
    memset(sh.pw, 0, sizeof sh.pw);
    sh.pw_len = 0;
}

static uint8_t sshcon(void) {
    const value_t *v;
    uint8_t i, at;
    memset(&sh, 0, sizeof sh);
    if (!expr(&v) || !is_string(v)) return fail();
    for (at = 0; at < v->len && v->text[at] != '@'; at++) {}
    if (at == 0 || at >= v->len - 1 || at > EXP_SSH_USER_MAX) return error(1);
    sh.user_len = at;
    memcpy(sh.user, v->text, at);
    sh.port = 22;
    for (i = at + 1; i < v->len && v->text[i] != ':'; i++) {}
    if (i == at + 1 || i - at - 1 > EXP_SSH_HOST_MAX) return error(1);
    sh.host_len = (uint8_t)(i - at - 1);
    memcpy(sh.host, v->text + at + 1, sh.host_len);
    if (i < v->len) { /* :port */
        uint32_t port = 0;
        if (++i == v->len) return error(1);
        for (; i < v->len; i++) {
            if (v->text[i] < '0' || v->text[i] > '9' || (port = port * 10 + (v->text[i] - '0')) > 65535) return error(1);
        }
        if (port == 0) return error(1);
        sh.port = (uint16_t)port;
    }
    if (skip() == ',') {
        kw.pos++;
        if (!expr(&v) || !is_string(v)) return fail();
        if (v->len > EXP_SSH_PW_MAX) return error(1);
        sh.pw_given = true;
        sh.pw_len = v->len;
        memcpy(sh.pw, v->text, v->len);
    }
    if (skip() != CR) return fail();
    return show_line("SSH: CONNECTING...", ST_SSH_OPENING);
}

static uint8_t ssh_open(void) {
    uint8_t *p = W, status;
    p[0] = sh.user_len;
    memcpy(p + 1, sh.user, sh.user_len);
    p += 1 + EXP_SSH_USER_MAX;
    p[0] = sh.host_len;
    memcpy(p + 1, sh.host, sh.host_len);
    p += 1 + EXP_SSH_HOST_MAX;
    p[0] = (uint8_t)(sh.port >> 8);
    p[1] = (uint8_t)sh.port;
    p[2] = sh.pw_given ? sh.pw_len : EXP_SSH_PW_NONE;
    memcpy(p + 3, sh.pw, sh.pw_len);
    status = run(EXP_COMMAND_SSH_OPEN);
    memset(p + 3, 0, sh.pw_len);
    ssh_wipe_password();
    if (status != EXP_STATUS_SUCCESS) return ssh_closed(W[0]);
    return ssh_step(true);
}

/* The session as far as it's got: on to what it needs next. */
static uint8_t ssh_step(bool first) {
    uint8_t text[LINE_WIDTH];
    if (run(EXP_COMMAND_SSH_STEP) != EXP_STATUS_SUCCESS) return ssh_closed(EXP_SSH_ERR_LOST);
    switch (W[0]) {
        case EXP_SSH_ST_HOSTKEY_NEW: /* "NEW HOST Qt4Xt6z+1ZqRG Y/N": the fingerprint after "SHA256:" */
            memcpy(text, "NEW HOST ", 9);
            memcpy(text + 9, W + 2 + 7, LINE_WIDTH - 9 - 4);
            memcpy(text + LINE_WIDTH - 4, " Y/N", 4);
            return show(text, LINE_WIDTH, ST_SSH_HOSTKEY);
        case EXP_SSH_ST_PASSWORD:
            ssh_wipe_password();
            return ssh_password_key(0xFF); /* the prompt, nothing typed */
        case EXP_SSH_ST_OPEN:
            if (run(EXP_COMMAND_SSH_TERM) != EXP_STATUS_SUCCESS) {
                run(EXP_COMMAND_SSH_CLOSE);
                return error(40);
            }
            return action(EXP_KW_ACTION_TERM, 0, 0, 0, ST_SSH_TERM);
        case EXP_SSH_ST_CLOSED: return ssh_closed(W[1]);
        default: return first ? wait_start("SSH: CONNECTING...", ST_SSH_WAIT) : wait_more(ST_SSH_WAIT);
    }
}

static uint8_t ssh_hostkey_key(uint8_t key) {
    W[0] = key == KEY_Y ? 1 : 0;
    run(EXP_COMMAND_SSH_ANSWER);
    if (key != KEY_Y) {
        run(EXP_COMMAND_SSH_CLOSE);
        return done();
    }
    return ssh_step(true);
}

/* The password prompt's key, as WFCON's (0xFF: show the prompt only). */
static uint8_t ssh_password_key(uint8_t key) {
    uint8_t text[LINE_WIDTH], n;
    if (key == 0 || (key == WF_KEY_ENTER && sh.pw_len == 0)) { /* BREAK, or nothing typed */
        ssh_wipe_password();
        run(EXP_COMMAND_SSH_CLOSE);
        return done();
    }
    if (key == WF_KEY_ENTER) {
        uint8_t status;
        W[0] = sh.pw_len;
        memcpy(W + 1, sh.pw, sh.pw_len);
        status = run(EXP_COMMAND_SSH_PASSWORD);
        memset(W + 1, 0, sh.pw_len);
        ssh_wipe_password();
        if (status != EXP_STATUS_SUCCESS) return ssh_closed(EXP_SSH_ERR_LOST);
        return ssh_step(true);
    }
    if (key == WF_KEY_LEFT && sh.pw_len > 0) sh.pw_len--;
    else if (key == WF_KEY_CL) sh.pw_len = 0;
    else if (key >= 0x20 && key <= 0x7E && sh.pw_len < EXP_SSH_PW_MAX) sh.pw[sh.pw_len++] = key;
    n = sh.pw_len > LINE_WIDTH - 10 ? LINE_WIDTH - 10 : sh.pw_len;
    memcpy(text, "PASSWORD: ", 10);
    memset(text + 10, '*', n);
    return show(text, (uint8_t)(10 + n), ST_SSH_PASSWORD);
}

/* The session's end: back to BASIC if the shell exited (or the user
 * refused the host), else why, then ERROR 40. */
static uint8_t ssh_closed(uint8_t err) {
    switch (err) {
        case EXP_SSH_ERR_NONE:
        case EXP_SSH_ERR_REJECTED: return done();
        case EXP_SSH_ERR_NO_WIFI: return show_str("SSH: NO WI-FI - WFCON", ST_LINK_ERROR);
        case EXP_SSH_ERR_NOT_FOUND: return show_str("SSH: HOST NOT FOUND", ST_LINK_ERROR);
        case EXP_SSH_ERR_REFUSED: return show_str("SSH: NO CONNECTION", ST_LINK_ERROR);
        case EXP_SSH_ERR_LOST: return show_str("SSH: CONNECTION LOST", ST_LINK_ERROR);
        case EXP_SSH_ERR_HOSTKEY: return show_str("SSH: HOST KEY CHANGED", ST_LINK_ERROR);
        case EXP_SSH_ERR_AUTH: return show_str("SSH: LOGIN FAILED", ST_LINK_ERROR);
        case EXP_SSH_ERR_CHANNEL: return show_str("SSH: NO SHELL", ST_LINK_ERROR);
        default: return show_str("SSH: PROTOCOL ERROR", ST_LINK_ERROR);
    }
}

/* "SSHKEY.PUB AAC3NzaC1lZDI1": the file written, and the start of the
 * key's fingerprint (after "SHA256:"), to check against the host's. */
static uint8_t sshkey(void) {
    uint8_t text[LINE_WIDTH];
    if (skip() != CR) return fail();
    if (run(EXP_COMMAND_SSH_KEY) != EXP_STATUS_SUCCESS) return show_str("SSHKEY: CARD ERROR", ST_LINK_ERROR);
    memcpy(text, "SSHKEY.PUB ", 11);
    memcpy(text + 11, W + 1 + 7, LINE_WIDTH - 11);
    return show(text, LINE_WIDTH, ST_FINISH);
}

static uint8_t sshforget(void) {
    const value_t *v;
    if (skip() == CR) return show_str("FORGET ALL HOSTS Y/N", ST_SSH_FORGET_ALL);
    if (!expr(&v) || !is_string(v) || v->len == 0 || skip() != CR) return fail();
    W[0] = v->len > EXP_SSH_HOST_MAX ? EXP_SSH_HOST_MAX : v->len;
    memcpy(W + 1, v->text, W[0]);
    if (run(EXP_COMMAND_SSH_FORGET) != EXP_STATUS_SUCCESS || W[0] == 0) return error(40);
    return done();
}

/* ---- WFPING (2026-10-07, net_ping.h) ----
 *
 * WFPING host$   four echo requests a second apart, each round's result
 *                shown as it comes ("1: 3 MS TTL 64", "2: TIMED OUT"), then
 *                the replies and their min/avg/max time. No reply at all is
 *                ERROR 40 after it. BREAK stops it between rounds. */

#define PING_ROUNDS 4

static struct {
    uint8_t host_len, host[EXP_SSH_HOST_MAX];
    uint8_t round, replies;
    uint16_t min, max;
    uint32_t total;
} pg;

static uint8_t wfping(void) {
    const value_t *v;
    memset(&pg, 0, sizeof pg);
    if (!expr(&v) || !is_string(v) || skip() != CR) return fail();
    if (v->len == 0 || v->len > EXP_SSH_HOST_MAX) return error(1);
    pg.host_len = v->len;
    memcpy(pg.host, v->text, v->len);
    return show_line("PING...", ST_PING_START);
}

static uint8_t ping_start(void) {
    uint8_t text[LINE_WIDTH], n;
    W[0] = pg.host_len;
    memcpy(W + 1, pg.host, pg.host_len);
    if (run(EXP_COMMAND_PING_START) != EXP_STATUS_SUCCESS) return ssh_closed(W[0]); /* SSH's messages */
    n = W[0] > LINE_WIDTH - 5 ? LINE_WIDTH - 5 : W[0];
    memcpy(text, "PING ", 5);
    memcpy(text + 5, W + 1, n);
    memset(W, ' ', LINE_WIDTH);
    memcpy(W, text, 5 + n);
    return action(EXP_KW_ACTION_POLL, EXP_KW_POLL_CLEAR | EXP_KW_POLL_SHOW, 0, 0, ST_PING_ROUND);
}

/* The next round, and its result on the line. */
static uint8_t ping_round(uint8_t brk) {
    char text[LINE_WIDTH + 1];
    int n;
    if (brk) return ping_summary();
    W[0] = (uint8_t)(pg.round + 1);
    if (run(EXP_COMMAND_PING_ROUND) != EXP_STATUS_SUCCESS) return show_str("PING: SEND FAILED", ST_LINK_ERROR);
    pg.round++;
    if (W[0]) {
        uint16_t ms = (uint16_t)(W[1] << 8 | W[2]);
        if (pg.replies == 0 || ms < pg.min) pg.min = ms;
        if (ms > pg.max) pg.max = ms;
        pg.total += ms;
        pg.replies++;
        n = snprintf(text, sizeof text, "%u: %u MS TTL %u", pg.round, ms, W[3]);
    } else {
        n = snprintf(text, sizeof text, "%u: TIMED OUT", pg.round);
    }
    memset(W, ' ', LINE_WIDTH);
    memcpy(W, text, (size_t)n);
    return action(EXP_KW_ACTION_POLL, EXP_KW_POLL_SHOW, 0, 0, pg.round < PING_ROUNDS ? ST_PING_ROUND : ST_PING_SUMMARY);
}

/* "4/4 REPLIES 3/4/6 MS": min/avg/max; until a key. */
static uint8_t ping_summary(void) {
    char text[LINE_WIDTH + 1];
    int n;
    if (pg.replies == 0) return show_str("PING: NO REPLIES", ST_LINK_ERROR);
    n = snprintf(text, sizeof text, "%u/%u REPLIES %u/%u/%u MS", pg.replies, pg.round, pg.min,
                 (unsigned)(pg.total / pg.replies), pg.max);
    return show((const uint8_t *)text, (uint8_t)(n > LINE_WIDTH ? LINE_WIDTH : n), ST_FINISH);
}

/* WFSTAT -- EXP_WIFI_STATE_*: 0 off, 1 connecting (or lost), 2 connected. */
static uint8_t wfstat_value(uint8_t *error) {
#ifdef PC1500_NO_WIFI
    (void)error;
    int_to_decimal(0, W); /* the internal card: no Wi-Fi, so always off (2026-10-09) */
    return 1;
#endif
    if (run(EXP_COMMAND_WIFI_STATUS) != EXP_STATUS_SUCCESS) return (uint8_t)(*error = 40, 0);
    int_to_decimal(W[0], W);
    return 1;
}

/* ---- the CE-150 printer/plotter (2026-09-30, plotter.h) ----
 *
 * Its fifteen keywords, drawn on the BLE peer as PLOT operations
 * (BLE_PROTOCOL.md) instead of on paper, for when no CE-150 is attached (one
 * that is has its own keywords found first). What they do is the Owner's
 * Manual's (pp.116-128), and where that doesn't say, the CE-150 ROM's
 * (CE-150.asm): ERROR 19 for a value out of range, ERROR 73 for a command in
 * the wrong mode -- LF, LCURSOR and TAB are TEXT only, SORGN and ROTATE
 * GRAPH only (LB102/LB0FC), and TEXT and GRAPH set CSIZE 2. No link means no
 * printer: ERROR 27, the base ROM's own, before anything else.
 *
 * Not done yet: LPRINT USING, LLIST "label", and the CE-150's bare-LPRINT
 * quirk in GRAPH mode (p.123: the pen moves but the GRAPH counters don't). */

#define ERR_RANGE 19
#define ERR_NO_PRINTER 27
#define ERR_MODE 73
#define ERR_TOO_LONG 76 /* a number wider than the line */

static bool plot_send(const uint8_t *payload, uint16_t len, void *ctx) {
    (void)ctx;
    W[0] = (uint8_t)(len >> 8);
    W[1] = (uint8_t)len;
    memcpy(W + 2, payload, len);
    return run(EXP_COMMAND_BLE_PLOT) == EXP_STATUS_SUCCESS;
}

static uint8_t plot_finish(void) { return plot_end() ? done() : error(ERR_NO_PRINTER); }

/* A number in min..max into *out; else false, with *status the evaluation
 * still to do, ERROR 1 (none there, or a string) or ERROR 19. */
static bool num_arg(int32_t min, int32_t max, int32_t *out, uint8_t *status) {
    const value_t *v;
    if (!expr(&v)) {
        *status = fail();
        return false;
    }
    if (is_string(v) || !to_int(v, min, max, out)) {
        *status = error(is_string(v) ? 1 : ERR_RANGE);
        return false;
    }
    return true;
}

/* "(x,y)", each in min..max. */
static bool point_arg(int32_t min, int32_t max, int32_t *x, int32_t *y, uint8_t *status) {
    *status = error(1);
    if (skip() != '(') return false;
    kw.pos++;
    if (!num_arg(min, max, x, status)) return false;
    *status = error(1);
    if (skip() != ',') return false;
    kw.pos++;
    if (!num_arg(min, max, y, status)) return false;
    *status = error(1);
    if (skip() != ')') return false;
    kw.pos++;
    return true;
}

/* LINE [(x,y)]-(x,y)...[,[type][,[colour][,B]]] -- from the first point (or,
 * with the leading '-', from the pen) through each of up to six points, in
 * line type 0-9 and pen 0-3 (left out: the last ones used). RLINE's points
 * are each relative to the one before, the first to the pen. B draws the box
 * whose diagonal the two points (or the pen and one point) are. */
static uint8_t plot_lines(bool relative) {
    int32_t xs[6], ys[6], type = plot_line_type(), color = plot_color();
    uint8_t n = 0, status;
    bool from_pen = false, box = false;
    if (skip() == '-') {
        from_pen = true;
        kw.pos++;
    }
    for (;;) {
        if (n == 6) return error(1);
        if (!point_arg(-PLOT_COORD_MAX - 1, PLOT_COORD_MAX, &xs[n], &ys[n], &status)) return status;
        n++;
        if (skip() != '-') break;
        kw.pos++;
    }
    if (skip() == ',') {
        kw.pos++;
        if (skip() != ',' && cur() != CR && !num_arg(0, 9, &type, &status)) return status;
        if (skip() == ',') {
            kw.pos++;
            if (skip() != ',' && cur() != CR && !num_arg(0, 3, &color, &status)) return status;
            if (skip() == ',') {
                kw.pos++;
                if (!word("B")) return error(1);
                box = true;
            }
        }
    }
    if (skip() != CR || (box && n != (from_pen ? 1 : 2))) return error(1);
    plot_begin(plot_send, NULL);
    plot_set_line_type((uint8_t)type);
    plot_set_pen((uint8_t)color);
    {
        int32_t x, y, ox, oy, ax, ay;
        plot_origin(&ox, &oy);
        plot_position(&x, &y);
        ax = x;
        ay = y;
        for (uint8_t i = 0; i < n; i++) {
            if (relative) {
                x += xs[i] * PLOT_Q;
                y += ys[i] * PLOT_Q;
            } else {
                x = ox + xs[i] * PLOT_Q;
                y = oy + ys[i] * PLOT_Q;
            }
            if (i == 0 && !from_pen) {
                plot_move(x, y);
                ax = x;
                ay = y;
            } else if (!box) {
                plot_line(x, y);
            }
        }
        if (box) { /* across, up, back and down, as the manual's p.128 */
            plot_line(x, ay);
            plot_line(x, y);
            plot_line(ax, y);
            plot_line(ax, ay);
        }
    }
    return plot_finish();
}

/* ---- LPRINT ---- */

static value_t lp_items[MAX_EVALS];
static uint8_t lp_seps[MAX_EVALS]; /* what follows each: ';', ',' or CR */

/* A value as LPRINT shows it: a string's characters, a number as STR$. */
static uint8_t item_text(const value_t *v, char *out) {
    if (is_string(v)) {
        memcpy(out, v->text, v->len);
        out[v->len] = 0;
        return v->len;
    }
    if (v->literal_number) return format_uint(v->number, out);
    format_number(v->reg, out);
    return (uint8_t)strlen(out);
}

/* Characters at the pen; with `wrap`, carrying on at the start of the next
 * line when this one is full. */
static void lp_put(const char *text, uint8_t len, bool wrap) {
    for (uint8_t i = 0; i < len; i++) {
        if (wrap && plot_column() >= plot_columns()) plot_newline();
        plot_char((uint8_t)text[i]);
    }
}

/* One item on its own: a string from the pen on, a number right-justified
 * (on the next line if the pen is already past where it would start). */
static void lp_single(const value_t *v) {
    char text[VALUE_TEXT_MAX + 1];
    uint8_t len = item_text(v, text), cols = plot_columns();
    if (is_string(v)) {
        lp_put(text, len, true);
        return;
    }
    if (plot_column() > cols - len) plot_newline();
    plot_set_column((uint8_t)(cols - len));
    lp_put(text, len, false);
}

/* An item justified in `width` columns from `base`. */
static void lp_half(const value_t *v, uint8_t base, uint8_t width) {
    char text[VALUE_TEXT_MAX + 1];
    uint8_t len = item_text(v, text);
    plot_set_column((uint8_t)(is_string(v) ? base : base + width - len));
    lp_put(text, len, false);
}

/* ---- LPRINT USING (2026-10-01, Owner's Manual pp.80-83, 123) ----
 *
 * The CE-150 takes USING only in GRAPH mode. A format holds fields: a run
 * of '&' takes a string, left-justified and cut to fit; a run of # * . , ^
 * + takes a number: right-justified in the #s and *s before the point, one
 * of which is the sign's ('-', or '+' with a '+' in the field); the #s after
 * the point are its decimals, the rest cut off (the manual's PI is 3.141);
 * a '*' fills the empty digit positions with stars; a ',' puts commas
 * between thousands; a '^' shows it as 3.14E 00. A number too wide for its
 * field is ERROR 36. Items take the fields in turn, round again after the
 * last; an item that doesn't match its field's kind is shown as without
 * USING. Other characters in the format are ignored. The format lasts
 * until the next USING, also in later LPRINTs; USING alone ends it. */

#define ERR_USING 36

static char lp_using[VALUE_TEXT_MAX];
static uint8_t lp_using_len; /* 0: no format */
static uint8_t lp_using_at;  /* where the next field is looked for */

static bool is_number_edit(char c) { return c == '#' || c == '*' || c == '.' || c == ',' || c == '^' || c == '+'; }

/* The format's next field: [*start, +*len), and whether it's a string one;
 * false if the format has none. */
static bool next_field(uint8_t *start, uint8_t *len, bool *string) {
    for (int pass = 0; pass < 2; pass++) {
        uint8_t i = lp_using_at;
        while (i < lp_using_len && lp_using[i] != '&' && !is_number_edit(lp_using[i])) i++;
        if (i < lp_using_len) {
            const bool s = lp_using[i] == '&';
            uint8_t j = i;
            while (j < lp_using_len && (s ? lp_using[j] == '&' : is_number_edit(lp_using[j]))) j++;
            *start = i;
            *len = (uint8_t)(j - i);
            *string = s;
            lp_using_at = j;
            return true;
        }
        lp_using_at = 0;
    }
    return false;
}

/* A number as a sign and ten decimal digits d0.d1d2... times 10^*exp. */
static void number_digits(const value_t *v, bool *neg, uint8_t d[10], int *exp) {
    memset(d, 0, 10);
    *neg = false;
    *exp = 0;
    if (v->literal_number || v->reg[4] == AR_BINARY) {
        int32_t s = v->literal_number ? (int32_t)v->number : (int16_t)((v->reg[5] << 8) | v->reg[6]);
        char t[12];
        uint8_t len;
        if (s < 0) {
            *neg = true;
            s = -s;
        }
        len = format_uint((uint32_t)s, t);
        for (uint8_t i = 0; i < len && i < 10; i++) d[i] = (uint8_t)(t[i] - '0');
        *exp = s ? len - 1 : 0;
        return;
    }
    for (uint8_t i = 0; i < 10; i++) d[i] = (i & 1) ? (uint8_t)(v->reg[2 + i / 2] & 0x0F) : (uint8_t)(v->reg[2 + i / 2] >> 4);
    *exp = (int8_t)v->reg[0];
    *neg = (v->reg[1] & 0x80) != 0;
}

/* A number in the numeric field f[0..flen) appended to out at *n; false
 * if it doesn't fit (ERROR 36). */
static bool using_number(const value_t *v, const char *f, uint8_t flen, char *out, uint16_t *n) {
    bool neg, star = false, plus = false, point = false, comma = false, sci = false, zero = true;
    uint8_t before = 0, after = 0, d[10], len = 0;
    char text[48];
    int e;
    for (uint8_t i = 0; i < flen; i++) {
        const char c = f[i];
        if (c == '#' || c == '*') {
            if (point) after++;
            else before++;
            star = star || c == '*';
        }
        point = point || c == '.';
        comma = comma || c == ',';
        sci = sci || c == '^';
        plus = plus || c == '+';
    }
    number_digits(v, &neg, d, &e);
    for (uint8_t i = 0; i < 10; i++)
        if (d[i]) zero = false;
    if (zero) {
        neg = false;
        e = 0;
    }
    if (sci) { /* d0[.d1...]E sxx */
        int a = e < 0 ? -e : e;
        text[len++] = (char)('0' + d[0]);
        if (point) text[len++] = '.';
        for (uint8_t k = 1; k <= after && k < 10; k++) text[len++] = (char)('0' + d[k]);
        text[len++] = 'E';
        text[len++] = e < 0 ? '-' : ' ';
        text[len++] = (char)('0' + a / 10 % 10);
        text[len++] = (char)('0' + a % 10);
    } else {
        const int whole = zero || e < 0 ? 0 : e + 1; /* digits before the point */
        if (whole == 0) text[len++] = '0';
        for (int k = 0; k < whole; k++) {
            if (comma && k > 0 && (whole - k) % 3 == 0) text[len++] = ',';
            if (len >= sizeof text - 12) return false;
            text[len++] = (char)('0' + (k < 10 ? d[k] : 0));
        }
        if (before == 0 || len > before - 1) return false; /* one position is the sign's */
        if (point) {
            text[len++] = '.';
            for (uint8_t k = 1; k <= after; k++) {
                const int at = e + k;
                text[len++] = (char)('0' + (at >= 0 && at < 10 ? d[at] : 0));
            }
        }
    }
    {
        const char sign = neg ? '-' : plus ? '+' : ' ';
        const uint8_t width = (uint8_t)(before + (point ? 1 + after : 0));
        int pad = (int)width - 1 - len;
        if (star) { /* the sign's position, then the stars */
            out[(*n)++] = sign;
            for (; pad > 0; pad--) out[(*n)++] = '*';
        } else {
            for (; pad > 0; pad--) out[(*n)++] = ' ';
            out[(*n)++] = sign;
        }
        memcpy(out + *n, text, len);
        *n = (uint16_t)(*n + len);
    }
    return true;
}

/* A string in a field of `width` '&'s. */
static void using_string(const value_t *v, uint8_t width, char *out, uint16_t *n) {
    for (uint8_t i = 0; i < width; i++) out[(*n)++] = i < v->len ? (char)v->text[i] : ' ';
}

/* What each LPRINT item is. */
enum { LP_VALUE, LP_USING, LP_USING_OFF };
static uint8_t lp_kinds[MAX_EVALS];

#define LP_GRAPH_MAX 320

/* GRAPH mode's text: the items in turn, through the USING format when one
 * is in force; ERROR 36 before anything is drawn. *n is its length. */
static uint8_t lp_graph_text(uint8_t count, char *out, uint16_t *n) {
    uint8_t shown = 0; /* values so far */
    *n = 0;
    for (uint8_t i = 0; i < count; i++) {
        const value_t *v = &lp_items[i];
        uint8_t start, len;
        bool string;
        if (lp_kinds[i] == LP_USING) {
            lp_using_len = v->len;
            memcpy(lp_using, v->text, v->len);
            lp_using_at = 0;
            continue;
        }
        if (lp_kinds[i] == LP_USING_OFF) {
            lp_using_len = 0;
            continue;
        }
        if (*n > LP_GRAPH_MAX - VALUE_TEXT_MAX - 50) break;
        shown++;
        if (lp_using_len && next_field(&start, &len, &string)) {
            if (string && is_string(v)) {
                using_string(v, len, out, n);
                continue;
            }
            if (!string && !is_string(v)) {
                if (!using_number(v, lp_using + start, len, out, n)) return ERR_USING;
                continue;
            }
            lp_using_at = start; /* not its kind: shown as without USING, the field kept */
        }
        {
            uint8_t l = item_text(v, out + *n + 1);
            if (shown > 1 && !is_string(v) && out[*n + 1] != '-') out[(*n)++] = ' ';
            else memmove(out + *n, out + *n + 1, l);
            *n = (uint16_t)(*n + l);
        }
    }
    return 0;
}

/* LPRINT [TAB n;][item[{;|,}item...][;|,]]
 * TEXT mode (p.122): one item alone is justified -- strings left, numbers
 * right; two items with ',' share the line's halves at CSIZE 1 (if they
 * fit), else take a line each; items with ';' run on, a number after the
 * first getting a space before it, wrapping at the end of the line. A
 * number wider than the line is ERROR 76. A trailing ';' or ',' leaves the
 * line open; LPRINT alone is a carriage return and line feed.
 * GRAPH mode: the items run on from the pen in the ROTATE direction, with
 * USING "format" (or USING alone, to end one) among them (above); LPRINT
 * alone is a carriage return and line feed that the GRAPH counters don't
 * see (p.123, plot_graph_newline()). USING in TEXT mode is ERROR 73. */
static uint8_t lprint(void) {
    char text[LP_GRAPH_MAX];
    int32_t tab = -1;
    uint8_t n = 0, status, cols = plot_columns();
    const bool graph = plot_graph_mode();
    bool open;
    if (word("TAB")) {
        if (graph) return error(ERR_MODE);
        if (!num_arg(0, cols - 1, &tab, &status)) return status;
        if (skip() != ';') return error(1);
        kw.pos++;
    }
    while (skip() != CR) {
        const value_t *v;
        uint8_t c;
        if (n == MAX_EVALS) return error(1);
        if (word("USING")) {
            if (!graph) return error(ERR_MODE);
            c = skip();
            if (c == ';' || c == ',' || c == CR) {
                lp_kinds[n] = LP_USING_OFF;
            } else {
                if (!expr(&v)) return fail();
                if (!is_string(v)) return error(1);
                lp_items[n] = *v;
                lp_kinds[n] = LP_USING;
            }
        } else {
            if (!expr(&v)) return fail();
            lp_items[n] = *v;
            lp_kinds[n] = LP_VALUE;
        }
        c = skip();
        if (c != ';' && c != ',' && c != CR) return error(1);
        lp_seps[n++] = c;
        if (c != CR) kw.pos++;
    }
    open = n > 0 && lp_seps[n - 1] != CR;
    if (graph) {
        char saved[VALUE_TEXT_MAX];
        uint8_t saved_len = lp_using_len, saved_at = lp_using_at;
        uint16_t len;
        memcpy(saved, lp_using, sizeof saved);
        if ((status = lp_graph_text(n, text, &len)) != 0) {
            memcpy(lp_using, saved, sizeof saved); /* not drawn: the format as it was */
            lp_using_len = saved_len;
            lp_using_at = saved_at;
            return error(status);
        }
        plot_begin(plot_send, NULL);
        if (n == 0) plot_graph_newline();
        for (uint16_t i = 0; i < len; i++) plot_char((uint8_t)text[i]);
        return plot_finish();
    }
    for (uint8_t i = 0; i < n; i++)
        if (!is_string(&lp_items[i]) && item_text(&lp_items[i], text) > cols) return error(ERR_TOO_LONG);
    plot_begin(plot_send, NULL);
    if (tab >= 0) plot_set_column((uint8_t)tab);
    if (n == 0) {
        plot_newline();
    } else if (n == 1) {
        lp_single(&lp_items[0]);
    } else if (n == 2 && lp_seps[0] == ',') {
        uint8_t half = (uint8_t)(cols / 2);
        if (plot_csize() == 1 && item_text(&lp_items[0], text) <= half && item_text(&lp_items[1], text) <= half) {
            if (plot_column() > 0) plot_newline();
            lp_half(&lp_items[0], 0, half);
            lp_half(&lp_items[1], half, half);
        } else {
            lp_single(&lp_items[0]);
            plot_newline();
            lp_single(&lp_items[1]);
        }
    } else {
        for (uint8_t i = 0; i < n; i++) {
            uint8_t len = item_text(&lp_items[i], text + 1);
            bool spaced = i > 0 && !is_string(&lp_items[i]) && text[1] != '-';
            text[0] = ' ';
            lp_put(spaced ? text : text + 1, (uint8_t)(len + spaced), true);
        }
    }
    if (n > 0 && !open) plot_newline();
    return plot_finish();
}

/* ---- LLIST ---- */

/* LLIST [n] | [n],[m] | "label"[,] -- the program, line n alone, or lines n
 * to m (either left out: from the start / to the end); the line that starts
 * with "label" alone, or from it to the end (ERROR 11 if there's none). In
 * TEXT mode at CSIZE 1 or 2 (p.118-119). Shares BLLIST's reading of the
 * program (bl_list_read()). */
static uint8_t llist(void) {
    int32_t a, b;
    uint8_t status, size;
    kw.start = 0;
    kw.end = 0xFFFF;
    kw.label_wanted = false;
    if (skip() != CR) {
        bool first = cur() != ',';
        if (first) {
            const value_t *v;
            if (!expr(&v)) return fail();
            if (is_string(v)) {
                if (v->len == 0) return error(1);
                kw.label_wanted = true;
                kw.label_open = false;
                kw.label_len = v->len;
                memcpy(kw.label, v->text, v->len);
            } else {
                if (!to_int(v, 0, 0xFFFF, &a)) return error(ERR_RANGE);
                kw.start = kw.end = (uint16_t)a;
            }
        }
        if (skip() == ',') {
            kw.pos++;
            if (first) kw.end = 0xFFFF;
            kw.label_open = true;
            if (skip() != CR) {
                if (kw.label_wanted) return error(1);
                if (!num_arg(0, 0xFFFF, &b, &status)) return status;
                kw.end = (uint16_t)b;
            }
        } else if (!first) {
            return error(1);
        }
        if (skip() != CR) return error(1);
    }
    plot_begin(plot_send, NULL);
    size = plot_csize();
    if (plot_graph_mode()) plot_text_mode();
    plot_set_csize(size > 2 ? 2 : size);
    if (plot_column() > 0) plot_newline();
    return copy_in(BASIC_START_PTR, 4, ST_BL_LIST_PTRS);
}

/* One line: its number right-justified in 3 columns (5 for 4-5 digits),
 * ':', and its statements, continued under themselves when they wrap. */
static void llist_line(uint16_t number, const uint8_t *content, uint8_t len) {
    char text[12];
    uint8_t digits = format_uint(number, text), field = digits <= 3 ? 3 : 5, cols = plot_columns();
    uint8_t indent = (uint8_t)(field + 2 < cols ? field + 2 : 0);
    plot_set_column((uint8_t)(field - digits));
    lp_put(text, digits, false);
    lp_put(": ", 2, false);
    list_line_text(content, len);
    for (uint16_t i = 0; i < list_len; i++) {
        if (plot_column() >= cols) {
            plot_newline();
            plot_set_column(indent);
        }
        plot_char((uint8_t)list_text[i]);
    }
    plot_newline();
}

/* ---- the rest ---- */

static uint8_t plotter_keyword(void) {
    int32_t n = 0, x = 0, y = 0, min = 0, max = 0;
    uint8_t status;
    const bool text_only = kw.id == KW_LF || kw.id == KW_LCURSOR || kw.id == KW_TAB;
    const bool graph_only = kw.id == KW_SORGN || kw.id == KW_ROTATE;
    if (!(bl_status() & EXP_BLE_STATUS_LINKED)) return error(ERR_NO_PRINTER);
    switch (kw.id) {
        case KW_LINE: return plot_lines(false);
        case KW_RLINE: return plot_lines(true);
        case KW_LPRINT: return lprint();
        case KW_LLIST: return llist();
        default: break;
    }
    if ((text_only && plot_graph_mode()) || (graph_only && !plot_graph_mode())) return error(ERR_MODE);
    switch (kw.id) {
        case KW_COLOR:
        case KW_ROTATE: max = 3; break;
        case KW_CSIZE: min = 1, max = 9; break;
        case KW_LF: min = -255, max = 255; break;
        case KW_LCURSOR:
        case KW_TAB: max = plot_columns() - 1; break;
        default: break;
    }
    if (max > 0) {
        if (!num_arg(min, max, &n, &status)) return status;
    } else if (kw.id == KW_GLCURSOR) {
        if (!point_arg(-PLOT_COORD_MAX, PLOT_COORD_MAX, &x, &y, &status)) return status;
    }
    if (skip() != CR) return error(1);
    plot_begin(plot_send, NULL);
    switch (kw.id) {
        case KW_COLOR: plot_color_command((uint8_t)n); break;
        case KW_CSIZE: plot_set_csize((uint8_t)n); break;
        case KW_ROTATE: plot_set_rotate((uint8_t)n); break;
        case KW_LF: plot_feed(n); break;
        case KW_LCURSOR:
        case KW_TAB: plot_set_column((uint8_t)n); break;
        case KW_SORGN: plot_set_origin(); break;
        case KW_GRAPH: plot_graph_mode_on(); break;
        case KW_TEXT: plot_text_mode(); break;
        case KW_TEST: plot_test(); break;
        case KW_GLCURSOR: {
            int32_t ox, oy;
            plot_origin(&ox, &oy);
            plot_move(ox + x * PLOT_Q, oy + y * PLOT_Q);
            break;
        }
        default: break;
    }
    return plot_finish();
}

/* The spare GPIOs (2026-12-09, gpio_user.h; GPIO_KEYWORDS_PLAN.md):
 * GPOUT pin,v             the pin an output, v 0 or not (1)
 * GPPULL pin,m            0 no pull, 1 up, 2 down
 * GPPWM pin,duty[,freq]   duty 0-100 % (two decimals), freq 10-100000 Hz
 *                         (1000 if none); duty 0: off, the pin an input
 * GPLS                    browse the board's pins: mode, level, TAKEN
 * GPIN(pin), GPADC(pin)   functions: the level 0/1 (the pin an input, its
 *                         pull kept), a 12-bit ADC reading 0-4095
 * Pins are raw GPIO numbers. ERROR 19 for a pin not on the board's list or
 * taken (GPLS says by what), a value out of range, GPADC on a pin with no
 * ADC, or a frequency the PWM slice's other pin runs differently; ERROR 1
 * for a missing argument or a string. */
static bool is_zero(const value_t *v) {
    if (v->literal_number) return v->number == 0;
    if (v->reg[4] == AR_BINARY) return v->reg[5] == 0 && v->reg[6] == 0;
    for (int i = 2; i < 7; i++)
        if (v->reg[i]) return false;
    return true;
}

/* A non-negative number up to max/100 as hundredths (digits past the
 * second decimal truncated). */
static bool to_hundredths(const value_t *v, uint32_t max, uint32_t *out) {
    uint64_t n = 0;
    if (is_string(v)) return false;
    if (v->literal_number) {
        n = (uint64_t)v->number * 100u;
    } else if (v->reg[4] == AR_BINARY) {
        int16_t b = (int16_t)((v->reg[5] << 8) | v->reg[6]);
        if (b < 0) return false;
        n = (uint64_t)b * 100u;
    } else if (!is_zero(v)) {
        int8_t exponent = (int8_t)v->reg[0];
        if (v->reg[1] & 0x80) return false;
        if (exponent > 9) return false;
        for (int i = 0; i <= exponent + 2; i++) { /* digit i is worth 10^(exponent - i) */
            uint8_t pair = i < 10 ? v->reg[2 + i / 2] : 0;
            n = n * 10 + (i >= 10 ? 0 : (i & 1) ? (pair & 0x0F) : (pair >> 4));
        }
    }
    if (n > max) return false;
    *out = (uint32_t)n;
    return true;
}

static uint8_t gpio_done(void) { return run(EXP_COMMAND_GPIO) == EXP_STATUS_SUCCESS ? done() : error(ERR_RANGE); }

static uint8_t gpls(void) {
    uint8_t lines[GPIO_USER_MAX_PINS][GPIO_USER_LINE_LEN];
    static const char summary[] = "3.3V I/O; ADC PINS NOT 5V";
    W[0] = EXP_GPIO_LIST;
    if (run(EXP_COMMAND_GPIO) != EXP_STATUS_SUCCESS) return error(40);
    uint8_t count = W[0] > GPIO_USER_MAX_PINS ? GPIO_USER_MAX_PINS : W[0];
    memcpy(lines, W + 1, (size_t)count * GPIO_USER_LINE_LEN);
    W[0] = 0;
    W[1] = count;
    for (uint8_t i = 0; i < count; i++) {
        uint8_t *record = W + 2 + i * EXP_DIR_RECORD_SIZE;
        memset(record, 0, EXP_DIR_RECORD_SIZE);
        memcpy(record, lines[i], GPIO_USER_LINE_LEN);
    }
    uint8_t *sum = W + 2 + count * EXP_DIR_RECORD_SIZE;
    memset(sum, ' ', EXP_DIR_SUMMARY_LEN);
    memcpy(sum, summary, sizeof summary - 1);
    return browse(0, ST_NONE);
}

static uint8_t gpio_keyword(void) {
    const value_t *v;
    int32_t pin, n, freq = GPIO_USER_PWM_FREQ_DEFAULT;
    uint32_t duty = 0;
    uint8_t status;
    if (kw.id == KW_GPLS) {
        if (skip() != CR) return error(1);
        return gpls();
    }
    if (!num_arg(0, 255, &pin, &status)) return status;
    if (skip() != ',') return fail();
    kw.pos++;
    switch (kw.id) {
        case KW_GPOUT:
            if (!expr(&v)) return fail();
            if (is_string(v)) return error(1);
            n = is_zero(v) ? 0 : 1;
            break;
        case KW_GPPULL:
            if (!num_arg(GPIO_USER_PULL_NONE, GPIO_USER_PULL_DOWN, &n, &status)) return status;
            break;
        default: /* GPPWM */
            if (!expr(&v)) return fail();
            if (is_string(v)) return error(1);
            if (!to_hundredths(v, GPIO_USER_DUTY_FULL, &duty)) return error(ERR_RANGE);
            if (skip() == ',') {
                kw.pos++;
                if (!num_arg(GPIO_USER_PWM_FREQ_MIN, GPIO_USER_PWM_FREQ_MAX, &freq, &status)) return status;
            }
            break;
    }
    if (skip() != CR) return fail();
    W[1] = (uint8_t)pin;
    if (kw.id == KW_GPPWM) {
        W[0] = EXP_GPIO_PWM;
        W[2] = (uint8_t)(duty >> 8);
        W[3] = (uint8_t)duty;
        W[4] = (uint8_t)((uint32_t)freq >> 24);
        W[5] = (uint8_t)((uint32_t)freq >> 16);
        W[6] = (uint8_t)((uint32_t)freq >> 8);
        W[7] = (uint8_t)freq;
    } else {
        W[0] = kw.id == KW_GPOUT ? EXP_GPIO_OUT : EXP_GPIO_PULL;
        W[2] = (uint8_t)n;
    }
    return gpio_done();
}

/* GPIN(pin), GPADC(pin): the argument arrives evaluated, as SDEOF's. */
static uint8_t gpio_fn_value(uint8_t command, uint8_t *error) {
    value_t v;
    uint16_t pin;
    memset(&v, 0, sizeof v);
    memcpy(v.reg, W, 8);
    if (!to_uint(&v, 255, &pin)) return (uint8_t)(*error = ERR_RANGE, 0);
    W[0] = command == EXP_COMMAND_FN_GPIN ? EXP_GPIO_IN : EXP_GPIO_ADC;
    W[1] = (uint8_t)pin;
    if (run(EXP_COMMAND_GPIO) != EXP_STATUS_SUCCESS) return (uint8_t)(*error = ERR_RANGE, 0);
    int_to_decimal(command == EXP_COMMAND_FN_GPIN ? (int16_t)(W[0] ? 1 : 0) : (int16_t)(W[0] << 8 | W[1]), W);
    return 1;
}

void kw_reset(void) {
    have_last_load = have_last_bl_load = false;
    memset(&kw, 0, sizeof kw);
    bank_head = bank_depth = 0;
    plot_reset();
    basic_xlate_end();
    lp_using_len = 0;
}

bool kw_in_progress(void) { return kw.step != ST_NONE; }

uint8_t kw_function(uint8_t command, uint8_t *window, kw_command_fn run_command, void *ctx) {
    uint8_t *saved_w = W; /* a function may be evaluated inside a keyword */
    kw_command_fn saved_fn = run_fn;
    void *saved_ctx = run_ctx;
    uint8_t ok = 0, error = 1;
    W = window;
    run_fn = run_command;
    run_ctx = ctx;
    if (command == EXP_COMMAND_FN_BLSTAT) ok = blstat_value(&error);
    else if (command == EXP_COMMAND_FN_BLMSGS) ok = blmsgs_value(&error);
    else if (command == EXP_COMMAND_FN_SDEOF) ok = sdeof_value(&error);
    else if (command == EXP_COMMAND_FN_SDLOF || command == EXP_COMMAND_FN_SDPOS)
        ok = sdlof_sdpos_value(command, &error);
    else if (command == EXP_COMMAND_FN_WFSTAT) ok = wfstat_value(&error);
    else if (command == EXP_COMMAND_FN_GPIN || command == EXP_COMMAND_FN_GPADC) ok = gpio_fn_value(command, &error);
    W[EXP_FN_ERROR] = error;
    W[EXP_FN_END_OF_KEYWORD] = kw_in_progress() ? 0 : 1; /* the ROM then sends DONE */
    W = saved_w;
    run_fn = saved_fn;
    run_ctx = saved_ctx;
    return ok ? EXP_STATUS_SUCCESS : EXP_STATUS_ERROR;
}

uint8_t kw_command(uint8_t command, uint8_t *window, kw_command_fn run_command, void *ctx) {
    uint8_t step;
    W = window;
    run_fn = run_command;
    run_ctx = ctx;
    if (command == EXP_COMMAND_KEYWORD) {
        if (window[0] != TOKEN_HIGH && !(window[0] == TOKEN_CE150 && window[1] >= KW_COLOR && window[1] <= KW_TEST))
            return EXP_STATUS_ERROR;
        ce158_load_reset(); /* a load cut short left it on, say */
        opened_named = false;
        kw.id = window[1];
        memcpy(kw.src, window + 2, EXP_KW_LINE_LEN);
        kw.stmt_len = W[W_ACTION + EXP_KW_END] = detokenize(window + 2);
        kw.nevals = 0;
        return begin();
    }
    step = kw.step;
    kw.step = ST_NONE;
    return resume(step, window[W_ACTION + EXP_KW_ANSWER]);
}
