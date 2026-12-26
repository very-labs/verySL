"""Run bundle tests, optionally passing a real v4 snapshot as the first argument."""

from blake3 import blake3
from pathlib import Path
import sys
import tempfile
import unittest

SCRIPTS_DIR = Path(__file__).resolve().parents[1] / 'scripts'
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import bootstrap_bundle as bb


REAL = None


def snapshot(types, extra='', engine='5.8'):
    return (bb.HEADER + f'"{engine}"\n  Types = [\n'.encode()
            + ''.join(f'    {{ Path = "/Script/{name}.Foo", Kind = "Class", Fields = [\n'
                      f'        {{ Name = "X", Target = "/Script/{target}.Foo" }}] }}\n'
                      for name, target in types.items()).encode()
            + b'  ]\n' + extra.encode() + b'}\n')


class BundleTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.source = self.root / 'snapshot.vsl'
        self.out = self.root / 'bundle'
        self.manifest = self.out / 'manifest.vsl'

    def pack(self, data, **options):
        self.source.write_bytes(data)
        return bb.bundle(self.source, self.out, **options)

    def test_closure(self):
        extra = ('  CustomVersions = [\n    { Module = "Core", Version = 4 }\n  ]\n'
                 '  Defaults = [\n    { Class = "/Script/B.Foo", Object = "/Script/A.Default__Foo:Child", '
                 'Values = [\n        { Name = "P", Value = "/Script/Ignore.Name" }] }\n  ]\n'
                 '  Redirects = [\n    { Kind = "Class", Old = "/Script/Retired.X", New = "/Script/A.Foo" }\n  ]\n'
                 '  Extensions = [\n  ]\n')
        data = snapshot({'A': 'B', 'B': 'C', 'C': 'Absent', 'Other': 'Other'}, extra)
        m = self.pack(data, modules='A')
        self.assertEqual({'A', 'B', 'C', 'Core'}, set(m['modules']))
        self.assertEqual(['Absent'], m['missing'])
        self.assertEqual(['Absent'], m['modules']['C']['missing'])
        self.assertEqual(1, len(m['files']))
        active, _ = bb.load_previous(self.out, '5.8')
        self.assertEqual(3, len(active['A']))
        self.assertEqual(1, len(active['Core']))

    def test_incremental(self):
        initial = snapshot({'A': 'B', 'B': 'A', 'C': 'C'})
        m = self.pack(initial)
        previous = self.out / m['files'][0]['path']
        override = self.out / 'override.vsl'
        override.write_bytes(b'custom')
        times = [p.stat().st_mtime_ns for p in (previous, self.manifest)]
        self.pack(initial, mode='incremental', modules='B')
        self.assertEqual(times, [p.stat().st_mtime_ns for p in (previous, self.manifest)])
        changed = snapshot({'A': 'D', 'B': 'B', 'D': 'D'})
        m = self.pack(changed, mode='incremental', modules='A')
        self.assertEqual({'A', 'B', 'C', 'D'}, set(m['modules']))
        self.assertEqual(['A'], m['modules']['B']['dependencies'])
        self.assertTrue(previous.exists())
        m = self.pack(changed, mode='incremental', gc=True)
        self.assertEqual({'A', 'B', 'D'}, set(m['modules']))
        self.assertFalse(previous.exists())
        self.assertEqual(b'custom', override.read_bytes())

    def test_atomic_errors(self):
        data = snapshot({'A': 'A'})
        m = self.pack(data)
        old = self.manifest.read_bytes()
        with self.assertRaisesRegex(ValueError, 'Missing module dependencies'):
            self.pack(snapshot({'A': 'Missing'}), mode='incremental', modules='A', require_complete=True)
        for bad in (snapshot({'A': 'A'}, engine='5.9'), data[:-3], snapshot({'B': 'B'})):
            with self.assertRaises(ValueError):
                self.pack(bad, mode='incremental', modules='A')
        (self.out / m['files'][0]['path']).write_bytes(b'bad')
        with self.assertRaises(ValueError):
            self.pack(data, mode='incremental', modules='A')
        self.assertEqual(old, self.manifest.read_bytes())

    def test_module_layout_and_versions(self):
        extra = '  CustomVersions = [\n    { Module = "Core", Version = 3 }\n  ]\n'
        data = snapshot({'A': 'A', 'Core': 'Core', 'B': 'A'}, extra)
        first = self.pack(data, layout='module')
        self.assertEqual(3, len(first['files']))
        partial = snapshot({'A': 'A'}, extra.replace('3', '4'))
        m = self.pack(partial, layout='module', mode='incremental', modules='A')
        self.assertEqual(first['files'][:2], m['files'][:2])
        self.assertTrue(m['files'][2]['path'].startswith('modules/Core/'))
        rows, _ = bb.load_previous(self.out, '5.8')
        self.assertEqual(['Types', 'CustomVersions'], [key for key, _ in rows['Core']])
        self.assertIn(b'Version = 4', rows['Core'][1][1])

    def test_symlink(self):
        self.out.mkdir()
        target = self.root / 'other'
        target.mkdir()
        try:
            (self.out / 'modules').symlink_to(target, target_is_directory=True)
        except OSError as error:
            self.skipTest(str(error))
        with self.assertRaises(ValueError):
            self.pack(snapshot({'A': 'A'}), gc=True)
        self.assertEqual([], list(target.iterdir()))

    def test_shards(self):
        data = snapshot({'A': 'A'}, '  K2Actions = [\n    { Module = "A", Action = "go" }\n  ]\n')
        m = self.pack(data, max_bytes=30)
        self.assertEqual(2, len(m['files']))
        for f in m['files']:
            self.assertRegex(f['path'], r'^modules/A/[0-9a-f]{64}\.vsl$')
            body = (self.out / f['path']).read_bytes()
            self.assertEqual(blake3(body).hexdigest(), f['blake3'])
            self.assertIn('Types', bb.parse(body)[1])
        self.assertEqual(bb.parse(data)[2], bb.load_previous(self.out, '5.8')[0])
        manifest = self.out / 'manifest.vsl'
        manifest.write_text(manifest.read_text().replace('Version = 2', 'Version = 1'))
        with self.assertRaisesRegex(ValueError, 'full mode'):
            bb.load_previous(self.out, '5.8')

    def test_real(self):
        if not REAL:
            self.skipTest('Pass a commandlet snapshot path to test real data')
        engine, tables, rows = bb.parse(REAL.read_bytes())
        m = bb.bundle(REAL, self.out)
        self.assertEqual((rows, tables), bb.load_previous(self.out, engine))
        self.assertEqual(m, bb.bundle(REAL, self.out, mode='incremental', modules='Engine'))


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1].endswith('.vsl'):
        REAL = Path(sys.argv.pop(1))
    unittest.main()
