#!/usr/bin/env python3
"""Rewrite a .ko's vermagic and drop its __versions table.

The single-binary plan needs two edits on a module built for one KMI before it
can be loaded on another:

  vermagic      the loader compares it byte for byte with the running
                kernel's; it lives in .modinfo as a NUL-terminated string and
                can be overwritten in place as long as the new string is not
                longer than the old one.
  __versions    one modversion_info per imported symbol, each carrying the
                CRC of the exporting kernel; a CRC mismatch refuses the load.
                The loader only walks section headers, so neutralizing the
                __versions header (type -> SHT_NULL, size -> 0) removes it
                without touching the rest of the file layout.

Nothing else is rewritten: offsets, relocations and the code stay byte for
byte as built, so the result still needs the runtime ABI self-check
(ds_abi sentinels) to prove the target kernel's layout matches.

Usage:
  rewrite_ko.py --print  foo.ko
  rewrite_ko.py --vermagic '5.10.252-dirty SMP preempt mod_unload aarch64' \\
                --drop-versions foo.ko -o foo.single.ko
  rewrite_ko.py --selftest
"""

import argparse
import os
import struct
import sys

SHT_NULL = 0
SHT_PROGBITS = 1
SHF_ALLOC = 2

EM_AARCH64 = 183
ELFCLASS64 = 2
ELFDATA2LSB = 1


class KoError(Exception):
    pass


class Section:
    __slots__ = ("index", "name_off", "type", "flags", "addr", "offset",
                 "size", "link", "info", "addralign", "entsize", "name")

    def __init__(self, index, fields):
        (self.index, self.name_off, self.type, self.flags, self.addr,
         self.offset, self.size, self.link, self.info, self.addralign,
         self.entsize) = (index,) + tuple(fields)
        self.name = ""


class Elf:
    """Minimal ELF64 reader/writer that keeps every byte it does not edit."""

    def __init__(self, data):
        if data[:4] != b"\x7fELF":
            raise KoError("not an ELF file")
        if data[4] != ELFCLASS64 or data[5] != ELFDATA2LSB:
            raise KoError("expected ELF64 little-endian")
        self.data = bytearray(data)
        (self.e_type, self.e_machine, self.e_version, self.e_entry,
         self.e_phoff, self.e_shoff, self.e_flags, self.e_ehsize,
         self.e_phentsize, self.e_phnum, self.e_shentsize, self.e_shnum,
         self.e_shstrndx) = struct.unpack_from("<HHIQQQIHHHHHH", self.data, 16)
        if self.e_machine != EM_AARCH64:
            raise KoError(f"expected aarch64, got e_machine={self.e_machine}")
        if self.e_shoff == 0 or self.e_shnum == 0:
            raise KoError("no section header table")
        self.sections = []
        for i in range(self.e_shnum):
            off = self.e_shoff + i * self.e_shentsize
            fields = struct.unpack_from("<IIQQQQIIQQ", self.data, off)
            self.sections.append(Section(i, fields))
        strtab = self.sections[self.e_shstrndx]
        for s in self.sections:
            end = self.data.find(b"\0", strtab.offset + s.name_off)
            s.name = bytes(self.data[strtab.offset + s.name_off:end]).decode("utf-8", "replace")

    def find(self, name):
        for s in self.sections:
            if s.name == name:
                return s
        return None

    def modinfo(self):
        s = self.find(".modinfo")
        if s is None or s.size == 0:
            raise KoError("no .modinfo section")
        return bytes(self.data[s.offset:s.offset + s.size])

    def entries(self):
        """(key, value, offset_within_modinfo) for every key=value entry."""
        raw = self.modinfo()
        out, start = [], 0
        while start < len(raw):
            end = raw.find(b"\0", start)
            if end < 0:
                break
            item = raw[start:end]
            if item:
                key, _, value = item.partition(b"=")
                out.append((key.decode("ascii", "replace"),
                            value.decode("ascii", "replace"), start))
            start = end + 1
        return out

    def vermagic(self):
        for key, value, _ in self.entries():
            if key == "vermagic":
                return value
        return None

    def vermagic_location(self):
        """Absolute file offset of the vermagic value and its field length."""
        s = self.find(".modinfo")
        for key, value, off in self.entries():
            if key == "vermagic":
                return s.offset + off + len("vermagic="), len(value) + 1
        raise KoError("no vermagic entry in .modinfo")

    def set_vermagic(self, new):
        s = self.find(".modinfo")
        for key, value, off in self.entries():
            if key != "vermagic":
                continue
            old = value
            if len(new) > len(old):
                raise KoError(
                    f"new vermagic is {len(new)} bytes, the field holds {len(old)}: "
                    f"{old!r} -> {new!r}")
            at = s.offset + off + len("vermagic=")
            field = new.encode("ascii") + b"\0" * (len(old) + 1 - len(new))
            self.data[at:at + len(field)] = field
            return old
        raise KoError("no vermagic entry in .modinfo")

    def drop_versions(self):
        s = self.find("__versions")
        if s is None:
            return False
        off = self.e_shoff + s.index * self.e_shentsize
        # Keep sh_name/sh_offset as they are (dead bytes), but make the header
        # invisible to the loader: SHT_NULL with size 0.
        struct.pack_into("<I", self.data, off + 4, SHT_NULL)
        struct.pack_into("<Q", self.data, off + 32, 0)
        s.type, s.size = SHT_NULL, 0
        return True

    def write(self, path):
        atomic_write(path, bytes(self.data))


