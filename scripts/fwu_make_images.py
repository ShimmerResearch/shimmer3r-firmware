#!/usr/bin/env python3
"""DEV-699: make the Shimmer3R release image from a build (A/B slots).

Takes the firmware's two builds - the same objects linked for slot A
(0x08008000) and for slot B (0x08200000) - and the boot stage's .hex (linked at
0x08000000), stamps each build's image header with its length and CRC-32, and
writes:

  <name>_combined.hex  the boot stage, the slot A build and the slot B build.
                       The one release file. The dock, ST's DFU and the factory
                       flash it whole; an update over USB or Bluetooth sends the
                       part for the slot the unit is not running from
                       (log-and-stream-common docs/SHIMMER3R_FIRMWARE_UPDATE.md
                       section 7.4).
  <name>_debug_slotA.hex, <name>_debug_slotB.hex
                       only with --debug-images (the project's build passes it;
                       the CI workflows do not, so a release never carries
                       them). For the debug launches only: the boot
                       stage and one slot's build, and 16 bytes of zeros over
                       the other slot's vector table, so that slot holds no
                       image the boot stage would start and the unit runs the
                       slot being debugged.

The header layout and the CRC rule are in that document, section 3: the
standard CRC-32 (zlib) over the whole image, with the header's CRC field
counted as FF FF FF FF. Gaps inside an image are filled with 0xFF, which is
what erased flash reads.

Standard library only. Run by the firmware project's build
(LogAndStream_Shimmer3R/makefile.targets) and by the CI workflows.
"""

import argparse
import struct
import sys
import zlib
from pathlib import Path

BOOT_ADDR = 0x08000000
BOOT_MAX = 32 * 1024
SLOT_A_ADDR = 0x08008000
SLOT_B_ADDR = 0x08200000
IMAGE_MAX = 2000 * 1024  # the size of slot B; every image must fit both slots

HEADER_OFFSET = 0x400
HEADER_MAGIC = 0x46523353  # "S3RF"
LENGTH_FIELD = HEADER_OFFSET + 12
CRC_FIELD = HEADER_OFFSET + 16
LINK_FIELD = HEADER_OFFSET + 20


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


def stamp(image, slot_addr, what):
    magic, = struct.unpack_from("<I", image, HEADER_OFFSET)
    if magic != HEADER_MAGIC:
        raise ImageError(f"{what}: no image header at +{HEADER_OFFSET:#x} (magic {magic:#010x})")
    link, = struct.unpack_from("<I", image, LINK_FIELD)
    if link != slot_addr:
        raise ImageError(f"{what}: header says it is linked for {link:#010x}, "
                         f"expected {slot_addr:#010x}")
    struct.pack_into("<I", image, LENGTH_FIELD, len(image))
    struct.pack_into("<I", image, CRC_FIELD, 0xFFFFFFFF)
    crc = zlib.crc32(image) & 0xFFFFFFFF
    struct.pack_into("<I", image, CRC_FIELD, crc)
    return crc


def write_hex(path, blocks):
    """blocks: [(address, bytes)], in address order -> Intel HEX, 16 bytes a record"""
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
    ap.add_argument("--app-a", required=True, help="firmware .hex, linked at 0x08008000")
    ap.add_argument("--app-b", required=True, help="the same firmware, linked at 0x08200000")
    ap.add_argument("--boot", required=True, help="boot stage .hex, linked at 0x08000000")
    ap.add_argument("--out-dir", default=".")
    ap.add_argument("--name", default="LogAndStream_Shimmer3R")
    ap.add_argument("--debug-images", action="store_true",
                    help="also write the two per-slot debug images (never released)")
    args = ap.parse_args()

    try:
        app_a = to_block(read_hex(args.app_a), SLOT_A_ADDR, IMAGE_MAX, "the slot A build")
        app_b = to_block(read_hex(args.app_b), SLOT_B_ADDR, IMAGE_MAX, "the slot B build")
        boot = to_block(read_hex(args.boot), BOOT_ADDR, BOOT_MAX, "the boot stage")
        crc_a = stamp(app_a, SLOT_A_ADDR, "the slot A build")
        crc_b = stamp(app_b, SLOT_B_ADDR, "the slot B build")
    except ImageError as e:
        print(f"fwu_make_images: {e}", file=sys.stderr)
        return 1

    out = Path(args.out_dir)
    combined = out / f"{args.name}_combined.hex"
    write_hex(combined, [(BOOT_ADDR, boot), (SLOT_A_ADDR, app_a), (SLOT_B_ADDR, app_b)])
    if args.debug_images:
        spoil = bytes(16)  # SP and reset vector 0: the boot stage starts nothing there
        write_hex(out / f"{args.name}_debug_slotA.hex",
                  [(BOOT_ADDR, boot), (SLOT_A_ADDR, app_a), (SLOT_B_ADDR, spoil)])
        write_hex(out / f"{args.name}_debug_slotB.hex",
                  [(BOOT_ADDR, boot), (SLOT_A_ADDR, spoil), (SLOT_B_ADDR, app_b)])
    print(f"fwu_make_images: boot stage {len(boot)} of {BOOT_MAX} bytes")
    print(f"fwu_make_images: slot A {len(app_a)} bytes, CRC-32 {crc_a:#010x}; "
          f"slot B {len(app_b)} bytes, CRC-32 {crc_b:#010x}; limit {IMAGE_MAX}")
    if args.debug_images:
        print(f"fwu_make_images: wrote {combined.name}, {args.name}_debug_slotA.hex, "
              f"{args.name}_debug_slotB.hex")
    else:
        print(f"fwu_make_images: wrote {combined.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
