import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


CLI = Path(sys.argv.pop(1)).resolve() if __name__ == '__main__' else None
TABLE = '''package /Game/Example/DT_Example
Edit : UEApply { Class = /Script/Engine.DataTable, RowStruct = /Script/Engine.MirrorTableRow, Steps = [Rows] }
Rows : UEGroup { Steps = [First, Second] }
Label = "Left"
First : Row { Name = "Pair", Value = { Name = ${Label}, MirroredName = "Right", bEnabled = true } }
Second : Row { Name = "Other", Value = { Name = "Fixed", MirroredName = ${Label} } }
'''
WIDGET = '''package /Game/Example/WBP_Example
Edit : UEApply { Class = /Script/UMGEditor.WidgetBlueprint, Steps = [Root, Title, Placement, Depth, Caption] }
Title : Widget { Name = "Title", Class = /Script/UMG.TextBlock, Parent = Root }
Root : Widget { Name = "Panel", Class = /Script/UMG.CanvasPanel }
Placement : Slot { Widget = Title }
Depth : Set { Target = Placement, Field = ZOrder, Value = 5 }
Caption : Set { Target = Title, Field = Text, Value = "" }
'''
EXAMPLE = Path(__file__).resolve().parents[2] / 'ue_asset' / 'examples' / 'string-table'
STRINGS = (EXAMPLE / 'create.vsl').read_text(encoding='utf-8')
NATIVE = (EXAMPLE / 'native.vsl').read_text(encoding='utf-8').replace('CustomTable', 'StringTableTail')


@unittest.skipUnless(CLI, 'pass vsl-ue as argument 1')
class PlanTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.input = Path(tmp.name) / 'plan.vsl'
        self.output = self.input.with_suffix('.json')

    def compile(self, text, ok=True, flags=('--new',), dest=None):
        self.input.write_text(text, encoding='utf-8')
        self.output.write_bytes(b'keep')
        run = subprocess.run([CLI, 'plan', self.input, *flags, '--out', dest or self.output],
                             capture_output=True, text=True)
        self.assertEqual(run.returncode == 0, ok, run.stderr or text)
        self.assertEqual(text, self.input.read_text(encoding='utf-8'))
        if ok:
            return json.loads(self.output.read_text(encoding='utf-8'))
        self.assertGreater(run.returncode, 0)
        self.assertTrue(run.stderr)
        self.assertEqual(self.output.read_bytes(), b'keep')

    def test_group_constants_and_order(self):
        plan = self.compile(TABLE)
        self.assertEqual(plan['package'], '/Game/Example/DT_Example')
        self.assertEqual(plan['sourceBlake3'], '')
        self.assertEqual(plan['rowStruct'], '/Script/Engine.MirrorTableRow')
        self.assertEqual([s['id'] for s in plan['steps']], ['First', 'Second'])
        self.assertEqual(plan['steps'][0]['fields']['Value'], '(Name="Left",MirroredName="Right",bEnabled=true)')
        self.assertEqual(plan['steps'][1]['fields']['Value'], '(Name="Fixed",MirroredName="Left")')
        other = TABLE.replace('"Left"', '${OtherLabel}') + 'OtherLabel = "Left"\n'
        self.assertEqual(plan, self.compile(other))

    def test_bindings_and_values(self):
        steps = self.compile(WIDGET)['steps']
        self.assertEqual(steps[2]['fields']['Widget'], 'Title')
        self.assertEqual(steps[4]['fields']['Value'], '')
        value = '[["nested", [1, -2, 0.375]], ["words", [true, false]]]'
        steps = self.compile(WIDGET.replace('Value = ""', 'Value = ' + value))['steps']
        self.assertEqual(steps[4]['fields']['Value'], '(("nested",(1,-2,0.375)),("words",(true,false)))')

    def test_reject_invalid_plans(self):
        for text in (TABLE.replace('/Game/', '/Engine/'), TABLE.replace('Rows]', 'Missing]'),
                     TABLE.replace('First, Second', 'Rows'), TABLE.replace('First, Second', 'First, First'),
                     TABLE.replace('First, Second', 'First'), TABLE.replace('First, Second', ''),
                     TABLE.replace('Label = "Left"', 'Label = ${Label}'), TABLE.replace('${Label}', '${Unknown}'),
                     TABLE + 'Unused = 7', TABLE + 'Label = 7', TABLE.replace('Row {', 'Change {'),
                     TABLE.replace('Name = "Pair"', 'Name = "Pair", Name = "X"'),
                     TABLE.replace('Name = "Pair"', 'Other = "X"'), TABLE.replace('Name = "Pair", ', ''),
                     TABLE.replace('Name = ${Label}', 'Name = "dup", Name = ${Label}'),
                     TABLE.replace('Steps = [Rows]', 'SourceBlake3 = "stale", Steps = [Rows]'),
                     WIDGET.replace('[Root, Title', '[Title, Root'), WIDGET.replace('Target = Title', 'Target = Missing'),
                     WIDGET.replace('Caption : Set', 'Caption : Slot'), WIDGET.replace('Root : Widget', 'Asset : Widget'),
                     WIDGET.replace('Widget = Title', 'Widget = Missing')):
            with self.subTest(text=text):
                self.compile(text, False)

    def test_flags_and_source_protection(self):
        for flags in ((), ('--new', '--new'), ('--base', self.input), ('--new', '--base', self.input),
                      ('--new', '--manifest', self.input), ('--new', '--store', self.input.parent),
                      ('--new', '--store', self.input.parent, '--manifest', self.input)):
            self.compile(TABLE, False, flags)
        self.compile(TABLE, False, dest=self.input)

    def test_strings_and_offline_only_steps(self):
        plan = self.compile(STRINGS.replace('Value = "Hello"', 'Value = "你好！🌍"'))
        self.assertEqual(plan['steps'][0]['fields'], {'Key': 'Hello', 'Value': '你好！🌍', 'Notes': 'Title'})
        for text in (NATIVE, STRINGS.replace('Key = "Hello"', 'Key = ""'),
                     STRINGS.replace('Value = "Hello"', 'Value = 1'), STRINGS.replace('Notes = "Title"', 'Notes = []')):
            self.compile(text, False)


if __name__ == '__main__':
    unittest.main()