def atomic_write(path, payload):
    """Whole-file atomic replace: temp file in the same directory, then rename."""
    directory = os.path.dirname(os.path.abspath(path)) or "."
    tmp = os.path.join(directory, f".{os.path.basename(path)}.{os.getpid()}.tmp")
    with open(tmp, "wb") as f:
        f.write(payload)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def load(path):
    with open(path, "rb") as f:
        return Elf(f.read())


def cmd_print(path):
    elf = load(path)
    print(f"file        {path}")
    print(f"vermagic    {elf.vermagic()}")
    versions = elf.find("__versions")
    if versions is None:
        print("__versions  absent")
    elif versions.type == SHT_NULL or versions.size == 0:
        print("__versions  neutralized (SHT_NULL, no data)")
    else:
        print(f"__versions  present ({versions.size} bytes, {versions.size // 64} symbols)")
    offset, length = elf.vermagic_location()
    print(f"vmagic at   file offset {offset}, field {length} bytes")
    for name in (".modinfo", ".text", ".rodata"):
        s = elf.find(name)
        if s is not None:
            print(f"{name:<11} {s.size} bytes")


# --------------------------------------------------------------------------
# selftest: a synthetic ELF with .modinfo and __versions, no kernel needed
# --------------------------------------------------------------------------

def build_fixture(vermagic, with_versions=True):
    modinfo = b"\0".join([
        b"license=GPL",
        b"vermagic=" + vermagic.encode(),
        b"name=fixture",
    ]) + b"\0"
    versions = b"\xaa" * 128 if with_versions else b""
    strtab = b"\0.modinfo\0__versions\0.shstrtab\0"
    payloads = [modinfo, versions, strtab]
    layout, running = [], 64
    for payload in payloads:
        layout.append((running, len(payload)))
        running += len(payload)
    shoff = running
    names = {1: strtab.index(b".modinfo"),
             2: strtab.index(b"__versions"),
             3: strtab.index(b".shstrtab")}
    headers = [struct.pack("<IIQQQQIIQQ", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)]
    headers.append(struct.pack("<IIQQQQIIQQ", names[1], SHT_PROGBITS, 0, 0,
                               layout[0][0], layout[0][1], 0, 0, 1, 0))
    if with_versions:
        headers.append(struct.pack("<IIQQQQIIQQ", names[2], SHT_PROGBITS, 0, 0,
                                   layout[1][0], layout[1][1], 0, 0, 8, 64))
    headers.append(struct.pack("<IIQQQQIIQQ", names[3], SHT_PROGBITS, 0, 0,
                               layout[2][0], layout[2][1], 0, 0, 1, 0))
    hdr = struct.pack("<16sHHIQQQIHHHHHH", b"ELF" + b"\0" * 9,
                      1, EM_AARCH64, 1, 0, 0, shoff, 0, 64, 56, 0, 64,
                      len(headers), len(headers) - 1)
    return hdr + b"".join(payloads) + b"".join(headers)


