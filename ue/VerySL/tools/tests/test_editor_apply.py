import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

from test_apply_plan import EXAMPLE, NATIVE, STRINGS, TABLE, WIDGET

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from apply_asset import apply, digest


FLAGS = ('-NoZenAutoLaunch', '-DDC=Roundtrip', '-DDC-ForceMemoryCache', '-NoShaderCompile')
PHYSICAL = '''package /Game/Example/PM_A
Edit : UEApply { Class = /Script/PhysicsCore.PhysicalMaterial, Steps = [Grip, Bounce] }
Grip : Set { Field = Friction, Value = 0.625 }
Bounce : Set { Field = Restitution, Value = 0.15 }
'''
MATERIAL = '''package /Game/Example/M_Example
Edit : UEApply { Class = /Script/Engine.Material, Steps = [Surface, Scalar, ScalarName, Amount, UseRoughness, Color, ColorName, Tint] }
Surface : Reference { Field = PhysMaterial, Path = /Game/Example/PM_A.PM_A }
Scalar : Expression { Class = ScalarParameter, Guid = "41ce99aeaf8241d698f5ef46ed275143", X = -300, Y = 100 }
ScalarName : Set { Target = Scalar, Field = ParameterName, Value = "SurfaceRoughness" }
Amount : Set { Target = Scalar, Field = DefaultValue, Value = 0.4 }
UseRoughness : Connect { From = Scalar, Input = Roughness }
Color : Expression { Class = VectorParameter, Guid = "1ee628e1ab844327a9e543b6c8a30a3d", X = -300, Y = -100 }
ColorName : Set { Target = Color, Field = ParameterName, Value = "SurfaceColor" }
Tint : Connect { From = Color, Input = BaseColor }
'''
INSTANCE = '''package /Game/Example/MI_Example
Edit : UEApply { Class = /Script/Engine.MaterialInstanceConstant, Steps = [Base, Roughness, Tint] }
Base : Parent { Path = /Game/Example/M_Example.M_Example }
Roughness : Parameter { Name = "SurfaceRoughness", Type = Scalar, Value = 0.75 }
Tint : Parameter { Name = "SurfaceColor", Type = Vector, Value = { R = 1, G = 0.5, B = 0, A = 1 } }
'''
BLUEPRINT = '''package /Game/Example/BP_Example
Edit : UEApply { Class = /Script/Engine.Blueprint, Steps = [Count, Scene, OnRun, Print, Flow, Labels] }
Scene : UEGroup { Steps = [Mesh, SourceMesh, Marker, Layer, Shape, Radius] }
Mesh : Component { Name = "ExampleMesh", Class = /Script/Engine.StaticMeshComponent }
SourceMesh : Reference { Target = Mesh, Field = StaticMesh, Path = /Engine/BasicShapes/Cube.Cube }
Marker : Set { Target = Mesh, Field = ComponentTags, Value = ["Piece", "SetA"] }
Layer : Component { Name = "ExampleLayer", Class = /Script/Engine.StereoLayerComponent, Parent = Mesh }
Shape : Subobject { Target = Layer, Name = "LayerCylinder", Class = /Script/Engine.StereoLayerShapeCylinder, Field = Shape }
Radius : Set { Target = Shape, Field = Radius, Value = 125 }
Count : Variable { Name = "ExampleCount", Type = Int, Default = 42 }
OnRun : Event { Name = "RunExample", Guid = "7f6657a5e7d3410fba53ef5fa8b74540", X = -300, Y = 400 }
Print : Call { Function = "/Script/Engine.KismetSystemLibrary:PrintString", Guid = "39aeb1d53c4f482d8d059ec5c54f241f", X = 100, Y = 400 }
Flow : Link { From = OnRun, Output = "then", To = Print, Input = "execute" }
Labels : Set { Target = CDO, Field = Tags, Value = ["Example", "Initial"] }
'''
REWIRED = (MATERIAL.replace('UseRoughness, Color, ColorName, Tint', 'Color, ColorName, Tint, UseRoughness')
           .replace('X = -300, Y = 100', 'X = -314, Y = 136')
           .replace('Connect { From = Scalar, Input = Roughness }',
                    'Reconnect { From = Color, Input = Roughness, Output = R, Previous = Scalar }'))
