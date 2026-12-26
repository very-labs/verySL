import json
from pathlib import Path
import sys
import tempfile
import unittest

TOOLS_DIR = Path(__file__).resolve().parents[1]
HOOKS_DIR = TOOLS_DIR / 'hooks'
if str(HOOKS_DIR) not in sys.path:
    sys.path.insert(0, str(HOOKS_DIR))

import postbuild_bootstrap as pb


class PostBuildBootstrapTests(unittest.TestCase):
    def test_uplugin_json_and_platforms(self):
        data = json.loads((TOOLS_DIR.parent / 'VerySL.uplugin').read_text(encoding='utf-8'))
        steps = data.get('PostBuildSteps', {})
        for plat in ('Win64', 'Mac', 'Linux'):
            self.assertIn(plat, steps)
            self.assertIn('tools/hooks/postbuild_bootstrap.py', steps[plat][0])
            self.assertNotIn('$(ProjectName)', steps[plat][0])

    def test_default_off_skips_export(self):
        called = False

        def fake_export(*args, **kwargs):
            nonlocal called
            called = True
            return {'modules': []}

        rc = pb.run_postbuild(
            Path('/engine'), Path('/proj'), 'Mac', 'Editor',
            project_name='Demo', env={}, exporter=fake_export,
        )
        self.assertEqual(rc, 0)
        self.assertFalse(called)

    def test_non_editor_skips_even_when_enabled(self):
        called = False

        def fake_export(*args, **kwargs):
            nonlocal called
            called = True
            return {'modules': []}

        rc = pb.run_postbuild(
            Path('/engine'), Path('/proj'), 'Mac', 'Game',
            project_name='Demo', env={'VSL_AUTO_EXPORT_BOOTSTRAP': '1'}, exporter=fake_export,
        )
        self.assertEqual(rc, 0)
        self.assertFalse(called)

    def test_editor_enabled_invokes_exporter(self):
        seen = {}

        def fake_export(editor, project, outdir, **kwargs):
            seen.update(editor=editor, project=project, outdir=outdir, **kwargs)
            return {'modules': ['Core', 'Engine']}

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            engine = root / 'Engine'
            project = root / 'Proj'
            (engine / 'Binaries' / 'Mac').mkdir(parents=True)
            (engine / 'Binaries' / 'Mac' / 'UnrealEditor-Cmd').write_text('')
            project.mkdir()
            (project / 'Demo.uproject').write_text('{}')

            rc = pb.run_postbuild(
                engine, project, 'Mac', 'Editor',
                env={'VSL_AUTO_EXPORT_BOOTSTRAP': '1', 'VSL_BOOTSTRAP_MODULES': 'Core,Engine'},
                exporter=fake_export,
            )
            self.assertEqual(rc, 0)
            self.assertEqual(seen['editor'], engine / 'Binaries' / 'Mac' / 'UnrealEditor-Cmd')
            self.assertEqual(seen['project'], project / 'Demo.uproject')
            self.assertEqual(seen['outdir'], project / 'Saved' / 'VerySL' / 'bootstrap')
            self.assertEqual(seen['mode'], 'incremental')
            self.assertEqual(seen['modules'], 'Core,Engine')

    def test_platform_editor_binary_names(self):
        self.assertTrue(str(pb.editor_cmd_path(Path('/e'), 'Win64')).endswith('UnrealEditor-Cmd.exe'))
        self.assertTrue(str(pb.editor_cmd_path(Path('/e'), 'Mac')).endswith('UnrealEditor-Cmd'))
        self.assertTrue(str(pb.editor_cmd_path(Path('/e'), 'Linux')).endswith('UnrealEditor-Cmd'))


if __name__ == '__main__':
    unittest.main()
