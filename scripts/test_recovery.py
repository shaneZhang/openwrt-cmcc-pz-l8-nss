#!/usr/bin/env python3
"""Check generated PZ-L8 FITs with a real factory UBI; no hardware access."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import mkrecovery as fit


def rejected(fn, *args):
    try:
        fn(*args)
    except ValueError:
        return
    raise AssertionError("invalid input accepted")


def extract(path, index, dest):
    subprocess.run(["dumpimage", "-T", "flat_dt", "-p", str(index), "-o", dest, path],
                   check=True, stdout=subprocess.DEVNULL)
    return Path(dest).read_bytes()


def check_script(script, convert):
    lines = script.splitlines()
    first_erase = next(i for i, line in enumerate(lines) if line.startswith("nand erase"))
    assert all(line.endswith(" || exit 1") for line in lines[:-2])
    assert lines[-1] == "reset" and lines[-3].startswith("cmp.b ")
    assert all(not line.startswith("imxtract") for line in lines[first_erase:])
    assert sum(line.startswith("cmp.b ") for line in lines[:first_erase]) == 2
    assert sum(line.startswith("nand erase") for line in lines) == 1 + convert
    assert sum(line.startswith("nand write") for line in lines) == 1 + convert
    # Execute only shell stand-ins. Fail every operation in turn, checking
    # that no following step or reset happens on any failing path.
    mock = """
step() { ((++n)); echo "$n"; [[ $n != "$fail" ]]; }
setenv() { step; }
nand() { step; }
imxtract() { step; }
cmp.b() { step; }
reset() { echo RESET; }
"""
    for fail in range(len(lines) - 1):
        result = subprocess.run(["bash", "-c", mock + script], capture_output=True, text=True,
                                env={"fail": str(fail), "PATH": os.environ["PATH"]})
        if fail:
            assert result.returncode == 1 and result.stdout.splitlines()[-1] == str(fail)
        else:
            assert result.returncode == 0 and result.stdout.endswith("RESET\n")


def main(ubi):
    data = ubi.read_bytes()
    fit.validate_ubi(data)
    for bad in [b"", b"\0" * fit.PEB, data[:-1], data[:-fit.PEB], data[:2 * fit.PEB]]:
        rejected(fit.validate_ubi, bad)
    for offset in [0, fit.PAGE, fit.DATA, 2 * fit.PEB + fit.DATA]:
        bad = bytearray(data)
        bad[offset] ^= 1
        rejected(fit.validate_ubi, bad)
    table = fit.APPROVED.read_bytes()
    plain = fit.layout_guard(table, False)
    factory = fit.layout_guard(table, True)
    assert plain != factory[:len(plain)]
    assert fit.ROOTFS_OFF + fit.ROOTFS_LEN == 0x7700000 and fit.ROOTFS_LEN == 110 << 20
    with tempfile.TemporaryDirectory() as directory:
        os.chdir(directory)
        source = Path('relative "input".ubi')
        source.write_bytes(data)
        out = Path("test.fit")
        invalid = Path("invalid.bin")
        invalid.write_bytes(bytes(fit.MIBIB_LEN))
        rejected(fit.build, source, out, invalid)
        with invalid.open("wb") as oversized:
            oversized.truncate(fit.LIMIT + 1)
        rejected(fit.build, invalid, out)
        assert not out.exists()
        for convert in (False, True):
            fit.build(source, out, fit.APPROVED if convert else None)
            assert extract(out, 0, "ubi") == data
            assert extract(out, 1, "layout") == (factory if convert else plain)
            if convert:
                assert extract(out, 2, "mibib") == table
            script = extract(out, 2 + convert, "script").decode()
            check_script(script, convert)
    print("PASS UBI and MIBIB rejection, FIT contents, layout guards and all abort paths")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
