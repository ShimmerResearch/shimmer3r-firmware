#!/usr/bin/env python3
"""DEV-699: make the Shimmer3R release images from a build.

Takes the firmware's .hex (linked at 0x08008000) and the boot stage's .hex
(linked at 0x08000000), and writes:

  <name>_update.hex    the firmware alone, with its image header stamped:
                       length and CRC-32. What an update sends.
  <name>_combined.hex  the boot stage and the stamped firmware. What the dock,
                       ST's DFU, the factory and a debug session flash.

The header layout and the CRC rule are in log-and-stream-common
docs/SHIMMER3R_FIRMWARE_UPDATE.md section 3: the standard CRC-32 (zlib) over the
whole image, with the header's CRC field counted as FF FF FF FF. Gaps inside
the image are filled with 0xFF, which is what erased flash reads.

Standard library only. Run by the firmware project's build
(LogAndStream_Shimmer3R/makefile.targets) and by the CI workflows.
"""

import argparse
import struct
import sys
import zlib
from pathlib import Path

APP_ADDR = 0x08008000
APP_MAX = 1000 * 1024
BOOT_ADDR = 0x08000000
BOOT_MAX = 32 * 1024
HEADER_OFFSET = 0x400
HEADER_MAGIC = 0x46523353  # "S3RF"
LENGTH_FIELD = HEADER_OFFSET + 12
CRC_FIELD = HEADER_OFFSET + 16


class ImageError(Exception):
    pass


def read_hex(path):
    """Intel HEX -> {address: byte}"""
    data = {}
    base = 0
    for lineno, line in enumerate(Path(path).read_text(encoding="ascii").splitlines(), 1):
        line = line.strip()
        if not line:
            continue
        if not line.startswith(":"):
            raise ImageError(f"{path}:{lineno}: not an Intel HEX record")
        raw = bytes.fromhex(line[1:])
        count, addr, rtype = raw[0], (raw[1] << 8) | raw[2], raw[3]
        payload = raw[4:4 + count]
        if (sum(raw) & 0xFF) != 0:
            raise ImageError(f"{path}:{lineno}: bad checksum")
        if rtype == 0x00:
            for i, b in enumerate(payload):
                data[base + addr + i] = b
        elif rtype == 0x01:
            break
        elif rtype == 0x02:
            base = ((payload[0] << 8) | payload[1]) << 4
        elif rtype == 0x04:
            base = ((payload[0] << 8) | payload[1]) << 16
        elif rtype in (0x03, 0x05):
            pass  # start address: not needed
        else:
            raise ImageError(f"{path}:{lineno}: record type {rtype:#x}")
    if not data:
        raise ImageError(f"{path}: no data")
    return data


def to_block(data, start, limit, what):
    lo, hi = min(data), max(data)
    if lo != start:
        raise ImageError(f"{what} starts at {lo:#010x}, expected {start:#010x}")
    length = (hi - lo + 1 + 15) & ~15
    if length > limit:
        raise ImageError(f"{what} is {length} bytes, the limit is {limit}")
    block = bytearray(b"\xff" * length)
    for a, b in data.items():
        block[a - start] = b
    return block


def stamp(app):
    magic, = struct.unpack_from("<I", app, HEADER_OFFSET)
    if magic != HEADER_MAGIC:
        raise ImageError(f"no image header at +{HEADER_OFFSET:#x} (magic {magic:#010x})")
    struct.pack_into("<I", app, LENGTH_FIELD, len(app))
    struct.pack_into("<I", app, CRC_FIELD, 0xFFFFFFFF)
    crc = zlib.crc32(app) & 0xFFFFFFFF
    struct.pack_into("<I", app, CRC_FIELD, crc)
    return crc


def write_hex(path, blocks):
    """blocks: [(address, bytes)] -> Intel HEX, 16 bytes a record"""
    lines = []

    def rec(addr16, rtype, payload):
        raw = bytes([len(payload), addr16 >> 8, addr16 & 0xFF, rtype]) + payload
        lines.append(":" + (raw + bytes([(-sum(raw)) & 0xFF])).hex().upper())

    upper = None
    for start, block in blocks:
        for off in range(0, len(block), 16):
            addr = start + off
            if addr >> 16 != upper:
                upper = addr >> 16
                rec(0, 0x04, struct.pack(">H", upper))
            rec(addr & 0xFFFF, 0x00, bytes(block[off:off + 16]))
    rec(0, 0x01, b"")
    Path(path).write_text("\n".join(lines) + "\n", encoding="ascii")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--app", required=True, help="firmware .hex, linked at 0x08008000")
    ap.add_argument("--boot", required=True, help="boot stage .hex, linked at 0x08000000")
    ap.add_argument("--out-dir", default=".")
    ap.add_argument("--name", default="LogAndStream_Shimmer3R")
    args = ap.parse_args()

    try:
        app = to_block(read_hex(args.app), APP_ADDR, APP_MAX, "the firmware")
        boot = to_block(read_hex(args.boot), BOOT_ADDR, BOOT_MAX, "the boot stage")
        crc = stamp(app)
    except ImageError as e:
        print(f"fwu_make_images: {e}", file=sys.stderr)
        return 1

    out = Path(args.out_dir)
    update = out / f"{args.name}_update.hex"
    combined = out / f"{args.name}_combined.hex"
    write_hex(update, [(APP_ADDR, app)])
    write_hex(combined, [(BOOT_ADDR, boot), (APP_ADDR, app)])
    print(f"fwu_make_images: boot stage {len(boot)} of {BOOT_MAX} bytes; "
          f"firmware {len(app)} of {APP_MAX} bytes, CRC-32 {crc:#010x}")
    print(f"fwu_make_images: wrote {update.name} and {combined.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