STRING_CHANGES = (EXAMPLE / 'edit.vsl').read_text(encoding='utf-8')
ALL_ENTRIES = '''package /Game/Example/ST_Example
Edit : UEApply { Class = /Script/Engine.StringTable, Steps = [Put] }
Entry = { Source = "你好！🌍", DevNotes = "Title" }
Items = [{ key = "Hello", val = ${Entry} }, { key = "Leave", val = { Source = "Exit", DevNotes = "" } }]
Put : NativeSet { Schema = StringTableTail, Field = EntriesWithNotes, Value = ${Items} }
'''


class Fixture:
    def __init__(self, cli, editor, project):
        self.cli = Path(cli).resolve(strict=True)
        self.editor = Path(editor).resolve(strict=True)
        self.project = Path(project).resolve(strict=True)
        self.root = self.project.parent
        self.content = self.root / 'Content' / 'Example'

    def compile(self, text, base=None):
        source, plan = self.root / 'edit.vsl', self.root / 'edit.json'
        source.write_text(text, encoding='utf-8')
        args = ['--base', base] if base else ['--new']
        subprocess.run([self.cli, 'plan', source, *args, '--out', plan], check=True)
        if base:
            assert json.loads(plan.read_text(encoding='utf-8'))['sourceBlake3'] == digest(base)
        return plan

    def edit(self, text, base=None, publish=True):
        print('Editing', text.splitlines()[0], 'existing' if base else 'new', flush=True)
        return apply(self.editor, self.project, self.compile(text, base), publish, FLAGS)

    def reject(self, text, base):
        before = digest(base)
        try:
            self.edit(text, base)
        except RuntimeError as exc:
            if 'stage failed' not in str(exc):
                raise
        else:
            raise AssertionError('expected an editor failure')
        assert digest(base) == before


