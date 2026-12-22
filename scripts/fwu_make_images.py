#!/usr/bin/env python3
"""DEV-699: make the Shimmer3R release images from a build.

Takes the firmware's .hex (linked at 0x08008000) and the boot stage's .hex
(linked at 0x08000000), and writes:

  <name>_update.hex    the firmware alone, with its image header stamped:
                       length and CRC-32. What an update sends.
  <name>_combined.hex  the boot stage and the stamped firmware. What the dock,
                       ST's DFU, the factory and a debug session flash.

Both images carry a start-address record (type 05) with the boot stage's
reset vector, so a debug session or a programmer's "start" that honours it
starts in the boot stage, as the unit does, never in the firmware past it.

Checks that fail the build:
  - a hex with no end-of-file record (a file cut short), anything after it, a
    record shorter than its own byte count, or two records that give one
    address different bytes;
  - with --app-elf / --boot-elf, a hex whose bytes are not exactly the .elf's
    loadable bytes (a record missing, a tail cut at a record boundary);
  - an image too short to hold its header, a header with the wrong magic,
    header version, product or link address, or a stack pointer or reset
    vector the boot stage would refuse;
  - with --boot-hashes, a boot stage whose bytes differ from the hash recorded
    for its BOOT_STAGE_VERSION (CI only: a local toolchain may compile it
    differently), or a version listed twice. Units updated over USB or
    Bluetooth keep the boot stage they have, so one version must mean one boot
    stage.

The header layout and the CRC rule are in log-and-stream-common
docs/SHIMMER3R_FIRMWARE_UPDATE.md section 3: the standard CRC-32 (zlib) over the
whole image, with the header's CRC field counted as FF FF FF FF. Gaps inside
the image are filled with 0xFF, which is what erased flash reads.

Standard library only. Run by the firmware project's build
(LogAndStream_Shimmer3R/makefile.targets) and by the CI workflows.
"""

import argparse
import hashlib
import struct
import sys
import zlib
from pathlib import Path

APP_ADDR = 0x08008000
APP_MAX = 1000 * 1024
BOOT_ADDR = 0x08000000
BOOT_MAX = 32 * 1024
HEADER_OFFSET = 0x400
HEADER_SIZE = 32
HEADER_MAGIC = 0x46523353  # "S3RF"
HEADER_VERSION = 1
PRODUCT_SHIMMER3R = 1
LENGTH_FIELD = HEADER_OFFSET + 12
CRC_FIELD = HEADER_OFFSET + 16
LINK_FIELD = HEADER_OFFSET + 20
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
        try:
            raw = bytes.fromhex(line[1:])
        except ValueError:
            raise ImageError(f"{path}:{lineno}: not hex digits") from None
        if len(raw) < 5:
            raise ImageError(f"{path}:{lineno}: record too short")
        count, addr, rtype = raw[0], (raw[1] << 8) | raw[2], raw[3]
        if len(raw) != count + 5:
            raise ImageError(f"{path}:{lineno}: record holds {len(raw) - 5} bytes, "
                             f"its count says {count}")
        payload = raw[4:4 + count]
        if (sum(raw) & 0xFF) != 0:
            raise ImageError(f"{path}:{lineno}: bad checksum")
        if eof:
            raise ImageError(f"{path}:{lineno}: a record after the end-of-file record")
        if rtype == 0x00:
            for i, b in enumerate(payload):
                a = base + addr + i
                if a in data and data[a] != b:
                    raise ImageError(f"{path}:{lineno}: {a:#010x} given two different bytes")
                data[a] = b
        elif rtype == 0x01:
            eof = True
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


def elf_load_bytes(path):
    """ELF32 little-endian -> {address: byte} of every byte objcopy -O ihex
    writes: each allocated section with contents, at its load address (its
    place in a loadable segment). Padding between sections is not written."""
    raw = Path(path).read_bytes()
    if raw[:4] != b"\x7fELF" or raw[4] != 1 or raw[5] != 1:
        raise ImageError(f"{path}: not a 32-bit little-endian ELF file")
    phoff, shoff = struct.unpack_from("<II", raw, 28)
    phentsize, phnum, shentsize, shnum = struct.unpack_from("<HHHH", raw, 42)
    segments = []
    for i in range(phnum):
        p_type, p_offset, _vaddr, p_paddr, p_filesz = struct.unpack_from("<IIIII", raw, phoff + i * phentsize)
        if p_type == 1 and p_filesz != 0:  # PT_LOAD with bytes in the file
            segments.append((p_offset, p_filesz, p_paddr))
    data = {}
    for i in range(shnum):
        _name, sh_type, sh_flags, _addr, sh_offset, sh_size = struct.unpack_from("<IIIIII", raw, shoff + i * shentsize)
        if sh_type == 8 or not (sh_flags & 0x2) or sh_size == 0:  # NOBITS, or not SHF_ALLOC
            continue
        seg = next((sg for sg in segments if sg[0] <= sh_offset < sg[0] + sg[1]), None)
        if seg is None:
            continue
        lma = seg[2] + (sh_offset - seg[0])
        for j in range(sh_size):
            data[lma + j] = raw[sh_offset + j]
    if not data:
        raise ImageError(f"{path}: no loadable bytes")
    return data


