#!/usr/bin/env python3
"""Tests for fwu_make_images.py (DEV-699): what it refuses, and what it writes.

Standard library only; run by .github/workflows/build-check.yml:

    python3 -m unittest discover -s scripts -p "test_*.py"

Each test builds a small firmware and boot stage in memory, writes them as
Intel HEX (and, where the test needs one, as a minimal ELF file with the same
bytes), breaks them the way a build or a copy could, and checks the tool's
answer.
"""

import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import fwu_make_images as m  # noqa: E402

APP_LEN = 0x800
BOOT_LEN = 0x100


def app_image(product=1, header_version=1, sp=0x20030000, reset=m.APP_ADDR + 0x201):
    img = bytearray((i * 31 + 7) & 0xFF for i in range(APP_LEN))
    struct.pack_into("<II", img, 0, sp, reset)
    hdr = struct.pack("<IHHHBBIII", m.HEADER_MAGIC, header_version, product, 1, 1, 40,
                      0xFFFFFFFF, 0xFFFFFFFF, m.APP_ADDR) + b"\xff" * 8
    img[m.HEADER_OFFSET:m.HEADER_OFFSET + len(hdr)] = hdr
    return img


def boot_image(version=1):
    img = bytearray((i * 13 + 1) & 0xFF for i in range(BOOT_LEN))
    struct.pack_into("<II", img, 0, 0x20008000, m.BOOT_ADDR + 0x81)
    struct.pack_into("<II", img, m.BOOT_VERSION_OFFSET, m.BOOT_VERSION_MAGIC, version)
    return img


def write_elf(path, addr, data):
    """A minimal ELF32 little-endian file: one PT_LOAD segment and one
    allocated PROGBITS section holding data at addr"""
    ehsize, phentsize, shentsize = 52, 32, 40
    phoff = ehsize
    data_off = 0x100
    shoff = data_off + len(data)
    ident = b"\x7fELF" + bytes([1, 1, 1, 0]) + b"\x00" * 8
    eh = ident + struct.pack("<HHIIIIIHHHHHH", 2, 40, 1, addr, phoff, shoff, 0,
                             ehsize, phentsize, 1, shentsize, 2, 0)
    ph = struct.pack("<IIIIIIII", 1, data_off, addr, addr, len(data), len(data), 5, 4)
    null_sh = b"\x00" * shentsize
    sh = struct.pack("<IIIIIIIIII", 0, 1, 0x6, addr, data_off, len(data), 0, 0, 4, 0)
    raw = bytearray(eh + ph)
    raw += b"\x00" * (data_off - len(raw))
    raw += data
    raw += null_sh + sh
    Path(path).write_bytes(bytes(raw))


class Case(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def files(self, app=None, boot=None):
        app = app if app is not None else app_image()
        boot = boot if boot is not None else boot_image()
        m.write_hex(self.dir / "app.hex", [(m.APP_ADDR, app)])
        m.write_hex(self.dir / "boot.hex", [(m.BOOT_ADDR, boot)])
        write_elf(self.dir / "app.elf", m.APP_ADDR, bytes(app))
        write_elf(self.dir / "boot.elf", m.BOOT_ADDR, bytes(boot))
        return app, boot

    def run_tool(self, *extra, elf=True):
        args = [sys.executable, str(HERE / "fwu_make_images.py"),
                "--app", str(self.dir / "app.hex"), "--boot", str(self.dir / "boot.hex"),
                "--out-dir", str(self.dir), "--name", "T"]
        if elf:
            args += ["--app-elf", str(self.dir / "app.elf"), "--boot-elf", str(self.dir / "boot.elf")]
        return subprocess.run(args + list(extra), capture_output=True, text=True)

    def edit_app_hex(self, change):
        p = self.dir / "app.hex"
        lines = p.read_text(encoding="ascii").splitlines()
        p.write_text("\n".join(change(lines)) + "\n", encoding="ascii")

    def refused(self, r, words):
        self.assertNotEqual(r.returncode, 0, r.stdout)
        self.assertIn(words, r.stderr)
        self.assertFalse((self.dir / "T_update.hex").exists())


class Accepts(Case):
    def test_a_good_build_is_stamped_and_both_images_start_in_the_boot_stage(self):
        app, boot = self.files()
        r = self.run_tool()
        self.assertEqual(r.returncode, 0, r.stderr)
        upd = m.read_hex(self.dir / "T_update.hex")
        stamped = m.to_block(upd, m.APP_ADDR, m.APP_MAX, "update")
        length, crc = struct.unpack_from("<II", stamped, m.LENGTH_FIELD)
        self.assertEqual(length, APP_LEN)
        check = bytearray(stamped)
        struct.pack_into("<I", check, m.CRC_FIELD, 0xFFFFFFFF)
        self.assertEqual(crc, zlib.crc32(check) & 0xFFFFFFFF)
        boot_reset = struct.unpack_from("<I", boot, 4)[0]
        for name in ("T_update.hex", "T_combined.hex"):
            starts = [ln for ln in (self.dir / name).read_text().splitlines() if ln[7:9] == "05"]
            self.assertEqual(len(starts), 1, name)
            self.assertEqual(int(starts[0][9:17], 16), boot_reset, name)


class Refuses(Case):
    def test_a_record_missing_from_the_middle(self):
        self.files()
        self.edit_app_hex(lambda ls: ls[:40] + ls[41:])
        self.refused(self.run_tool(), "not in the hex")

    def test_a_tail_cut_at_a_record_boundary(self):
        self.files()
        self.edit_app_hex(lambda ls: ls[:60] + [ls[-1]])
        self.refused(self.run_tool(), "not in the hex")

    def test_a_record_after_the_end_of_file(self):
        self.files()
        self.edit_app_hex(lambda ls: ls + [ls[5]])
        self.refused(self.run_tool(), "after the end-of-file")

    def test_no_end_of_file_record(self):
        self.files()
        self.edit_app_hex(lambda ls: ls[:-1])
        self.refused(self.run_tool(), "no end-of-file")

    def test_bytes_the_elf_does_not_have(self):
        app, _ = self.files()
        write_elf(self.dir / "app.elf", m.APP_ADDR, bytes(app[:APP_LEN - 64]))
        self.refused(self.run_tool(), "does not")

    def test_the_wrong_product(self):
        self.files(app=app_image(product=2))
        self.refused(self.run_tool(), "product")

    def test_the_wrong_header_version(self):
        self.files(app=app_image(header_version=2))
        self.refused(self.run_tool(), "header version")

    def test_a_stack_pointer_outside_sram(self):
        self.files(app=app_image(sp=0x08000000))
        self.refused(self.run_tool(), "stack pointer")

    def test_a_reset_vector_outside_the_image(self):
        self.files(app=app_image(reset=m.APP_ADDR + APP_LEN + 0x101))
        self.refused(self.run_tool(), "reset vector")

    def test_a_boot_stage_version_listed_twice(self):
        _, boot = self.files()
        import hashlib
        digest = hashlib.sha256(bytes(boot)).hexdigest()
        hashes = self.dir / "hashes.txt"
        hashes.write_text(f"1 {digest}\n1 {'0' * 64}\n", encoding="ascii")
        self.refused(self.run_tool("--boot-hashes", str(hashes)), "listed twice")

    def test_a_boot_stage_that_differs_from_its_pinned_hash(self):
        self.files()
        hashes = self.dir / "hashes.txt"
        hashes.write_text(f"1 {'0' * 64}\n", encoding="ascii")
        self.refused(self.run_tool("--boot-hashes", str(hashes)), "differs")


if __name__ == "__main__":
    unittest.main()