def offline_cases(f, bootstrap, vsl):
    root = f.root / 'Offline'
    root.mkdir()

    def run(*args):
        subprocess.run([f.cli, *args], check=True)

    def reject(*args):
        result = subprocess.run([f.cli, 'apply-offline', *args], capture_output=True)
        assert result.returncode > 0 and result.stderr, args

    def original(doc):
        return f.content / (doc.splitlines()[0].rsplit('/', 1)[-1] + '.uasset')

    def write(doc, name, *flags, check_as=None):
        base, source, output = original(doc), root / (name + '.vsl'), root / (name + '.uasset')
        source.write_text(doc, encoding='utf-8')
        before = digest(base)
        args = ['--base', base, '--out', output, *flags]
        run('apply-offline', source, *args)
        after = digest(output)
        assert before != after and digest(base) == before
        reject(source, *args)
        assert digest(output) == after
        if vsl:
            binary = source.with_suffix('.vslb')
            subprocess.run([vsl, 'pack', source, binary], check=True)
            other = root / (name + '-binary.uasset')
            run('apply-offline', binary, '--base', base, '--out', other, *flags)
            assert other.read_bytes() == output.read_bytes()
        if check_as is not False:
            plan = f.compile(check_as or doc, base)
            verified = apply(f.editor, f.project, plan, False, FLAGS, output)
            assert digest(verified) == digest(output) == after and digest(base) == before
            print('UE verified without resaving', name, flush=True)
        return output

    identity = '''package /Game/Example/BP_Example
Edit : UEApply { Class = /Script/Engine.Blueprint, Steps = [Change] }
Change : Set { Field = BlueprintSystemVersion, Value = 999 }
'''
    for doc in (identity, identity.replace('BlueprintSystemVersion, Value = 999', 'BlueprintGuid, Value = "' + '0' * 32 + '"'),
                TABLE.replace('MirrorTableRow', 'Bad'), INSTANCE.replace('0.75', '1e-60'),
                PHYSICAL.replace('Field = Friction', 'Field = Friction, Index = 0'),
                REWIRED.replace('Previous = Scalar', 'Previous = Color'), REWIRED.replace('Output = R', 'Output = Invalid'),
                BLUEPRINT.replace('"then"', '"wrong"'), STRINGS.replace('"Leave"', '"Hello"'),
                NATIVE.replace('"Source"', '"Missing"'), NATIVE.replace('EntriesWithNotes', 'Entries'),
                NATIVE.replace('"Hello"', '0'), NATIVE.replace('StringTableTail', 'OtherSchema'),
                ALL_ENTRIES.replace('"Leave"', '"Hello"'), ALL_ENTRIES.replace('"Leave"', '""')):
        source = root / 'invalid.vsl'
        source.write_text(doc, encoding='utf-8')
        base, output = original(doc), root / 'invalid.uasset'
        before = digest(base)
        reject(source, '--base', base, '--out', output)
        assert digest(base) == before and not output.exists(), doc

    material = REWIRED.replace('0.4 }', '0.65 }')
    physical = PHYSICAL.replace('0.625', '0.75')
    flags = []
    if bootstrap:
        flags = ['--bootstrap', bootstrap, '--mount', '/Game=' + str(f.root / 'Content')]
        material = material.replace('PM_A.PM_A', 'PM_B.PM_B')
        physical = physical.replace('Grip, Bounce', 'Grip, Bounce, Mass') + 'Mass : Set { Field = Density, Value = 2.25 }\n'
    write(material, 'rewire', *flags)
    write(physical, 'physical', *flags)
    write(INSTANCE.replace('0.75', '0.3').replace('G = 0.5', 'G = 0.7'), 'instance')
    updated = (BLUEPRINT.replace('"Initial"', '"Changed_1", "Other"').replace('Default = 42', 'Default = 43')
               .replace('"Piece", "SetA"', '"Piece"').replace('Value = 125', 'Value = 155'))
    disconnected = write(updated.replace('Flow : Link', 'Flow : Disconnect'), 'blueprint')
    linked = write(updated, 'linked', check_as=False)
    restored = root / 'relinked.uasset'
    run('apply-offline', root / 'linked.vsl', '--base', disconnected, '--out', restored)
    assert disconnected.read_bytes() != linked.read_bytes() == restored.read_bytes()
    write(WIDGET.replace('Value = ""', 'Value = "离线写入"').replace('Value = 5', 'Value = 7'), 'widget')
    write(STRING_CHANGES, 'strings')
    native = write((EXAMPLE / 'native.vsl').read_text(encoding='utf-8'), 'native', '--override-codecs', EXAMPLE / 'overrides',
                   check_as=STRINGS.replace('Value = "Hello"', 'Value = "你好！🌍"'))
    whole = write(ALL_ENTRIES, 'whole', check_as=False)
    assert native.read_bytes() == whole.read_bytes()
    unchanged = root / 'unchanged.uasset'
    run('apply-offline', root / 'native.vsl', '--base', native, '--override-codecs', EXAMPLE / 'overrides', '--out', unchanged)
    assert unchanged.read_bytes() == native.read_bytes()
    doc = TABLE.split('Second :')[0].replace('First, Second', 'First, Add, Drop').replace('"Right"', '"Alt"') + '''\
Add : Row { Name = "Added", Value = { Name = "LeftNew", MirroredName = "RightNew", MirrorEntryType = "EMirrorRowType::Bone", bEnabled = true } }
Drop : RemoveRow { Name = "Other" }
'''
    table = write(doc, 'table')
    manifest, store, source = root / 'base.vsl', root / 'store', root / 'table.vsl'
    run('archive', original(doc), '--store', store, '--out', manifest)
    for command, expected in (('apply-offline', table), ('plan', f.compile(doc, original(doc)))):
        output = root / ('from-store' + expected.suffix)
        run(command, source, '--manifest', manifest, '--store', store, '--out', output)
        assert output.read_bytes() == expected.read_bytes()


