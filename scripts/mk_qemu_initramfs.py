#!/usr/bin/env python3
"""Build the initramfs for the QEMU boot smoke test.

Layout inside the archive:
    /init            the freestanding init (scripts/qemu_init.c)
    /mods/*.ko       kernel modules to load, in archive order
    /proc /sys /dev  empty mount points

The archive is newc cpio piped through gzip, which the kernel unpacks itself.
"""

import argparse
import gzip
import os
import stat


def _entry(name, mode, data=b"", ino=1):
    name_z = name.encode() + b"\0"
    fields = (
        ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name_z), 0)
    hdr = b"070701" + b"".join(("%08X" % v).encode() for v in fields)
    out = hdr + name_z
    out += b"\0" * ((4 - len(out) % 4) % 4)
    out += data
    out += b"\0" * ((4 - len(data) % 4) % 4)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--init", required=True)
    ap.add_argument("--mods", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    with open(args.init, "rb") as f:
        init = f.read()

    body = _entry("init", stat.S_IFREG | 0o755, init, ino=2)
    body += _entry("proc", stat.S_IFDIR | 0o755, ino=3)
    body += _entry("sys", stat.S_IFDIR | 0o755, ino=4)
    body += _entry("dev", stat.S_IFDIR | 0o755, ino=5)
    body += _entry("mods", stat.S_IFDIR | 0o755, ino=6)

    ino = 7
    for name in sorted(os.listdir(args.mods)):
        path = os.path.join(args.mods, name)
        if not os.path.isfile(path):
            continue
        with open(path, "rb") as f:
            body += _entry("mods/" + name, stat.S_IFREG | 0o644, f.read(), ino=ino)
        ino += 1

    body += _entry("TRAILER!!!", 0, ino=ino)

    tmp = args.out + ".tmp"
    with gzip.GzipFile(tmp, "wb", mtime=0) as gz:
        gz.write(body)
    os.replace(tmp, args.out)
    print("initramfs: %s (%d bytes, %d entries)" % (args.out, os.path.getsize(args.out), ino - 6))


if __name__ == "__main__":
    main()
