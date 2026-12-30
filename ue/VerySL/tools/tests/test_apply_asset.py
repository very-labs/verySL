import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import apply_asset as tool


class Publication(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.project = self.root / 'Example.uproject'
        self.project.write_bytes(b'{}')
        self.target = self.root / 'Content' / 'Asset.uasset'
        self.target.parent.mkdir()
        self.plan = self.root / 'apply.json'
        self.data = {'version': 1, 'package': '/Game/Asset', 'class': '/Script/PhysicsCore.PhysicalMaterial',
                     'sourceBlake3': '', 'rowStruct': '', 'parent': '',
                     'steps': [{'id': 'Example', 'kind': 'Set', 'fields': {'Field': 'Friction', 'Value': '0.8'}}]}
        self.write_plan()
        self.modes = []
        self.action = lambda *args: None
        runner = patch.object(tool, 'run_editor', self.simulate)
        runner.start()
        self.addCleanup(runner.stop)

    def write_plan(self):
        self.plan.write_text(json.dumps(self.data), encoding='utf-8')

    def existing(self):
        self.target.write_bytes(b'original')
        self.data['sourceBlake3'] = tool.digest(self.target)
        self.write_plan()

    def simulate(self, editor, project, snapshot, stage, mode, log, extra):
        self.modes.append(mode)
        folder = self.root / 'Saved' / 'VerySL' / 'Stages' / stage
        self.assertNotEqual(snapshot, self.plan)
        if mode in ('stage', 'inventory'):
            folder.mkdir(parents=True)
            (folder / 'inventory.json').write_bytes(b'[]')
            if mode == 'stage':
                (folder / self.target.name).write_bytes(b'candidate')
        if mode == 'published':
            self.assertEqual((folder / self.target.name).read_bytes(), self.target.read_bytes())
        self.action(mode, folder, snapshot)

    def execute(self, publish=True, offline=None):
        return tool.apply(None, self.project, self.plan, publish, offline=offline)

    def test_stage_only_then_publish(self):
        self.assertEqual(self.execute(False).read_bytes(), b'candidate')
        self.assertFalse(self.target.exists())
        self.assertEqual(self.modes, ['stage', 'verify'])
        self.assertEqual(self.execute(), self.target)
        self.assertEqual(self.target.read_bytes(), b'candidate')
        self.assertEqual(self.modes[-3:], ['stage', 'verify', 'published'])
        with self.assertRaises(ValueError):
            self.execute()

    def test_offline_does_not_resave(self):
        self.existing()
        source = self.root / 'binary.uasset'
        source.write_bytes(b'offline')
        with self.assertRaisesRegex(ValueError, 'verification-only'):
            self.execute(offline=source)
        self.assertFalse(self.modes)
        result = self.execute(False, self.target.parent / '..' / source.name)
        self.assertEqual(result.read_bytes(), b'offline')
        self.assertEqual(source.read_bytes(), b'offline')
        self.assertEqual(self.target.read_bytes(), b'original')
        self.assertEqual(self.modes, ['inventory', 'verify'])

    def test_existing_asset_backup(self):
        self.existing()
        self.assertEqual(self.execute().read_bytes(), b'candidate')
        backups = list((self.root / 'Saved' / 'VerySL' / 'Runs').glob('*/original.uasset'))
        self.assertEqual([p.read_bytes() for p in backups], [b'original'])

    def test_all_failure_phases_restore_old_or_no_file(self):
        for exists in (False, True):
            if exists:
                self.existing()
            for bad in ('stage', 'verify', 'published'):
                def failure(phase, folder, snapshot):
                    if phase == bad:
                        raise RuntimeError(phase)
                self.action = failure
                with self.assertRaisesRegex(RuntimeError, bad):
                    self.execute()
                self.assertEqual(self.target.exists(), exists)
                if exists:
                    self.assertEqual(self.target.read_bytes(), b'original')

    def test_do_not_overwrite_concurrent_edits(self):
        for phase in ('stage', 'verify', 'published'):
            self.existing()

            def edit(mode, folder, snapshot):
                if mode == phase:
                    self.target.write_bytes(b'external')

            self.action = edit
            with self.assertRaises(ValueError):
                self.execute()
            self.assertEqual(self.target.read_bytes(), b'external')

    def test_deny_modified_inputs_and_sidecars(self):
        self.existing()
        for name in ('inventory.json', 'Asset.uasset', 'Asset.uexp', 'plan.json'):
            def modify(mode, folder, snapshot):
                if mode == 'verify':
                    (snapshot if name == 'plan.json' else folder / name).write_bytes(b'changed')
            self.action = modify
            with self.assertRaises((RuntimeError, ValueError)):
                self.execute()
            self.assertEqual(self.target.read_bytes(), b'original')
        self.target.with_suffix('.ubulk').write_bytes(b'kept')
        with self.assertRaisesRegex(ValueError, 'sidecar'):
            self.execute()

    def test_deny_ambiguous_or_external_paths(self):
        self.plan.write_text('{"version":1,"version":1}', encoding='utf-8')
        with self.assertRaisesRegex(ValueError, 'duplicate'):
            self.execute()
        for path in ('/Engine/Asset', '/Game/../Outside', '/Game//Outside', '/Game/A.B', '/Game/A\\B'):
            self.data['package'] = path
            self.write_plan()
            with self.assertRaises(ValueError):
                self.execute()
        self.assertFalse(self.modes)

    def test_reject_links(self):
        try:
            self.target.symlink_to(self.project)
        except OSError as error:
            self.skipTest(str(error))
        with self.assertRaises(ValueError):
            self.execute()
        self.assertEqual(self.project.read_bytes(), b'{}')


if __name__ == '__main__':
    unittest.main()
