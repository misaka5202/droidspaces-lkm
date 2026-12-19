#!/usr/bin/env python3
"""Emit ds_abi_fallback entries from an ABI probe console log.

The probe prints one line per check:

    ABI-BTF struct=task_struct field=pid offset=12672 match=yes

and, on every boot, the DDK compile-time offset of the same check:

    ABI-OFFSET struct=task_struct field=pid offset=12672

The ABI-OFFSET lines are used only when the kernel has no BTF (nothing to
compare against), and then the table is just the DDK's own view of the KMI.
Pass one or more saved console logs of the same KMI and paste the output
into src/abi/fallback.c under the matching table. Any non-matching line
aborts the run, so a table is never generated from a broken probe.
"""
import argparse
import re
import sys

BTF_LINE = re.compile(
    r'ABI-BTF struct=(\w+) field=(\w+) offset=(\d+) match=(\w+)')
OFFSET_LINE = re.compile(
    r'ABI-OFFSET struct=(\w+) field=(\w+) offset=(\d+)$')


def entries(lines):
    order, seen = [], {}
    for line in lines:
        m = BTF_LINE.search(line)
        if not m:
            continue
        strct, field, offset, match = m.groups()
        if match != 'yes':
            sys.exit(f'not a match, refusing: {strct}.{field}')
        key = (strct, field)
        if key not in seen:
            order.append(key)
        elif seen[key] != int(offset):
            sys.exit(f'inconsistent offset for {strct}.{field}')
        seen[key] = int(offset)
    if not order:
        # No BTF on this kernel: fall back to the compile-time offsets.
        for line in lines:
            m = OFFSET_LINE.search(line.rstrip('\r'))
            if not m:
                continue
            strct, field, offset = m.groups()
            key = (strct, field)
            if key not in seen:
                order.append(key)
            elif seen[key] != int(offset):
                sys.exit(f'inconsistent offset for {strct}.{field}')
            seen[key] = int(offset)
    return [(s, f, seen[(s, f)]) for s, f in order]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('logs', nargs='+', help='ABI probe console logs')
    ap.add_argument('--kmi', help='KMI label, printed as a comment')
    args = ap.parse_args()

    lines = []
    for path in args.logs:
        with open(path, encoding='utf-8', errors='replace') as f:
            lines.extend(f.read().splitlines())
    table = entries(lines)
    if not table:
        sys.exit('no ABI-BTF or ABI-OFFSET lines found')
    if args.kmi:
        print(f'/* {args.kmi}: {len(table)} entries */')
    for strct, field, offset in table:
        print(f'\tENTRY({strct}, {field}, {offset}),')


if __name__ == '__main__':
    main()
