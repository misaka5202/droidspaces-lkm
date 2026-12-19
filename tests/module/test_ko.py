#!/usr/bin/env python3
"""Exercise module/ko.sh (vermagic read / rewrite) on a real .ko, without a device."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KO_SH = ROOT / 'module' / 'ko.sh'
SAMPLE = ROOT / 'prebuilt' / 'devtmpfs_lkm.ko'


def parse(path):
    """Return (offset, vermagic) of the .modinfo entry, the way the kernel reads it."""
    data = path.read_bytes()
    off = data.index(b'vermagic=') + len(b'vermagic=')
    end = data.index(b'\0', off)
    return off, data[off:end].decode()


class KoVermagicTests(unittest.TestCase):
    def setUp(self):
        if not SAMPLE.is_file():
            self.skipTest(f'{SAMPLE} not built')
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.ko = Path(self.tmp.name) / 'sample.ko'
        shutil.copyfile(SAMPLE, self.ko)
        self.orig_off, self.orig = parse(self.ko)

    def sh(self, body):
        script = f'. "{KO_SH.as_posix()}"\n{body}'
        return subprocess.run(['sh', '-c', script], capture_output=True, text=True)

    def test_read_matches_modinfo(self):
        out = self.sh(f'dsl_ko_vermagic "{self.ko.as_posix()}"')
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertEqual(out.stdout.strip(), self.orig)
        self.assertIn(' aarch64', self.orig)

    def test_patch_shorter_release(self):
        want = '4.19.0-test'
        out = self.sh(f'dsl_ko_vermagic_patch "{self.ko.as_posix()}" {want}')
        self.assertEqual(out.returncode, 0, out.stderr)
        off, got = parse(self.ko)
        self.assertEqual(got, f'{want} {self.orig.split(" ", 1)[1]}')
        self.assertEqual(off, self.orig_off)
        self.assertEqual(self.ko.stat().st_size, SAMPLE.stat().st_size)

    def test_patch_is_idempotent(self):
        release = self.orig.split(' ', 1)[0]
        out = self.sh(f'dsl_ko_vermagic_patch "{self.ko.as_posix()}" {release}')
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertEqual(parse(self.ko)[1], self.orig)

    def test_longer_release_refused_without_damage(self):
        before = self.ko.read_bytes()
        long = 'x' * (len(self.orig) + 16)
        out = self.sh(f'dsl_ko_vermagic_patch "{self.ko.as_posix()}" {long}')
        self.assertNotEqual(out.returncode, 0)
        self.assertEqual(self.ko.read_bytes(), before)

    def test_only_the_field_changes(self):
        self.sh(f'dsl_ko_vermagic_patch "{self.ko.as_posix()}" 5.10.1')
        old, new = SAMPLE.read_bytes(), self.ko.read_bytes()
        self.assertEqual(old[:self.orig_off], new[:self.orig_off])
        tail = self.orig_off + len(self.orig) + 1
        self.assertEqual(old[tail:], new[tail:])


if __name__ == '__main__':
    unittest.main()
