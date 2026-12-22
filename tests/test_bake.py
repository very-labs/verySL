"""End-to-end project bake tests. Run with the path to the vsl executable."""

import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest


VSL = None


class ProjectBake(unittest.TestCase):
    def setUp(self):
        if VSL is None:
            self.skipTest('run test_bake.py with the path to vsl')
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.workspace = self.root / 'input files'
        self.workspace.mkdir()
        self.out = self.root / 'published'

    def source(self, name, text):
        path = self.workspace / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding='utf-8')
        return path

    def cli(self, *args, fail=False):
        result = subprocess.run([VSL, *args], cwd=self.root, capture_output=True,
                                text=True, timeout=30)
        detail = f'{args} returned {result.returncode}\n{result.stdout}\n{result.stderr}'
        if fail:
            self.assertEqual(result.returncode, 1, detail)
            self.assertTrue(result.stderr.strip(), detail)
        else:
            self.assertEqual(result.returncode, 0, detail)
        return result.stdout

    def bake(self, *args, fail=False):
        return self.cli('bake', '--workspace', self.workspace, '--out', self.out, *args, fail=fail)

    def snapshot(self):
        return {path.relative_to(self.out).as_posix(): path.read_bytes()
                for path in self.out.rglob('*') if path.is_file()}

    def verify(self, *stems):
        files = self.snapshot()
        expected = {stem + ext for stem in stems for ext in ('.vslb', '.vslc')}
        self.assertEqual(set(files), expected | {'manifest.json', 'shipping.vspk'})
        pack = files['shipping.vspk']
        self.assertEqual(pack[:4], b'VSPK')
        entries = json.loads(files['manifest.json'])['entries']
        self.assertCountEqual([entry['path'] for entry in entries], expected)
        for entry in entries:
            name = entry['path']
            data = files[name]
            self.assertEqual(entry['size'], len(data), name)
            offset = entry['offset']
            self.assertEqual(offset % 16, 0)
            self.assertEqual(pack[offset:offset + len(data)], data)
            self.assertEqual(entry['format_version'], int.from_bytes(data[4:6], 'little'))
            self.assertTrue(entry['hash'], name)
            self.assertTrue(entry['input_fingerprint'], name)
            if name.endswith('.vslb'):
                self.assertEqual(data[:4], b'VSLB', name)
                self.cli('unpack', self.out / name)
            else:
                self.assertEqual(data[:4], b'VSLC', name)
                self.assertGreater(len(data), 16, name)
        return files

    def test_mixed_inputs_determinism_and_stale_removal(self):
        # The consumer sorts before its provider. Both inputs share a basename.
        provider = self.source('z/data.vsl', 'package /lib\nAmount : int32 = 7\n')
        self.cli('pack', provider, provider.with_suffix('.vslb'))
        provider.unlink()
        self.source('a/data.vsl', 'package /app\nusing /lib\nTotal : int32 = ${Amount}\n')
        obsolete = self.source('old.vsl', 'package /old\nOld : int32 = 1\n')
        self.bake('--target', 'shipping', '--jobs', '1')
        first = self.verify('a/data', 'z/data', 'old')
        self.assertRegex(self.cli('unpack', self.out / 'a/data.vslb'),
                         r'\bTotal`?\s*(?::\s*int32\s*)?=\s*7\b')
        self.assertIn('Amount', self.cli('unpack', self.out / 'z/data.vslb'))
        self.bake('--target', 'shipping', '--jobs', '2')
        self.assertEqual(first, self.snapshot())
        obsolete.unlink()
        self.bake('--target', 'shipping', '--jobs', '2')
        self.verify('a/data', 'z/data')

    def test_invalid_workspace_preserves_published_files(self):
        self.source('main.vsl', 'package /main\nusing /lib\nValue : int32 = 1\n')
        self.source('lib.vsl', 'package /lib\nAmount : int32 = 7\n')
        self.bake()
        before = self.verify('main', 'lib')
        # Change a valid file too, so an early partial publication is visible.
        self.source('main.vsl', 'package /main\nusing /lib\nChanged : int32 = 2\n')
        cases = {
            'missing import': 'package /extra\nusing /absent\nExtra = 1\n',
            'duplicate package': 'package /lib\nExtra = 1\n',
            'unresolved eval': 'package /extra\nusing /lib\nExtra : int32 = ${Missing}\n',
            'invalid syntax': 'package /extra\nBroken {\n',
        }
        for label, source in cases.items():
            with self.subTest(label=label):
                extra = self.source('z.vsl', source)
                self.bake('--jobs', '2', fail=True)
                self.assertEqual(before, self.snapshot())
                extra.unlink()

    def test_shared_metadata(self):
        self.source('lib.vsl', 'package /lib\n!Shared = [!0]\n!0 = [Uid{ id = "first" }]\n')
        self.source('app.vsl', 'package /app\n#[!/lib/Shared]\nX : int32 = 7\n')
        self.bake()
        first = self.verify('lib', 'app')
        self.assertIn('first', self.cli('unpack', self.out / 'app.vslb'))
        self.source('lib.vsl', 'package /lib\n!Shared = [Uid{ id = "second" }]\n')
        self.bake()
        self.assertNotEqual(self.snapshot()['app.vslb'], first['app.vslb'])
        self.assertIn('second', self.cli('unpack', self.out / 'app.vslb'))
        self.source('lib.vsl', 'package /lib\nShared = 1\n')
        self.bake(fail=True)

    def test_cyclic_imports(self):
        self.source('a.vsl', 'package /a\nusing /b\nA : int32 = 1\n')
        self.source('b.vsl', 'package /b\nusing /a\nB : int32 = 2\n')
        self.bake(fail=True)
        self.assertEqual(self.snapshot(), {})

    def test_parallel_and_protection(self):
        for i in range(72):
            self.source(f'{i}.vsl', f'package /doc{i}\nAmount : int32 = {i}\n')
        self.bake('--jobs', '1')
        first = self.snapshot()
        self.bake('--jobs', '4', '--full')
        self.assertEqual(first, self.snapshot())
        self.bake('--layer', '0.vsl=1.vsl', '--layer', '1.vsl=0.vsl', fail=True)
        self.assertEqual(first, self.snapshot())
        (self.out / 'notes').write_bytes(b'keep')
        self.bake(fail=True)
        self.assertEqual((self.out / 'notes').read_bytes(), b'keep')

    def test_profile(self):
        profile = self.root / 'profile.vsl'
        profile.write_text('package /schema\nMarker : Type { kind = .decorator, target = [.entry] }\n',
                           encoding='utf-8')
        self.source('scene.vsl', 'package /scene\n#[Marker]\nTagged : int32 = 8\n')
        self.bake('--profile', profile)
        self.verify('scene')
        self.assertIn('Tagged', self.cli('unpack', self.out / 'scene.vslb'))

    def test_incremental_equivalence(self):
        self.source('a.vsl', 'package /a\nA : int32 = 1')
        self.source('b.vsl', 'package /b\nusing /a\nB : int32 = ${A}')
        self.source('c.vsl', 'package /c\nusing /b\nC : int32 = ${B}')
        self.source('d.vsl', 'package /d\nD = 9')
        self.assertIn('built=4 reused=0', self.bake())
        self.assertIn('built=0 reused=4', self.bake())
        self.source('a.vsl', 'package /a\nA : int32 = 2')
        self.assertIn('built=3 reused=1', self.bake())
        reference = self.snapshot()
        self.assertIn('built=4 reused=0', self.bake('--full'))
        self.assertEqual(reference, self.snapshot())
        (self.out / 'b.vslb').write_bytes(b'bad')
        (self.out / 'c.vslc').unlink()
        self.assertIn('built=2 reused=2', self.bake())
        self.assertEqual(reference, self.snapshot())
        self.assertIn('built=4 reused=0', self.bake('--target', 'other'))
        self.assertIn('built=4 reused=0', self.bake('--target', 'other', '--variant', 'lod=high'))

    def test_unchanged_skips_publication_and_repairs_corruption(self):
        self.source('a.vsl', 'package /a\nA = 1')
        self.bake()
        first = self.snapshot()
        path = self.out / 'manifest.json'
        stamp = path.stat().st_mtime_ns
        self.assertIn('reused=1', self.bake())
        self.assertEqual(stamp, path.stat().st_mtime_ns)
        (self.out / 'shipping.vspk').write_bytes(b'bad')
        self.bake()
        self.assertEqual(first, self.snapshot())
        data = json.loads(path.read_bytes())
        data['entries'][0]['size'] += 1
        path.write_text(json.dumps(data), encoding='utf8')
        self.assertIn('built=1', self.bake())
        self.assertEqual(first, self.snapshot())

    def test_interrupted_publish(self):
        self.source('a.vsl', 'package /a\nA = 1')
        self.bake()
        first = self.snapshot()
        previous = self.out.with_suffix('.previous')
        stage = self.out.with_suffix('.baking')
        journal = self.out.with_suffix('.journal')
        self.out.rename(previous)
        stage.mkdir()
        (stage / 'manifest.json').write_bytes(first['manifest.json'])
        (stage / 'a.vslb').write_bytes(b'partial')
        journal.write_bytes(b'verySL-publication-v1\n')
        self.source('a.vsl', 'Bad {')
        self.bake(fail=True)
        self.assertEqual(self.snapshot(), first)
        self.assertFalse(any(p.exists() for p in (stage, previous, journal)))
        self.source('a.vsl', 'package /a\nA = 1')
        previous.mkdir()
        (previous / 'personal').write_bytes(b'keep')
        self.bake(fail=True)
        self.assertEqual((previous / 'personal').read_bytes(), b'keep')

    def test_profile_and_rule_invalidation(self):
        profile = self.source('profile.vsl', 'package /p\nStep : Type { kind = .node }')
        self.source('a.vsl', 'package /a\nA : Step {}')
        self.bake('--profile', profile)
        self.assertIn('reused=1', self.bake('--profile', profile))
        self.source('profile.vsl', 'package /p\nStep : Type { kind = .node }\nExtra : Type { kind = .node }')
        self.assertIn('built=1', self.bake('--profile', profile))
        self.verify('a')

    def test_layer_and_variants(self):
        self.source('scene/base.vsl', '''package /scene
#[Variant{ set = "quality", value = "high" }]
High : int32 = 1
#[Variant{ set = "quality", value = "low" }]
Low : int32 = 2
Shared : int32 = 3
''')
        self.source('layers/overlay.vsl', 'package /scene\nOverlayOnly : int32 = 4\n')
        for quality, selected, omitted in [('high', 'High', 'Low'), ('low', 'Low', 'High')]:
            with self.subTest(quality=quality):
                self.bake('--variant', 'quality=' + quality,
                          '--layer', 'scene/base.vsl=layers/overlay.vsl')
                self.verify('scene/base')
                text = self.cli('unpack', self.out / 'scene/base.vslb')
                for node in ('Shared', 'OverlayOnly', selected):
                    self.assertIn(node, text)
                self.assertNotIn(omitted, text)

    def test_strip_policy_and_pack(self):
        profile = self.root / 'macro.vsl'
        profile.write_text('''package /prof
Macro : Type { kind = .node }
Step : Type { kind = .node }
expand_macro : Rule {
    stage = .R3
    match = "Macro"
    emit = [ { kind = .emit_node, name = "expanded", type = "Step" }, { kind = .replace } ]
}
''', encoding='utf-8')
        self.source('doc.vsl', 'package /doc\n#[EditorOnly, ToolData]\nWork : Macro {}')
        opts = ['--profile', profile, '--strip-mount', 'ToolData']
        self.bake(*opts)
        files = self.verify('doc')
        for key in (b'Provenance', b'expand_macro', b'ToolData', b'EditorOnly'):
            self.assertNotIn(key, files['shipping.vspk'])
        self.assertIn(b'expanded', files['shipping.vspk'])
        self.bake(*opts, '--keep-provenance', '--no-pack')
        self.assertFalse((self.out / 'shipping.vspk').exists())
        self.assertIn(b'Provenance', (self.out / 'doc.vslb').read_bytes())
        self.assertIn(b'expand_macro', (self.out / 'doc.vslc').read_bytes())


if __name__ == '__main__':
    VSL = Path(sys.argv.pop(1)).resolve()
    unittest.main()
