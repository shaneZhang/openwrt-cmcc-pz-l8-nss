#!/usr/bin/env python3
"""Build PZ-L8 U-Boot web recovery FITs. See docs/RECOVERY.md.

The normal FIT requires an existing single 110 MiB layout. Supplying the
approved MIBIB explicitly requests a factory A/B conversion. Losing power
during conversion can brick the board. Never infer the layout from UBI size.
"""
import argparse
import glob
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

PEB = 0x20000
PAGE = 0x800
DATA = 2 * PAGE
ROOTFS_OFF = 0x900000
ROOTFS_LEN = 0x6E00000
MIBIB_OFF = 0x80000
MIBIB_LEN = 0x80000
MIBIB_SHA256 = "82f7685461086b6256068eb039add3aa56c37bfee78bae266c8c757f980090e2"
APPROVED = Path(__file__).resolve().with_name("pz-l8-116m-mibib.bin")
LIMIT = 0x2000000  # upload at 0x44000000, scratch starts at 0x46000000
LAYOUT = 0x46000000
TABLE = 0x46100000
VERIFY = 0x46200000
LOAD = 0x48000000
READBACK = LOAD + LIMIT


def check(condition, message):
    if not condition:
        raise ValueError(message)


def check_crc(record):
    return zlib.crc32(record[:-4]) ^ 0xffffffff == int.from_bytes(record[-4:], "big")


