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
                       slot being debugged. Each carries a start-address
                       record (type 05) with the boot stage's reset vector, so
                       a debug session starts in the boot stage, as the unit
                       does.

Checks that fail the build:
  - a hex with no end-of-file record (a file cut short);
  - an image too short to hold its header;
  - the slot B build differing from the slot A build by anything but the slot
    offset (0x1F8000) in a word: the two are meant to be the same objects
    linked twice, so a link flag changed for one and not the other shows here;
  - with --boot-hashes, a boot stage whose bytes differ from the hash recorded
    for its BOOT_STAGE_VERSION (CI only: a local toolchain may compile it
    differently). Units updated over USB or Bluetooth keep the boot stage they
    have, so one version must mean one boot stage.

The header layout and the CRC rule are in that document, section 3: the
standard CRC-32 (zlib) over the whole image, with the header's CRC field
counted as FF FF FF FF. Gaps inside an image are filled with 0xFF, which is
what erased flash reads.

Standard library only. Run by the firmware project's build
(LogAndStream_Shimmer3R/makefile.targets) and by the CI workflows.
"""

import argparse
import hashlib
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
HEADER_SIZE = 32
HEADER_MAGIC = 0x46523353  # "S3RF"
LENGTH_FIELD = HEADER_OFFSET + 12
CRC_FIELD = HEADER_OFFSET + 16
LINK_FIELD = HEADER_OFFSET + 20
SLOT_OFFSET = SLOT_B_ADDR - SLOT_A_ADDR  # 0x1F8000
BOOT_VERSION_OFFSET = 0x40  # "BOOT", then the version (FWU_BOOT_VERSION_ADDR)
BOOT_VERSION_MAGIC = 0x544F4F42


class ImageError(Exception):
    pass


def read_hex(path):
    """Intel HEX -> {address: byte}"""
    data = {}
    base = 0
    eof = False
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
            eof = True
            break
        elif rtype == 0x02:
            base = ((payload[0] << 8) | payload[1]) << 4
        elif rtype == 0x04:
            base = ((payload[0] << 8) | payload[1]) << 16
        elif rtype in (0x03, 0x05):
            pass  # start address: not needed
        else:
            raise ImageError(f"{path}:{lineno}: record type {rtype:#x}")
    if not eof:
        raise ImageError(f"{path}: no end-of-file record (a file cut short?)")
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
    if len(image) < HEADER_OFFSET + HEADER_SIZE:
        raise ImageError(f"{what} is {len(image)} bytes, too short to hold its header "
                         f"(at +{HEADER_OFFSET:#x}, {HEADER_SIZE} bytes)")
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


def check_slot_builds(app_a, app_b):
    """The slot B build must be the slot A build with addresses moved by
    SLOT_OFFSET: every 32-bit word the same or larger by exactly that, the
    header's CRC field aside (stamped separately)."""
    if len(app_a) != len(app_b):
        raise ImageError(f"the slot A build is {len(app_a)} bytes and the slot B build "
                         f"{len(app_b)}: they should be the same objects linked twice")
    bad = []
    for off in range(0, len(app_a), 4):
        if off == CRC_FIELD:
            continue
        a, = struct.unpack_from("<I", app_a, off)
        b, = struct.unpack_from("<I", app_b, off)
        if a != b and (a + SLOT_OFFSET) & 0xFFFFFFFF != b:
            bad.append(off)
    if bad:
        shown = ", ".join(f"+{o:#x}" for o in bad[:8])
        raise ImageError(f"the slot B build differs from the slot A build by more than "
                         f"the slot offset at {len(bad)} words ({shown}): check the slot B "
                         f"link flags in makefile.targets against the project's")


def check_boot_hash(boot, hashes_path):
    magic, version = struct.unpack_from("<II", boot, BOOT_VERSION_OFFSET)
    if magic != BOOT_VERSION_MAGIC:
        raise ImageError(f"the boot stage has no version marker at +{BOOT_VERSION_OFFSET:#x}")
    digest = hashlib.sha256(bytes(boot)).hexdigest()
    pinned = {}
    for line in Path(hashes_path).read_text(encoding="ascii").splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            v, h = line.split()
            if int(v) in pinned:
                raise ImageError(f"{hashes_path}: boot stage version {v} is listed twice")
            pinned[int(v)] = h.lower()
    if version not in pinned:
        raise ImageError(f"boot stage version {version} has no hash in {hashes_path}: "
                         f"once this boot stage is final, add the line \"{version} {digest}\"")
    if pinned[version] != digest:
        raise ImageError(f"the boot stage differs from the one recorded for version {version} "
                         f"({digest}, recorded {pinned[version]}): a boot stage that changes "
                         f"needs a new BOOT_STAGE_VERSION (boot_main.c) and a new line in "
                         f"{hashes_path}")
    return version, digest


def write_hex(path, blocks, entry=None):
    """blocks: [(address, bytes)], in address order -> Intel HEX, 16 bytes a
    record; entry: the execution start address (record type 05), if any"""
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
    if entry is not None:
        rec(0, 0x05, struct.pack(">I", entry))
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
    ap.add_argument("--boot-hashes",
                    help="file of '<boot stage version> <sha256>' lines the boot stage "
                         "must match (CI)")
    args = ap.parse_args()

    try:
        app_a = to_block(read_hex(args.app_a), SLOT_A_ADDR, IMAGE_MAX, "the slot A build")
        app_b = to_block(read_hex(args.app_b), SLOT_B_ADDR, IMAGE_MAX, "the slot B build")
        boot = to_block(read_hex(args.boot), BOOT_ADDR, BOOT_MAX, "the boot stage")
        check_slot_builds(app_a, app_b)
        crc_a = stamp(app_a, SLOT_A_ADDR, "the slot A build")
        crc_b = stamp(app_b, SLOT_B_ADDR, "the slot B build")
        boot_note = ""
        if args.boot_hashes:
            version, digest = check_boot_hash(boot, args.boot_hashes)
            boot_note = f", version {version}, SHA-256 {digest} as recorded"
    except ImageError as e:
        print(f"fwu_make_images: {e}", file=sys.stderr)
        return 1

    out = Path(args.out_dir)
    combined = out / f"{args.name}_combined.hex"
    write_hex(combined, [(BOOT_ADDR, boot), (SLOT_A_ADDR, app_a), (SLOT_B_ADDR, app_b)])
    if args.debug_images:
        spoil = bytes(16)  # SP and reset vector 0: the boot stage starts nothing there
        boot_reset, = struct.unpack_from("<I", boot, 4)  # the boot stage's reset vector
        write_hex(out / f"{args.name}_debug_slotA.hex",
                  [(BOOT_ADDR, boot), (SLOT_A_ADDR, app_a), (SLOT_B_ADDR, spoil)], boot_reset)
        write_hex(out / f"{args.name}_debug_slotB.hex",
                  [(BOOT_ADDR, boot), (SLOT_A_ADDR, spoil), (SLOT_B_ADDR, app_b)], boot_reset)
    print(f"fwu_make_images: boot stage {len(boot)} of {BOOT_MAX} bytes{boot_note}")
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