def asset_cases(f, vsl=None):
    root = f.root / 'Assets'
    root.mkdir()

    def verify(doc, edits, expected, protected=None, editable_expected=None):
        name = doc.splitlines()[0].rsplit('/', 1)[-1]
        base = f.content / (name + '.uasset')
        before = digest(base)
        model = root / (name + '.vsl')
        output = root / base.name

        def run(*args):
            subprocess.run([f.cli, *args], check=True)

        def reject(*args):
            result = subprocess.run([f.cli, *args, '--out', output], capture_output=True)
            assert result.returncode and result.stderr and digest(output) == after, args

        run('export', base, '--out', model)
        original = model.read_text(encoding='utf-8')
        assert doc.splitlines()[0] in original and before in original
        uses = [line for line in original.splitlines() if line.startswith('using ')]
        assert uses and uses == sorted(set(uses)), (name, uses)
        assert all(fragment in original for fragment in (editable_expected or expected)), name
        assert not any(term in original for term in ('UEExport', 'UEImport', 'ClassIndex', 'TailHex', 'base =', 'class =',
                                                      'Import:', 'Export:', '#[Prop', 'NativeFields {', 'Properties {'))
        binary = model.with_suffix('.vslb')
        run('export', base, '--view', 'asset', '--out', binary)
        for source in (model, binary):
            run('rebuild', source, '--base', base, '--out', output)
            assert base.read_bytes() == output.read_bytes()
        text = original
        for key, val in edits:
            scalar = r'[-+0-9.eE]+' if key == 'ParameterValue' else r'[^,\n}]+?'
            text, count = re.subn(re.escape(key) + ' = ' + scalar + r'(?=,|\n| })', key + ' = ' + val, text)
            assert count, (name, key)
        edited = root / (name + '.edit.vsl')
        edited.write_text(text, encoding='utf-8')
        run('rebuild', edited, '--base', base, '--out', output)
        after = digest(output)
        assert after != before and digest(base) == before
        reread = subprocess.check_output([f.cli, 'export', output], encoding='utf-8')
        assert reread == text.replace(before, after), name
        reverse = root / (name + '.reverse.vsl')
        restored = root / (name + '.restored.uasset')
        reverse.write_text(original.replace(before, after, 1), encoding='utf-8')
        run('rebuild', reverse, '--base', output, '--out', restored)
        assert restored.read_bytes() == base.read_bytes(), name
        resolved = root / (name + '.resolved.vsl')
        run('export', base, '--view', 'resolved', '--mount', f'/Game={f.content.parent}', '--out', resolved)
        shown = resolved.read_text(encoding='utf-8')
        assert shown.startswith(doc.splitlines()[0]) and 'SourceBlake3' not in shown
        resolved_uses = [line for line in shown.splitlines() if line.startswith('using ')]
        assert resolved_uses and resolved_uses == sorted(set(resolved_uses)), (name, resolved_uses)
        assert all(fragment in shown for fragment in expected), name
        reject('rebuild', resolved, '--base', base)
        reject('rebuild', edited, '--base', base, '--pkg', '/Game/Other')
        stale = root / (name + '.stale.vsl')
        stale.write_text(text.replace(before, '0' * 64), encoding='utf-8')
        reject('rebuild', stale, '--base', base)
        for replacement in ('', 'using /Game/Unexpected', uses[0] + '\n' + uses[0]):
            stale.write_text(text.replace(uses[0], replacement, 1), encoding='utf-8')
            reject('rebuild', stale, '--base', base)
        if len(uses) > 1:
            stale.write_text(text.replace('\n'.join(uses), '\n'.join(reversed(uses))), encoding='utf-8')
            reject('rebuild', stale, '--base', base)
        if protected:
            assert protected[0] in text
            stale.write_text(text.replace(*protected), encoding='utf-8')
            reject('rebuild', stale, '--base', base)
        class_header = re.compile(r'^#\[\{ (Class|MetaClass) = (\w+) \}\]\n(.+ \{\n)', re.M)
        annotation = class_header.search(original)
        if annotation:
            for replacement in (r'\3', r'#[{ \1 = OtherClass }]\n\3'):
                stale.write_text(class_header.sub(replacement, text, count=1), encoding='utf-8')
                reject('rebuild', stale, '--base', base)
        if vsl:
            other = root / (name + '.patched.uasset')
            packed = edited.with_suffix('.vslb')
            delta = model.with_suffix('.vsld')
            subprocess.run([vsl, 'pack', edited, packed], check=True)
            run('rebuild', packed, '--base', base, '--out', other)
            assert output.read_bytes() == other.read_bytes()
            subprocess.run([vsl, 'diff', model, edited, '--out', delta], check=True, capture_output=True)
            run('patch', base, delta, '--out', other)
            assert output.read_bytes() == other.read_bytes()
            run('patch', base, delta, '--view', 'asset', '--out', other)
            assert output.read_bytes() == other.read_bytes()
            reject('patch', base, delta, '--view', 'raw')
            reject('patch', other, delta, '--view', 'asset')
            if name == 'PM_A' or annotation:
                for target, body in ((model, original), (edited, text)):
                    if annotation:
                        legacy = class_header.sub(lambda m: f'{m[3]}    {m[1].lower()} = {m[2]}\n', body, count=1)
                    else:
                        legacy = body.replace('using /Script/PhysicsCore\n', '').replace(': PhysicalMaterial', ': /Script/PhysicsCore.PhysicalMaterial')
                    assert legacy != body
                    target.write_text(legacy, encoding='utf-8')
                    reject('rebuild', target, '--base', base)
                subprocess.run([vsl, 'diff', model, edited, '--out', delta], check=True, capture_output=True)
                reject('patch', base, delta, '--view', 'asset')
        verified = apply(f.editor, f.project, f.compile(doc, base), False, FLAGS, output)
        assert digest(verified) == after and digest(base) == before
        print('UE verified asset expression', name, flush=True)

    verify(PHYSICAL.replace('0.625', '0.5'), [('Friction', '0.5')], ['using /Script/PhysicsCore', 'PM_A : PhysicalMaterial'])
    verify(PHYSICAL.replace('PM_A', 'PM_B').replace('0.625', '0.5'), [('Friction', '0.5')], ['PM_B : PhysicalMaterial'])
    verify(MATERIAL.replace('0.4 }', '0.5 }'), [('DefaultValue', '0.5')],
           ['BaseColor <- M_Example.MaterialExpressionVectorParameter_0.RGB',
            'Roughness <- M_Example.MaterialExpressionScalarParameter_0'], ('PhysMaterial = PM_A', 'PhysMaterial = PM_B'),
           ['BaseColor = {', 'Expression = M_Example.MaterialExpressionVectorParameter_0', 'OutputIndex = 0',
            'Roughness = {', 'Expression = M_Example.MaterialExpressionScalarParameter_0', 'ExpressionGUID = '])
    verify(INSTANCE.replace('0.75', '0.5').replace('G = 0.5', 'G = 0.25'),
           [('ParameterValue', '0.5'), ('G', '0.25')],
           ['using /Game/Example/M_Example\nusing /Script/CoreUObject\nusing /Script/Engine',
            '#[{ Class = MaterialInstanceConstant }]\nMI_Example : M_Example', 'SurfaceColor : LinearColor'],
           ('MI_Example : M_Example', 'MI_Example : Other'),
           ['using /Game/Example/M_Example\nusing /Script/Engine', '#[{ Class = MaterialInstanceConstant }]\nMI_Example : M_Example',
            'ScalarParameterValues = [', 'VectorParameterValues = [', 'Name = "SurfaceRoughness"', 'Name = "SurfaceColor"',
            'ParameterValue = 0.75', 'ParameterValue = { R = 1.0, G = 0.5', 'ExpressionGUID = '])
    verify(TABLE.replace('bEnabled = true', 'bEnabled = false').replace('MirroredName = ${Label}',
           'MirroredName = ${Label}, bEnabled = false'), [('bEnabled', 'false')],
           ['Pair : MirrorTableRow', 'Other : MirrorTableRow'])
    verify(WIDGET.replace('Value = ""', 'Value = "Welcome"').replace('Value = 5', 'Value = 7'), [('ZOrder', '7')],
           ['WidgetTree : /Script/UMG.WidgetTree', 'Content = WBP_Example.WidgetTree.Title',
            'Content = WBP_Example_C.WidgetTree.Title', '#[{ MetaClass = WidgetBlueprintGeneratedClass }]\nWBP_Example_C : UserWidget'])
    verify(BLUEPRINT.replace('Default = 42', 'Default = 43').replace('Value = 125', 'Value = 150'),
           [('ExampleCount', '43'), ('Radius', '150.0')],
           ['#[{ MetaClass = BlueprintGeneratedClass }]\nBP_Example_C : Actor', 'Default__BP_Example_C : BP_Example_C', 'ExampleCount : int32',
             'K2Node_CustomEvent_0.Outputs.then -> K2Node_CallFunction_0.Inputs.execute', 'bPrintToScreen : bool = true',
             'EntryPoint : int32', 'Role = .Parameter'],
           ('BP_Example_C : Actor', 'BP_Example_C : Pawn'))
    verify(STRINGS.replace('Value = "Hello"', 'Value = "你好！🌍"').replace('Value = "Exit"', 'Value = "你好！🌍"'),
           [('Source', '"你好！🌍"')], ['Hello {', 'Leave {', 'DevNotes = "Title"'])


