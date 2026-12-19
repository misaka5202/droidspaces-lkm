#!/usr/bin/env python3
"""Produce a single-binary candidate set: one KMI's build retargeted to others.

Given the modules built for one KMI, rewrite each module's vermagic to a
target KMI's string and neutralize __versions, so the same code can be tried
on a different kernel. The rewrite is only possible when the target string fits
the field the build reserved (see tools/rewrite_ko.py), which makes the choice
of canonical KMI a measurable question rather than a guess:

  - android13-5.15 reserves the longest field (80 bytes), so it can hold the
    5.10 (57), the 6.1 (56) and its own string;
  - android14-6.1 reserves 56 bytes, which already cannot hold the 5.10
    string (57) with `modversions` in it, but can hold it without.

The vermagic is written verbatim: the loader compares it byte for byte,
including the `modversions` token when the target kernel was built with
CONFIG_MODVERSIONS. Dropping __versions (--drop-modversions) removes the CRC
table, not the token -- a module without __versions still has to carry the
kernel's exact vermagic, otherwise it is rejected before any symbol check.

Usage:
  make_single_binary.py --src-dir ko/android14-6.1 \\
      --vermagic '5.10.252-dirty SMP preempt mod_unload aarch64' --out /tmp/single
  make_single_binary.py --src-dir ko/android14-6.1 --vermagic-from ko/android12-5.10 \\
      --drop-modversions --out /tmp/single --dry-run
"""

import argparse
import glob
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rewrite_ko import Elf, KoError, load  # noqa: E402

# Modules that are not shipped (debug copies, CI-only probes, lite builds).
SKIP_SUFFIXES = ("-lite",)
SKIP_NAMES = {"abi_probe", "kprobe_probe"}


def target_vermagic(args):
    if args.vermagic:
        return args.vermagic
    kos = sorted(glob.glob(os.path.join(args.vermagic_from, "*.ko")))
    if not kos:
        raise KoError(f"no .ko in {args.vermagic_from} to read a vermagic from")
    return load(kos[0]).vermagic()


def module_name(path):
    base = os.path.basename(path)[:-3]  # .ko
    for kmi in ("android14-6.1", "android13-5.15", "android12-5.10",
                "android12-5.4", "android11-5.4", "android15-6.6"):
        if base.endswith("-" + kmi):
            return base[:-len(kmi) - 1]
    return base


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--src-dir", required=True, help="directory of .ko built for one KMI")
    ap.add_argument("--vermagic", help="target vermagic string")
    ap.add_argument("--vermagic-from", help="take the target vermagic from any .ko here")
    ap.add_argument("--drop-modversions", action="store_true",
                    help="drop the __versions section (the vermagic stays verbatim)")
    ap.add_argument("--out", required=True, help="output directory")
    ap.add_argument("--dry-run", action="store_true", help="only report what would happen")
    a = ap.parse_args(argv)
    if not (a.vermagic or a.vermagic_from):
        ap.error("pass --vermagic or --vermagic-from")

    try:
        target = target_vermagic(a)
    except KoError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    print(f"target vermagic ({len(target)} bytes): {target}")

    kos = sorted(glob.glob(os.path.join(a.src_dir, "*.ko")))
    if not kos:
        print(f"error: no .ko in {a.src_dir}", file=sys.stderr)
        return 1
    if not a.dry_run:
        os.makedirs(a.out, exist_ok=True)

    ok = fail = 0
    for ko in kos:
        name = module_name(ko)
        if name in SKIP_NAMES or any(name.endswith(s) for s in SKIP_SUFFIXES):
            continue
        try:
            elf = load(ko)
            old = elf.vermagic() or ""
            field = elf.vermagic_location()[1]
            if len(target) > len(old):
                raise KoError(f"target does not fit: field {len(old)} bytes, "
                              f"target {len(target)} (built {old!r})")
            elf.set_vermagic(target)
            elf.drop_versions()
            if not a.dry_run:
                elf.write(os.path.join(a.out, os.path.basename(ko)))
            print(f"  [OK]   {name:<15} {len(old):>2} -> {len(target):>2} bytes")
            ok += 1
        except KoError as e:
            print(f"  [FAIL] {name:<15} {e}")
            fail += 1
    print(f"{ok} rewritten, {fail} refused")
    return 0 if fail == 0 else 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
