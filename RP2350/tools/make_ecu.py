#!/usr/bin/env python3
"""make_ecu.py -- writes ECUPDATE's update file (RP2350/fw_update.h): a
64-byte header, then the firmware image exactly as the build's .bin has it.
CMakeLists.txt runs it after each build of the firmware.

The version is the one ECVER shows: the "LH5801 Expansion Card x.yy" text
in the module ROM's source (rom.asm), so there is one place to change it.

Usage: make_ecu.py IMAGE.bin BOARD ROM_ASM OUT.ECU
  BOARD: pico2w, plusw or card (fw_update.h FW_BOARD_*)
"""

import re
import struct
import sys
import zlib

BOARDS = {"pico2w": 1, "plusw": 2, "card": 3}
MAGIC = b"PC15ECU\x1a"
FORMAT = 1
HEADER_SIZE = 64


def version_from_rom(path):
    with open(path, encoding="latin-1") as f:
        m = re.search(r'"LH5801 Expansion Card ([0-9][0-9A-Za-z.]*)"', f.read())
    if not m:
        sys.exit(f"make_ecu.py: no ECVER text in {path}")
    v = m.group(1)
    if len(v) > 8:
        sys.exit(f"make_ecu.py: version {v!r} is longer than 8 characters")
    return v


def main():
    if len(sys.argv) != 5 or sys.argv[2] not in BOARDS:
        sys.exit(__doc__)
    image_path, board, rom_asm, out_path = sys.argv[1:]
    with open(image_path, "rb") as f:
        image = f.read()
    version = version_from_rom(rom_asm)
    head = MAGIC + struct.pack("<HHB3x8sII28x", FORMAT, HEADER_SIZE, BOARDS[board],
                               version.encode("ascii"), len(image), zlib.crc32(image))
    head += struct.pack("<I", zlib.crc32(head))
    assert len(head) == HEADER_SIZE
    with open(out_path, "wb") as f:
        f.write(head + image)
    print(f"make_ecu.py: {out_path}: {board} FW {version}, {len(image)} bytes")


if __name__ == "__main__":
    main()