def check_against_elf(data, elf_path, what):
    """The hex holds the .elf's loadable bytes, all of them and nothing else"""
    elf = elf_load_bytes(elf_path)
    missing = sorted(a for a in elf if a not in data)
    if missing:
        raise ImageError(f"{what}: {len(missing)} bytes of {elf_path} are not in the hex, "
                         f"the first at {missing[0]:#010x} (a record missing, or a cut tail)")
    extra = sorted(a for a in data if a not in elf)
    if extra:
        raise ImageError(f"{what}: the hex has {len(extra)} bytes {elf_path} does not, "
                         f"the first at {extra[0]:#010x}")
    differ = sorted(a for a in elf if data[a] != elf[a])
    if differ:
        raise ImageError(f"{what}: the hex differs from {elf_path} at {differ[0]:#010x}")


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
    if len(app) < HEADER_OFFSET + HEADER_SIZE:
        raise ImageError(f"the firmware is {len(app)} bytes, too short to hold its header "
                         f"(at +{HEADER_OFFSET:#x}, {HEADER_SIZE} bytes)")
    magic, hver, product = struct.unpack_from("<IHH", app, HEADER_OFFSET)
    if magic != HEADER_MAGIC:
        raise ImageError(f"no image header at +{HEADER_OFFSET:#x} (magic {magic:#010x})")
    if hver != HEADER_VERSION:
        raise ImageError(f"header version {hver}, expected {HEADER_VERSION}")
    if product != PRODUCT_SHIMMER3R:
        raise ImageError(f"header product {product}, expected {PRODUCT_SHIMMER3R} (Shimmer3R)")
    link, = struct.unpack_from("<I", app, LINK_FIELD)
    if link != APP_ADDR:
        raise ImageError(f"the header says the firmware is linked for {link:#010x}, "
                         f"expected {APP_ADDR:#010x}")
    # what the boot stage and End check before they start or install one
    sp, reset = struct.unpack_from("<II", app, 0)
    if (sp & 0xFF000000) != 0x20000000:
        raise ImageError(f"initial stack pointer {sp:#010x} is not in SRAM")
    if not APP_ADDR <= reset < APP_ADDR + len(app):
        raise ImageError(f"reset vector {reset:#010x} is outside the image")
    struct.pack_into("<I", app, LENGTH_FIELD, len(app))
    struct.pack_into("<I", app, CRC_FIELD, 0xFFFFFFFF)
    crc = zlib.crc32(app) & 0xFFFFFFFF
    struct.pack_into("<I", app, CRC_FIELD, crc)
    return crc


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
                # a later line must never replace a released one
                raise ImageError(f"{hashes_path}: version {v} is listed twice")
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
    """blocks: [(address, bytes)] -> Intel HEX, 16 bytes a record; entry: the
    execution start address (record type 05), if any"""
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
    ap.add_argument("--app", required=True, help="firmware .hex, linked at 0x08008000")
    ap.add_argument("--boot", required=True, help="boot stage .hex, linked at 0x08000000")
    ap.add_argument("--out-dir", default=".")
    ap.add_argument("--name", default="LogAndStream_Shimmer3R")
    ap.add_argument("--app-elf", help="the firmware's .elf: the hex must hold exactly its loadable bytes")
    ap.add_argument("--boot-elf", help="the boot stage's .elf, the same for its hex")
    ap.add_argument("--boot-hashes",
                    help="file of '<boot stage version> <sha256>' lines the boot stage "
                         "must match (CI)")
    args = ap.parse_args()

    try:
        app_data = read_hex(args.app)
        boot_data = read_hex(args.boot)
        if args.app_elf:
            check_against_elf(app_data, args.app_elf, "the firmware")
        if args.boot_elf:
            check_against_elf(boot_data, args.boot_elf, "the boot stage")
        app = to_block(app_data, APP_ADDR, APP_MAX, "the firmware")
        boot = to_block(boot_data, BOOT_ADDR, BOOT_MAX, "the boot stage")
        crc = stamp(app)
        boot_note = ""
        if args.boot_hashes:
            version, digest = check_boot_hash(boot, args.boot_hashes)
            boot_note = f", version {version}, SHA-256 {digest} as recorded"
    except ImageError as e:
        print(f"fwu_make_images: {e}", file=sys.stderr)
        return 1

    out = Path(args.out_dir)
    update = out / f"{args.name}_update.hex"
    combined = out / f"{args.name}_combined.hex"
    boot_reset, = struct.unpack_from("<I", boot, 4)  # the boot stage's reset vector
    # The update image goes only to a unit that has the boot stage, and starts
    # there too: a start at the firmware itself would skip the boot stage's
    # checks, its watchdog and its start count.
    write_hex(update, [(APP_ADDR, app)], boot_reset)
    write_hex(combined, [(BOOT_ADDR, boot), (APP_ADDR, app)], boot_reset)
    print(f"fwu_make_images: boot stage {len(boot)} of {BOOT_MAX} bytes{boot_note}; "
          f"firmware {len(app)} of {APP_MAX} bytes, CRC-32 {crc:#010x}")
    print(f"fwu_make_images: wrote {update.name} and {combined.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
