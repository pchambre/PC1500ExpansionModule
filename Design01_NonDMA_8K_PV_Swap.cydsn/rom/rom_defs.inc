; rom_defs.inc -- sdas .equ mirror of the PSoC-side constants in PC_EXP.h.
;
; NOT auto-derived from PC_EXP.h -- there is no single source of truth
; across the C/asm boundary. If you add/change an EXP_* value in PC_EXP.h,
; update the matching .equ here by hand, or a routine that pokes the
; instruction page/address will silently target the wrong byte.
;
; Layout (see rom.asm's header comment for the full picture): the 8K LH5801
; window splits into a 2K live data window (0x8000-0x87FF, pages 0-7:
; command/status/parameter exchange with DoCommand(), plus bulk data like
; directory listings) and a 6K ROM region (0x8800-0x9FFF, pages 8-31:
; sentinel + keyword index + keyword table + routines). Pages 8-31 must
; never be poked at runtime -- there's no backing "ROM" chip, it's the same
; RAM buffer as the data window, so a stray write there corrupts the
; keyword table/routines until the next cold boot.
;
; Moved here from 0x9000 (4K ROM/4K data) to grow the ROM region to 6K as
; the keyword table filled up (2026-08-18 session). ROM still doesn't live
; at 0x8000 (the board's own natural base), because of a confirmed
; real-ROM bug:
; the base BASIC ROM's keyword-table walker, on a name mismatch, skips
; forward hunting for the first byte *strictly greater than* 0xE0 to find
; the next entry's code field. Page 8000's own required PV-low code value
; (0xE0 | page_index, page_index=0) is exactly 0xE0 -- sitting *on* that
; boundary, not past it -- so the skip-scan glides straight through it and
; corrupts any multi-entry-per-letter table on that page. Every other page
; (8800->0xE1 ... B800->0xE7) is strictly above the boundary and skip-scans
; correctly -- confirmed live via entertrace, both the failure at 8000 and
; the fix at 8800. 8800's own code (0xE1) is safely clear of this, same as
; 9000's (0xE2) was.

WINDOW_BASE .equ 0x8000        ; the LH5801-visible window's absolute start (hardware fact, fixed)
ROM_BASE .equ 0x8800           ; where the keyword table/routines actually live
DATA_WINDOW_BASE .equ 0x8000   ; first byte of the live data window

EXP_INSTRUCTION_PAGE .equ 0x07     ; PC_EXP.h: EXP_INSTRUCTION_PAGE -- last page of the data window
EXP_INSTRUCTION_ADDRESS .equ 0xFF  ; PC_EXP.h: EXP_INSTRUCTION_ADDRESS
EXP_INSTRUCTION_ABS .equ (WINDOW_BASE + (EXP_INSTRUCTION_PAGE * 256) + EXP_INSTRUCTION_ADDRESS)
; = 0x87FF -- last byte of the 2K data window

EXP_BUFFER_START_PAGE .equ 0       ; first page of the 2K data window
EXP_BUFFER_START_ADDRESS .equ 0x00
EXP_BUFFER_START_ABS .equ (WINDOW_BASE + (EXP_BUFFER_START_PAGE * 256) + EXP_BUFFER_START_ADDRESS)
; = 0x8000

; PC_EXP.h: EXP_LENGTH_PORT_PAGE/ADDRESS -- READ_FROM_SD_FILE/WRITE_TO_SD_FILE's
; 2-byte BE length value, deliberately outside the payload (see PC_EXP.h's own
; comment). Same page as EXP_INSTRUCTION_ABS, just before it.
EXP_LENGTH_PORT_PAGE .equ 0x07
EXP_LENGTH_PORT_ADDRESS .equ 0xFD
EXP_LENGTH_PORT_ABS .equ (WINDOW_BASE + (EXP_LENGTH_PORT_PAGE * 256) + EXP_LENGTH_PORT_ADDRESS)
; = 0x87FD (0x87FD=high byte, 0x87FE=low byte)
EXP_MAX_TRANSFER_LEN .equ 1024     ; PC_EXP.h: EXP_MAX_TRANSFER_LEN

EXP_SCRATCH_PAGE .equ 1            ; second page of the data window (0x8100)
EXP_SCRATCH_ABS .equ (WINDOW_BASE + (EXP_SCRATCH_PAGE * 256))

EXP_STATUS_BUSY .equ 1
EXP_STATUS_READY .equ 4   ; EXP_COMMAND_READY's answer only -- see RP2350/pc_exp.h
EXP_STATUS_AWAKE .equ 5   ; the MCU up and serving (EXP_COMMAND_WAKE's answer)
EXP_STATUS_ERROR .equ 128
EXP_STATUS_NOT_IMPLEMENTED .equ 64
EXP_STATUS_SUCCESS .equ 2
EXP_STATUS_EOF .equ 3         ; EXP_COMMAND_SD_READ_VALUE only -- see PC_EXP.h's own comment

EXP_COMMAND_GET_SD_FREE_SPACE .equ 1
EXP_COMMAND_CREATE_SD_FILE .equ 2
EXP_COMMAND_WRITE_TO_SD_FILE .equ 3
EXP_COMMAND_CLOSE_SD_FILE .equ 4
EXP_COMMAND_GET_SD_FILE_SIZE .equ 5
EXP_COMMAND_READ_SD_VOLUME_LABEL .equ 6
EXP_COMMAND_GET_SD_FILE_NAME .equ 7
EXP_COMMAND_GET_SD_FILE_STATUS .equ 8
EXP_COMMAND_FORMAT_SD_CARD .equ 9
EXP_COMMAND_OPEN_SD_FILE_READ .equ 10
EXP_COMMAND_READ_FROM_SD_FILE .equ 11
EXP_COMMAND_LIST_SD_DIR .equ 12    ; bulk listing -- replaces the old FIRST/NEXT pair
EXP_COMMAND_REMOVE_SD_FILE .equ 14
EXP_COMMAND_GET_SD_VOLUME_SIZE .equ 15

; Directory commands (SDCD/SDMKDIR/SDRMDIR/SDPWD) -- see PC_EXP.h's own
; comment for why every other command above is implicitly relative to
; wherever CHANGE_SD_DIR last left the MCU's single global cwd.
EXP_COMMAND_CHANGE_SD_DIR .equ 16
EXP_COMMAND_MAKE_SD_DIR .equ 17
EXP_COMMAND_REMOVE_SD_DIR .equ 18
EXP_COMMAND_GET_SD_CWD .equ 19

; Max length of a single quoted path/name argument -- see PC_EXP.h's own
; comment. Deliberately separate from EXP_DIR_NAME_LEN (the SDLS display
; column width, unrelated).
EXP_PATH_ARG_LEN .equ 40

; SDCP/SDMV -- see PC_EXP.h's own comment for the two-fixed-slot wire
; layout and EXP_TWO_NAME_SLOT_LEN.
EXP_TWO_NAME_SLOT_LEN .equ (2 + EXP_PATH_ARG_LEN)
EXP_COMMAND_COPY_SD_FILE .equ 20
EXP_COMMAND_MOVE_SD_FILE .equ 21
EXP_COMMAND_GET_SD_DF_TEXT .equ 22
EXP_COMMAND_CHECK_SD_COPY_MOVE_DEST_EXISTS .equ 23

; SDOPEN/SDCLOSE/SDINPUT#/SDPRINT#/SDSKIP# -- see PC_EXP.h's own comment
; for the full wire-format writeup and the chunk format both sides share.
EXP_MAX_SD_CHANNELS .equ 16
EXP_COMMAND_SD_OPEN_CHANNEL .equ 24
EXP_COMMAND_SD_CLOSE_CHANNEL .equ 25
EXP_COMMAND_SD_LIST_CHANNELS .equ 26
EXP_COMMAND_SD_WRITE_VALUE .equ 27
EXP_COMMAND_SD_READ_VALUE .equ 28
EXP_COMMAND_SD_SKIP_VALUES .equ 29

; Validates+uppercase-folds (per '/'-segment 8.3 shape) the raw name
; SD_PARSE_QUOTED_NAME (rom.asm) has already staged as a length-prefixed
; argument at EXP_BUFFER_START_ABS, in place -- see PC_EXP.h's own comment
; for the full rule. Moved here from rom.asm 2026-08-19 (was pure inline
; character classification, much more naturally expressed in C).
EXP_COMMAND_VALIDATE_SD_NAME .equ 30

EXP_COMMAND_ROM_FROM_MCU .equ 0x20
EXP_COMMAND_ROM_FROM_SRAM .equ 0x21

; One-time ROM-to-SRAM bootstrap copy -- see PC_EXP.h's own comment for the
; full sequence. Issued only by the copy routine staged into the data
; window at init/self-check, before ROM_FROM_SRAM is ever used.
EXP_COMMAND_ROM_COPY_BEGIN .equ 0x22
EXP_COMMAND_ROM_COPY_GET_BLOCK .equ 0x23
EXP_COMMAND_ROM_COPY_FINISH .equ 0x24

; Live query of GreenPAK1's ROM/SRAM-serving flip-flop (0=ROM_FROM_MCU,
; 1=ROM_FROM_SRAM) -- added for the STAGE keyword's no-argument query mode.
EXP_COMMAND_ROM_GET_MODE .equ 0x25

; LOG VIEW / LOG INFO ON/OFF / LOG CLEAR (2026-09-21) -- see pc_exp.h's
; own comment.
EXP_COMMAND_LOG_LIST .equ 0x26
EXP_COMMAND_LOG_CLEAR .equ 0x27
EXP_COMMAND_LOG_SET_INFO_ENABLED .equ 0x28

; Per-block SRAM readback verification (2026-09-21) -- see RP2350/pc_exp.h's
; own comment for the full incident (a real 7th GET_BLOCK request after all
; 6 blocks staged cleanly, block-count arithmetic on both sides confirmed
; exact). Same page as EXP_LENGTH_PORT/EXP_INSTRUCTION, outside the
; 1024-byte payload (0x8000-0x83FF).
EXP_BLOCK_CHECKSUM_PAGE .equ 0x07
EXP_BLOCK_CHECKSUM_ADDRESS .equ 0xFB
EXP_BLOCK_CHECKSUM_ABS .equ (WINDOW_BASE + (EXP_BLOCK_CHECKSUM_PAGE * 256) + EXP_BLOCK_CHECKSUM_ADDRESS)
; = 0x87FB (0x87FB=high byte, 0x87FC=low byte)

EXP_COMMAND_LOG_BLOCK_CHECKSUM .equ 0x29

; STAGE DEBUG's per-byte SRAM readback verification (2026-09-21) -- see
; RP2350/pc_exp.h's own comment for the full wire format.
EXP_COMMAND_STAGE_BYTE_MISMATCH .equ 0x2A

; MLOG with no argument -- query the current VERBOSE/QUIET state rather
; than change it. Response: 1 byte at EXP_BUFFER_START_ABS, 1 if
; info-level logging is currently enabled (VERBOSE) or 0 if not (QUIET).
EXP_COMMAND_LOG_GET_INFO_ENABLED .equ 0x2B

; End-of-keyword marker for the RP2350's STAGE RAM sleep (2026-09-24) --
; see EC_WAKE/EC_DONE in rom.asm and RP2350/pc_exp.h.
EXP_COMMAND_DONE .equ 0x2C

; MLOGMSG "text" / MLOGMSG A$ (2026-09-24) -- see MLOGMSG_ROUTINE and RP2350/pc_exp.h.
EXP_COMMAND_LOG_USER_MESSAGE .equ 0x2D

; Keyword executor (2026-09-25) -- see RP2350/pc_exp.h and KW_START in rom.asm.
EXP_COMMAND_KEYWORD .equ 0x2E
EXP_COMMAND_KEYWORD_CONTINUE .equ 0x2F
EXP_KW_LINE_LEN .equ 78
EXP_COMMAND_CONFIG_GET .equ 0x30  ; MCONF settings -- see RP2350/pc_exp.h
EXP_COMMAND_CONFIG_SET .equ 0x31
EXP_COMMAND_KBD_INSTALL .equ 0x37  ; the keyboard driver's wait loop -- see RP2350/pc_exp.h
EXP_COMMAND_FN_BLSTAT .equ 0x55   ; the BLSTAT function's value (2026-09-29)
EXP_COMMAND_FN_BLMSGS .equ 0x7C   ; the BLMSGS function's value (2026-10-18)
EXP_COMMAND_FN_SDEOF .equ 0x56    ; SDEOF(n) (2026-09-30)
EXP_COMMAND_FN_SDLOF .equ 0x5D    ; SDLOF(n): the file size (2026-10-29)
EXP_COMMAND_FN_SDPOS .equ 0x5E    ; SDPOS(n): the SDREAD/SDWRITE position
EXP_COMMAND_FN_WFSTAT .equ 0x66   ; the WFSTAT function's value (2026-10-06)
EXP_COMMAND_FN_GPIN .equ 0x96     ; GPIN(pin): a GPIO's level (2026-12-09)
EXP_COMMAND_FN_GPADC .equ 0x97    ; GPADC(pin): its ADC reading
EXP_COMMAND_BANK_INFO .equ 0x84 ; BANK_RAW with A = FFH: the bank that's in -- RP2350/pc_exp.h
EXP_COMMAND_BANK_SELECT .equ 0x85 ; BANK_RAW: the internal card's bank (2026-11-09) -- RP2350/pc_exp.h
EXP_KW_ACTION_ABS .equ (WINDOW_BASE + 0x7E0)
KW_ACT_ABS    .equ (EXP_KW_ACTION_ABS+0)
KW_ARG_ABS    .equ (EXP_KW_ACTION_ABS+1)
KW_A_HI_ABS   .equ (EXP_KW_ACTION_ABS+2)
KW_A_LO_ABS   .equ (EXP_KW_ACTION_ABS+3)
KW_B_HI_ABS   .equ (EXP_KW_ACTION_ABS+4)
KW_B_LO_ABS   .equ (EXP_KW_ACTION_ABS+5)
KW_ANSWER_ABS .equ (EXP_KW_ACTION_ABS+6)
EXP_KW_END_ABS .equ (EXP_KW_ACTION_ABS+7)   ; statement length, from the MCU
KW_S_HI_ABS .equ (EXP_KW_ACTION_ABS+13)      ; S at KW_START (STSAVE/STLOAD)
KW_S_LO_ABS .equ (EXP_KW_ACTION_ABS+14)
KBD_KEY_ABS   .equ (WINDOW_BASE + 0x7EF)  ; the external keyboard -- see RP2350/pc_exp.h EXP_KBD_*
KBD_BREAK_ABS .equ (WINDOW_BASE + 0x7F5)
KBD_ACK_ABS   .equ (WINDOW_BASE + 0x7FA)
KBD_KEY_CHK_ABS   .equ (WINDOW_BASE + 0x7D8)  ; ~KBD_KEY, ~KBD_BREAK (rom.asm KBD_KEY_GET)
KBD_BREAK_CHK_ABS .equ (WINDOW_BASE + 0x7D9)
EXP_KW_ACTION_DONE .equ 0
EXP_KW_ACTION_SHOW .equ 1
EXP_KW_ACTION_ERROR .equ 2
EXP_KW_ACTION_BROWSE .equ 3
EXP_KW_ACTION_LOAD .equ 4
EXP_KW_ACTION_SAVE .equ 5
EXP_KW_ACTION_VAR_LOOKUP .equ 6
EXP_KW_ACTION_VAR_STORE .equ 7
EXP_KW_ACTION_STAGE .equ 8
EXP_KW_ACTION_EVAL .equ 9
EXP_KW_ACTION_COPY_IN .equ 10
EXP_KW_ACTION_COPY_OUT .equ 11
EXP_KW_ACTION_RESTORE .equ 12
; The SSH terminal's window bytes (2026-10-07) -- RP2350/pc_exp.h EXP_SSH_TERM_*.
; SHOWN is the ROM's own: the LINE_COUNT it last drew.
TERM_LINE_ABS        .equ (EXP_BUFFER_START_ABS + 0x00)
TERM_LINE_COUNT_ABS  .equ (EXP_BUFFER_START_ABS + 0x1A)
TERM_CLOSED_ABS      .equ (EXP_BUFFER_START_ABS + 0x1B)
TERM_SHOWN_ABS       .equ (EXP_BUFFER_START_ABS + 0x1C)
TERM_KEY_ABS         .equ (EXP_BUFFER_START_ABS + 0x20)
TERM_BREAK_COUNT_ABS .equ (EXP_BUFFER_START_ABS + 0x21)
TERM_IND_ABS         .equ (EXP_BUFFER_START_ABS + 0x22)
TERM_SAVED_IND_ABS   .equ (EXP_BUFFER_START_ABS + 0x1D)  ; the ROM's own: 764EH before the session
STATUS1_ABS          .equ 0x764E  ; the LCD's indicators: DEF 80H, SMALL 08H, SHIFT 02H, BUSY 01H (TRM p.98)
TERM_IND_MASK        .equ 0x8A    ; the three the terminal shows
; The command history (2026-10-07) -- RP2350/pc_exp.h EXP_COMMAND_HIST_*, EXP_HIST_*.
EXP_COMMAND_HIST_ADD   .equ 0x71
EXP_COMMAND_HIST_BEGIN .equ 0x72
EXP_HIST_START_OLDER   .equ 0
EXP_HIST_START_NEWER   .equ 1
EXP_HIST_START_SEARCH  .equ 2
EXP_HIST_EDIT          .equ 2
EXP_HIST_RUN           .equ 3
EXP_HIST_BREAK         .equ 4
HIST_LINE_LEN          .equ 80
HIST_RESULT_ABS        .equ (EXP_BUFFER_START_ABS + 0x100)
EXP_KW_BROWSE_PICK_L .equ 0x4C  ; BROWSE ARG: the key that picks (0 = view only)
EXP_KW_BROWSE_PICK_C .equ 0x43
EXP_KW_XFER_BASIC .equ 0x01
EXP_KW_LOAD_CALL .equ 0x02

EXP_COMMAND_TEST_COPY_STRING .equ 129
EXP_COMMAND_WAKE .equ 0xFF       ; the wake's two phases -- RP2350/pc_exp.h
EXP_COMMAND_READY .equ 0xFE

; EXP_COMMAND_LIST_SD_DIR's bulk listing format -- see PC_EXP.h's own
; comment for the wire format. Per entry: name(16), then size pre-rendered
; as ASCII decimal(10, right-justified/space-padded) -- back-to-back with
; the name so SLS can blit both in one DISP_N_CHARS0 call -- then the same
; size as raw binary(4) trailing. The ROM side has no decimal-to-ASCII
; routine of its own and doesn't need one, since the MCU/mock side already
; renders display-ready text. A further EXP_DIR_SUMMARY_LEN bytes of plain-
; text summary (also MCU/mock-rendered) follow right after the last entry.
EXP_DIR_NAME_LEN .equ 16
EXP_DIR_SIZE_TEXT_LEN .equ 10
EXP_DIR_RECORD_SIZE .equ 30
EXP_DIR_SUMMARY_LEN .equ 26
EXP_DIR_MAX_ENTRIES .equ 66   ; was 67 until 2026-09-25 -- the keyword action block now sits at 0x87E0, see RP2350/pc_exp.h

; Confirmed-correct PV-low code-value formula, page index counted from
; 8000=0 through B800=7 (code_high = 0xE0 | page_index). ROM_BASE=8800 is
; index 1.
ROM_CODE_HIGH .equ 0xE1

ROM_REGION_END .equ (ROM_BASE + 24*256)   ; = 0xA000, one past the last ROM page

; ---------------------------------------------------------------------
; KEYSCAN_WAIT (E243H) key codes -- ACC value on return, no Carry.
; Measured live via a throwaway KTEST keyword (rom/tests/keyprobe.asm)
; that calls KEYSCAN_WAIT and stores ACC/Carry into real user RAM
; (0x4100/0x4101 -- NOT the 0x8000+ data window, which pc1500emu models as
; permanently unwritable, see that file's header comment), confirmed on a
; live pc1500emu instance with the user pressing each key in turn.
; KEY_BREAK is separately confirmed via KEYSCAN_WAIT's own documented
; Carry=1 behavior, not needed here.
KEY_ENTER .equ 0x0D  ; confirmed live
KEY_CL    .equ 0x18  ; confirmed live
KEY_UP    .equ 0x0B  ; confirmed live
KEY_DOWN  .equ 0x0A  ; confirmed live
KEY_OFF   .equ 0x0F  ; the OFF key (ROM1 FE8DH, its matrix index 8DH)
KEY_Y     .equ 0x59  ; ASCII 'Y' -- NOT YET independently confirmed live like
                      ; the codes above; letter keys are assumed to return
                      ; their plain uppercase ASCII code from KEYSCAN_WAIT
                      ; (matching typed-text tokenization elsewhere), but
                      ; verify against a real keypress before trusting this
                      ; for anything destructive if it hasn't been checked yet
KEY_L     .equ 0x4C  ; ASCII 'L' -- same not-yet-independently-confirmed
                      ; caveat as KEY_Y above

; Base ROM system subroutines (PC-2 Assembly Language manual / known_symbols.cpp),
; called via SJP like any other subroutine.
KEYSCAN_WAIT     .equ 0xE243  ; scan keyboard, block until a key is down; ACC=key code, Carry=1 only for BREAK
DISP_N_CHARS0    .equ 0xED3B  ; output XL chars from (U) to LCD starting at cursor 0
; DISP_N_CHARS (0xED00) -- output ACC chars from (U) to LCD from the
; *current* cursor position, per the PC-2 manual's one-line summary. NOT
; safe as a general-purpose blitter: confirmed via real ROM1.BIN
; disassembly that it compares its own read pointer's low byte against
; 0x787B every iteration and can branch into the BASIC line editor's own
; cursor-blink handling when it matches -- it's coupled to the input-line
; editor's context, not independent of it. Produced garbled output live
; when used from SLS to print from a data-window address. Left defined
; for reference/future real use (e.g. genuinely continuing a line-editor
; echo) but don't reach for it as "DISP_N_CHARS0 but mid-line" again.
DISP_N_CHARS     .equ 0xED00