def selftest():
    checks = 0

    def ok(cond, what):
        nonlocal checks
        if not cond:
            raise KoError(f"selftest failed: {what}")
        checks += 1
        print(f"  ok  {what}")

    old = "5.10.252-dirty SMP preempt mod_unload modversions aarch64"
    elf = Elf(build_fixture(old))
    ok(elf.vermagic() == old, "reads the vermagic")
    ok(elf.find("__versions") is not None, "sees __versions")
    new = "5.10.252-dirty SMP preempt mod_unload aarch64"
    ok(elf.set_vermagic(new) == old, "reports the replaced string")
    ok(elf.vermagic() == new, "reads the new vermagic back")
    ok(b"modversions" not in bytes(elf.data[elf.find(".modinfo").offset:
                                             elf.find(".modinfo").offset +
                                             elf.find(".modinfo").size]),
       "no modversions token left in .modinfo")
    ok(elf.drop_versions() is True, "drops __versions")
    ok(elf.find("__versions").size == 0, "section size is now zero")
    ok(elf.find("__versions").type == SHT_NULL, "section type is now SHT_NULL")
    try:
        elf.set_vermagic(new + " " + "x" * 80)
        ok(False, "overlong vermagic must fail")
    except KoError:
        ok(True, "overlong vermagic is refused")
    ok(Elf(bytes(elf.data)).vermagic() == new, "re-parses after the edits")

    located = Elf(build_fixture(old))
    offset, length = located.vermagic_location()
    raw = bytes(located.data)
    ok(raw[offset:offset + len(old)] == old.encode(), "locates the vermagic value")
    ok(length == len(old) + 1, "field length includes the NUL")

    no_versions = Elf(build_fixture(old, with_versions=False))
    ok(no_versions.drop_versions() is False, "drop on a ko without __versions is a no-op")
    ok(no_versions.vermagic() == old, "untouched vermagic stays")

    print(f"selftest passed: {checks} checks")
    return 0


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("ko", nargs="?", help="input .ko")
    ap.add_argument("--print", dest="show", action="store_true",
                    help="show vermagic, __versions and section sizes")
    ap.add_argument("--vermagic", metavar="STR", help="new vermagic string")
    ap.add_argument("--drop-versions", action="store_true",
                    help="neutralize the __versions section")
    ap.add_argument("-o", "--output", help="output path (default: edit in place)")
    ap.add_argument("--locate", action="store_true",
                    help="print the vermagic file offset and field length for shell patching")
    ap.add_argument("--selftest", action="store_true", help="run the built-in test")
    a = ap.parse_args(argv)

    if a.selftest:
        return selftest()
    if not a.ko:
        ap.error("a .ko is required (or --selftest)")
    if a.show:
        cmd_print(a.ko)
        if not (a.vermagic or a.drop_versions or a.locate):
            return 0
    if a.locate:
        offset, length = load(a.ko).vermagic_location()
        print(f"VERMAGIC_OFFSET={offset}")
        print(f"VERMAGIC_FIELD={length}")
    if a.locate and not (a.vermagic or a.drop_versions):
        return 0
    if not (a.vermagic or a.drop_versions):
        ap.error("nothing to do: pass --vermagic and/or --drop-versions")

    elf = load(a.ko)
    if a.vermagic:
        old = elf.set_vermagic(a.vermagic)
        print(f"vermagic: {old!r}\n       -> {a.vermagic!r}")
    if a.drop_versions:
        print("__versions: dropped" if elf.drop_versions() else "__versions: already absent")
    out = a.output or a.ko
    elf.write(out)
    print(f"written {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