def exercise(f, bootstrap=None, vsl=None):
    a = f.edit(PHYSICAL)
    f.edit(PHYSICAL.replace('PM_A', 'PM_B').replace('0.625', '0.45'))
    material = f.edit(MATERIAL)
    mi = f.edit(INSTANCE)
    inherited = f.edit('''package /Game/Example/MI_Inherited
Edit : UEApply { Class = /Script/Engine.MaterialInstanceConstant, Steps = [Base] }
Base : Parent { Path = /Game/Example/M_Example.M_Example }
''')
    preview = [f.cli, 'export', inherited, '--view', 'resolved']
    local = subprocess.run(preview, check=True, capture_output=True, encoding='utf-8')
    assert 'using /Game/Example/M_Example' in local.stdout and 'MI_Inherited : M_Example' in local.stdout
    assert 'SurfaceRoughness' not in local.stdout and 'unresolved asset /Game/Example/M_Example.M_Example' in local.stderr
    mounted = subprocess.run([*preview, '--mount', f'/Game={f.content.parent}'], check=True, capture_output=True, encoding='utf-8')
    assert 'SurfaceRoughness : float = 0.4' in mounted.stdout and 'unresolved asset' not in mounted.stderr
    assert 'SurfaceRoughness' not in subprocess.check_output([f.cli, 'export', inherited], encoding='utf-8')
    table = f.edit(TABLE)
    widget = f.edit(WIDGET.replace('Value = ""', 'Value = "Welcome"'))
    bp = f.edit(BLUEPRINT)
    strings = f.edit(STRINGS)
    asset_cases(f, vsl)
    offline_cases(f, bootstrap, vsl)
    f.edit(PHYSICAL.replace('0.625', '0.75'), a)
    f.edit(MATERIAL.replace('0.4 }', '0.65 }'), material)
    f.edit(REWIRED, material)
    f.edit(STRING_CHANGES, strings)
    f.reject(INSTANCE.replace('0.75', '1e-60'), mi)
    f.edit(WIDGET.replace('Value = ""', 'Value = "Updated"'), widget)
    f.edit(BLUEPRINT.replace('"Initial"', '"Updated"').replace('Default = 42', 'Default = 43'), bp)
    f.reject('''package /Game/Example/BP_Example
Edit : UEApply { Class = /Script/Engine.Blueprint, Steps = [Tiny] }
Tiny : Variable { Name = "TinyValue", Type = Float, Default = 1e-60 }
''', bp)
    f.reject(TABLE.replace('"Right"', '"Changed"').replace('Name = "Fixed"', 'Unknown = 42'), table)
    f.reject(MATERIAL.replace('PM_A.PM_A', 'M_Example.M_Example'), material)
    f.reject(BLUEPRINT.replace('"then"', '"InvalidOutput"'), bp)
    f.edit(TABLE.replace('First, Second', 'First, Drop').split('Second :')[0] + 'Drop : RemoveRow { Name = "Other" }\n', table)
    f.edit(BLUEPRINT.replace('Flow : Link', 'Flow : Disconnect'), bp)
    f.edit(BLUEPRINT, bp)
    f.edit('''package /Game/Example/BP_Example
Edit : UEApply { Class = /Script/Engine.Blueprint, Steps = [DeleteCall] }
DeleteCall : RemoveNode { Guid = "39aeb1d53c4f482d8d059ec5c54f241f" }
''', bp)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('cli', type=Path)
    parser.add_argument('editor', type=Path)
    parser.add_argument('plugin', type=Path, help='directory of a built VerySL editor plugin')
    parser.add_argument('--bootstrap', type=Path, help='exercise reflected additions and new imports')
    parser.add_argument('--vsl', type=Path, help='compare binary and text plans')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='VslApply') as tmp:
        root = Path(tmp).resolve()
        (root / 'Content').mkdir()
        (root / 'Config').mkdir()
        (root / 'Config' / 'DefaultEngine.ini').write_text(
            '[DerivedDataCacheGraphs]\nRoundtrip=(Local=(Type=FileSystem, Path="%GAMEDIR%DerivedDataCache"))\n',
            encoding='utf-8')
        plugin = root / 'Plugins' / 'VerySL'
        shutil.copytree(args.plugin / 'Binaries', plugin / 'Binaries')
        shutil.copyfile(args.plugin / 'VerySL.uplugin', plugin / 'VerySL.uplugin')
        project = root / 'ApplyFixture.uproject'
        project.write_text(json.dumps({'FileVersion': 3, 'DisableEnginePluginsByDefault': True,
                                       'Plugins': [{'Name': 'VerySL', 'Enabled': True}]}), encoding='utf-8')
        exercise(Fixture(args.cli, args.editor, project), args.bootstrap, args.vsl)


if __name__ == '__main__':
    main()
