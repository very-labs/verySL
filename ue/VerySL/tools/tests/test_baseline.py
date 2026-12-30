import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


CLI = Path(sys.argv.pop(1)).resolve() if __name__ == '__main__' else None
ABC = '6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85'


def trailer(mode):
    offset, size = (-1, -1) if mode == 2 else (0, 3)
    row = struct.pack('<20sqqqB', b'x' * 20, offset, size, 3, mode)
    header = struct.pack('<QIIQI', 0xD1C43B2E80A5F697, 1, 28 + len(row), 0, 1)
    return header + row + struct.pack('<QQI', 0x29BFCA045138DE76, len(header + row) + 20, 0x9E2A83C1)


@unittest.skipUnless(CLI, 'pass the vsl-ue executable as argument 1')
class Baseline(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.store = self.root / 'store'
        self.manifest = self.root / 'base.vsl'
        self.asset = self.root / 'source.1.uasset'
        self.asset.write_bytes(b'abc')
        self.out = self.root / 'output' / 'copy.uasset'

    def cli(self, cmd, source, target, ok=True):
        p = subprocess.run([CLI, cmd, source, '--store', self.store, '--out', target],
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, 0 if ok else 1, p.stderr)
        if ok:
            self.assertIn('loose-files-only', p.stdout)
        return p.stderr

    def archive(self, ok=True):
        return self.cli('archive', self.asset, self.manifest, ok)

    def restore(self, ok=True):
        return self.cli('restore', self.manifest, self.out, ok)

    def test_roundtrip(self):
        files = {'.uasset': b'abc', '.uexp': b'\x00\xff', '.ubulk': b'bulk', '.uptnl': b'',
                 '.m.ubulk': b'bulk', '.upayload': b'payload'}
        for suffix, data in files.items():
            self.asset.with_suffix(suffix).write_bytes(data)
        self.asset.with_suffix('.txt').write_bytes(b'ignore')
        self.archive()
        text = self.manifest.read_bytes()
        self.assertIn(ABC.encode(), text)
        self.assertNotIn(b'source', text)
        self.assertEqual(len(list(self.store.iterdir())), len(set(files.values())))
        self.archive()
        self.assertEqual(self.manifest.read_bytes(), text)
        self.restore()
        self.assertEqual({p.name: p.read_bytes() for p in self.out.parent.iterdir()},
                         {'copy' + suffix: data for suffix, data in files.items()})
        self.out.write_bytes(b'previous')
        self.restore()
        self.assertEqual(self.out.read_bytes(), b'abc')

    def test_map_and_stale_sidecar(self):
        self.asset = self.asset.rename(self.root / 'level.umap')
        self.archive()
        self.restore(False)
        self.out = self.out.with_suffix('.umap')
        self.restore()
        self.out.with_suffix('.ubulk').write_bytes(b'old')
        self.assertIn('untracked', self.restore(False))

    def test_tampering(self):
        self.asset.with_suffix('.uexp').write_bytes(b'export')
        self.archive()
        original = self.manifest.read_bytes()
        row = re.search(rb'    \{ Suffix = "\.uexp".*\n', original)[0]
        for data in (original.replace(row, b''), original.replace(row, row * 2),
                     original.replace(b'.uexp', b'../../escape'), original.replace(b'.uexp', b'.uasset'),
                     original.replace(ABC.encode(), b'../' + b'0' * 61), original.replace(b'Bytes = 3', b'Bytes = 4'),
                     original.replace(b'Version = 1', b'Version = 2'), original + b'Other = 1\n', b'[' * 4097):
            self.manifest.write_bytes(data)
            self.restore(False)
            self.assertFalse(self.out.parent.exists())

    def test_corrupt_store_no_publication(self):
        self.asset.with_suffix('.uexp').write_bytes(b'export')
        self.archive()
        original = self.manifest.read_bytes()
        self.out.parent.mkdir()
        self.out.write_bytes(b'old')
        side = next(p for p in self.store.iterdir() if p.name != ABC)
        side.write_bytes(b'broken')
        self.assertIn('BLAKE3', self.restore(False))
        self.archive(False)
        self.assertEqual(self.manifest.read_bytes(), original)
        side.unlink()
        self.restore(False)
        self.assertEqual(self.out.read_bytes(), b'old')
        self.assertFalse(self.out.with_suffix('.uexp').exists())

    def test_external_payload(self):
        for mode, label in ((1, 'referenced'), (2, 'virtualized')):
            self.asset.write_bytes(b'abc' + trailer(mode))
            self.assertIn(label, self.archive(False))
        self.asset.write_bytes(b'abc' + trailer(0))
        self.assertIn('trailer', self.archive(False))
        self.assertFalse(self.manifest.exists())
        self.assertFalse(self.store.exists())

    def test_invalid_target(self):
        self.asset.with_suffix('.uexp').write_bytes(b'export')
        self.archive()
        self.out.with_suffix('.uexp').mkdir(parents=True)
        self.restore(False)
        self.assertFalse(self.out.exists())

    def test_offline_requires_complete_single_asset(self):
        steps = self.root / 'steps.vsl'
        steps.write_text('package /Game/Asset\nEdit : UEApply { Class = /Script/Engine.DataAsset, Steps = [Put] }\n'
                         'Put : Set { Field = Count, Value = 3 }\n', encoding='utf-8')

        def deny(message):
            for command, suffix in [('plan', '.json'), ('apply-offline', '.uasset')]:
                output = self.out.with_suffix(suffix)
                p = subprocess.run([CLI, command, steps, '--manifest', self.manifest, '--store', self.store, '--out', output],
                                   capture_output=True, text=True)
                self.assertEqual(p.returncode, 1, p.stderr)
                self.assertIn(message, p.stderr)
                self.assertFalse(output.exists())

        self.archive()
        deny('invalid plan baseline')
        (self.store / ABC).write_bytes(b'bad')
        deny('BLAKE3')
        (self.store / ABC).write_bytes(b'abc')
        self.asset.with_suffix('.UEXP').write_bytes(b'side')
        self.archive()
        deny('single .uasset')
        self.asset = self.root / 'world.umap'
        self.asset.write_bytes(b'abc')
        self.archive()
        deny('single .uasset')

    def test_archive_batch_failure(self):
        self.asset.with_suffix('.uexp').write_bytes(b'other')
        self.manifest.mkdir()
        self.archive(False)
        self.assertFalse(self.store.exists())
        self.assertTrue(self.manifest.is_dir())

    def test_ambiguous_input(self):
        self.asset.with_suffix('.umap').write_bytes(b'map')
        self.archive(False)
        self.assertFalse(self.manifest.exists())

    def test_empty_input(self):
        self.asset.write_bytes(b'')
        self.archive(False)
        self.assertFalse(self.manifest.exists())

    def test_symlink(self):
        self.archive()
        blob = self.store / ABC
        blob.unlink()
        try:
            blob.symlink_to(self.asset)
        except OSError as e:
            self.skipTest(str(e))
        self.restore(False)
        self.archive(False)
        self.assertFalse(self.out.exists())


if __name__ == '__main__':
    unittest.main()
