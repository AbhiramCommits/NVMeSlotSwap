#!/usr/bin/env python3
"""Check a run of qemu/run.sh from outside the guest and write its results.

The last run's data is read from the raw disk image that QEMU wrote: every block must hold its own
address and a valid pattern, and the versions must add up to the writes that the driver counted.
"""
import json
import struct
import sys
from pathlib import Path

M = (1 << 64) - 1
STRIDE = 0x9E3779B97F4A7C15
BLOCK = 4096


def mix64(x):
    x = (x + STRIDE) & M
    x = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & M
    x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & M
    return x ^ (x >> 31)


def check_image(path, seed, writes_completed):
    data = Path(path).read_bytes()
    blocks = len(data) // BLOCK
    bad = versions = 0
    for lba in range(blocks):
        words = struct.unpack_from("<512Q", data, lba * BLOCK)
        version = words[1]
        base = mix64(mix64(lba) ^ (seed << 32) ^ version)
        want = (lba, version, *((base + i * STRIDE) & M for i in range(2, 512)))
        bad += words != want
        if lba % 2 == 0:
            versions += version
        elif version != struct.unpack_from("<Q", data, (lba - 1) * BLOCK + 8)[0]:
            bad += 1  # both blocks of a write carry the same version
    # Version 1 is the first fill; every later write adds one.
    return {"blocks": blocks, "bad_blocks": bad, "writes_in_image": versions - blocks // 2,
            "writes_completed": writes_completed}


def main():
    log, image, out, accelerator, qemu = sys.argv[1:]
    text = Path(log).read_text(errors="replace")
    runs = {}
    for line in text.splitlines():
        if line.startswith("RESULT "):
            _, name, data = line.split(" ", 2)
            last = json.loads(data)
            runs.setdefault(name, []).append(last)
    if "guest: passed" not in text:
        sys.exit("the guest did not finish its tests")
    check = check_image(image, last["config"]["seed"], last["writes_completed"])
    print("disk image:", check)
    Path(out).write_text(json.dumps(
        {"qemu": qemu, "accelerator": accelerator, "image_check": check, "runs": runs}, indent=1) + "\n")
    if check["bad_blocks"] or check["writes_in_image"] != check["writes_completed"]:
        sys.exit("the disk image does not match what the driver wrote")


if __name__ == "__main__":
    main()