def validate_ubi(data):
    """Check the PZ-L8 ubinize geometry, redundant volume tables and data LEBs."""
    check(0 < len(data) <= min(ROOTFS_LEN, LIMIT) and len(data) % PEB == 0,
          "empty, oversized or unaligned UBI")
    table = None
    blocks = {0: [], 1: [], 2: []}
    for i in range(len(data) // PEB):
        block = memoryview(data)[i * PEB:(i + 1) * PEB]
        ec, vid = block[:64], block[PAGE:PAGE + 64]
        check(ec[:5] == b"UBI#\x01" and check_crc(ec) and
              struct.unpack_from(">II", ec, 16) == (PAGE, DATA) and
              ec[24:28] == data[24:28], f"bad UBI EC header at block {i}")
        check(vid[:6] == b"UBI!\x01\x01" and check_crc(vid),
              f"bad UBI VID header at block {i}")
        vol, lnum = struct.unpack_from(">II", vid, 8)
        if i < 2:
            check((vol, lnum) == (0x7fffefff, i), "missing UBI layout volume")
            copy = block[DATA:DATA + 128 * 172]
            check(table is None or copy == table, "inconsistent UBI layout copies")
            table = copy
        else:
            check(vol in blocks and lnum == len(blocks[vol]), "invalid UBI volume or LEB order")
            blocks[vol].append(block[DATA:])
    check(table is not None and len(data) >= 4 * PEB, "incomplete UBI")
    reserved = 2
    for i in range(128):
        record = table[i * 172:(i + 1) * 172]
        check(check_crc(record), f"bad UBI volume table CRC at entry {i}")
        count, alignment, padding, kind, update, length = struct.unpack_from(">IIIBBH", record)
        if i not in blocks:
            check(count == 0, "unexpected UBI volume")
            continue
        name = (b"kernel", b"rootfs", b"rootfs_data")[i]
        check((alignment, padding, kind, update) == (1, 0, 1, 0) and
              length == len(name) and record[16:16 + length] == name and
              count >= max(1, len(blocks[i])), f"invalid {name!r} volume")
        reserved += count
    check(reserved * PEB <= ROOTFS_LEN, "volumes exceed rootfs partition")
    for vol, magic, fmt, offset in [(0, b"\xd0\x0d\xfe\xed", ">I", 4), (1, b"hsqs", "<Q", 40)]:
        parts = blocks[vol]
        check(parts and parts[0][:4] == magic, "missing kernel FIT or SquashFS")
        size, = struct.unpack_from(fmt, parts[0], offset)
        check(0 < size <= len(parts) * (PEB - DATA), "truncated kernel or rootfs")


def layout_guard(mibib, convert):
    # First two erase blocks hold redundant SMEM partition tables. Compare
    # name, offset and size as well as the boot-chain entries and entry count.
    table = bytearray(mibib[PAGE:PAGE + 16 + 16 * 28])
    check(table == mibib[PEB + PAGE:PEB + PAGE + len(table)] and
          struct.unpack_from("<II", table, len(table) - 12) ==
          (ROOTFS_OFF // PEB, ROOTFS_LEN // PEB), "unexpected board layout")
    if convert:
        struct.pack_into("<I", table, 12, 17)
        struct.pack_into("<I", table, len(table) - 8, 58 * 8)
        table.extend(struct.pack("<16sII", b"rootfs_1", 0x4300000 // PEB, 58 * 8))
    return bytes(table)


def flash_script(size, layout_size, convert):
    # imxtract verifies the FIT subimage hashes. Every read, comparison and
    # extraction needed for preflight precedes the first destructive command.
    commands = ["setenv verify yes", "nand device 0",
                f"imxtract $imgaddr rootfs {LOAD:#x}",
                f"imxtract $imgaddr layout {LAYOUT:#x}"]
    if convert:
        commands.append(f"imxtract $imgaddr mibib {TABLE:#x}")
    commands.append(f"nand read {VERIFY:#x} {MIBIB_OFF:#x} {MIBIB_LEN:#x}")
    for start in [PAGE, PEB + PAGE]:
        commands.append(f"cmp.b {LAYOUT:#x} {VERIFY + start:#x} {layout_size:#x}")
    if convert:
        commands.extend([f"nand erase {MIBIB_OFF:#x} {MIBIB_LEN:#x}",
                         f"nand write {TABLE:#x} {MIBIB_OFF:#x} {MIBIB_LEN:#x}",
                         f"nand read {VERIFY:#x} {MIBIB_OFF:#x} {MIBIB_LEN:#x}",
                         f"cmp.b {TABLE:#x} {VERIFY:#x} {MIBIB_LEN:#x}"])
    commands.extend([f"nand erase {ROOTFS_OFF:#x} {ROOTFS_LEN:#x}",
                     f"nand write {LOAD:#x} {ROOTFS_OFF:#x} {size:#x}",
                     f"nand read {READBACK:#x} {ROOTFS_OFF:#x} {size:#x}",
                     f"cmp.b {LOAD:#x} {READBACK:#x} {size:#x}"])
    return "".join(line + " || exit 1\n" for line in commands) + "echo verified, resetting\nreset\n"


def tools():
    ow = Path(os.environ.get("OW", ".")).resolve()
    host = ow / "staging_dir/host/bin"
    mkimage = os.environ.get("MKIMAGE") or shutil.which("mkimage", path=str(host)) or shutil.which("mkimage")
    dtc = sorted(glob.glob(str(ow / "build_dir/target-*/linux-*/linux-*/scripts/dtc/dtc")))
    env = os.environ.copy()
    dtcdir = env.get("DTCDIR") or (Path(dtc[0]).parent if dtc else host)
    env["PATH"] = str(Path(dtcdir).resolve()) + os.pathsep + env["PATH"]
    check(mkimage and shutil.which("dtc", path=env["PATH"]), "install u-boot-tools and device-tree-compiler")
    return str(Path(shutil.which(mkimage) or mkimage).resolve()), env


def build(ubi, output, mibib=None):
    check(not output.is_symlink() and output.resolve() not in
          {ubi.resolve(), APPROVED, mibib.resolve() if mibib else None}, "invalid output path")
    check(ubi.stat().st_size <= LIMIT, "UBI exceeds web recovery limit")
    data = ubi.read_bytes()
    validate_ubi(data)
    source = mibib or APPROVED
    check(source.stat().st_size == MIBIB_LEN, "invalid MIBIB length")
    table = source.read_bytes()
    check(hashlib.sha256(table).hexdigest() == MIBIB_SHA256, "unrecognized MIBIB")
    layout = layout_guard(table, bool(mibib))
    script = flash_script(len(data), len(layout), bool(mibib))
    images = {"rootfs": data, "layout": layout}
    if mibib:
        images["mibib"] = table
    images["script"] = script.encode()
    mkimage, env = tools()
    # Stage validated bytes under fixed, private names. Never interpolate a
    # caller-supplied path in DTS. Publish only a complete, size-checked FIT.
    with tempfile.TemporaryDirectory(dir=output.resolve().parent) as directory:
        work = Path(directory)
        its = '/dts-v1/;\n/ { description = "CMCC PZ-L8 recovery"; #address-cells = <1>; images {\n'
        for name, content in images.items():
            (work / name).write_bytes(content)
            kind = "script" if name == "script" else "firmware"
            its += f'''{name} {{
    description = "{name}";
    data = /incbin/("{name}");
    type = "{kind}";
    arch = "arm64";
    os = "linux";
    compression = "none";
    hash-1 {{ algo = "crc32"; }};
}};
'''
        (work / "recovery.its").write_text(its + "}; };\n")
        subprocess.run([mkimage, "-f", "recovery.its", "out.fit"], cwd=work, env=env, check=True)
        fit = work / "out.fit"
        check(0 < fit.stat().st_size <= LIMIT, "FIT exceeds U-Boot 32 MiB limit")
        fit.replace(output)
    print(script, end="")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ubi", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("mibib", type=Path, nargs="?")
    try:
        build(**vars(parser.parse_args()))
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        sys.exit(f"mkrecovery: {exc}")
