"""Run against a built editor project with the VerySL plugin enabled."""

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parents[1] / 'scripts'
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from bootstrap_bundle import parse
from stable_defaults import compare


def check_templates(snapshot):
    rows = parse(snapshot.read_bytes())[2]['BlueprintGraph']
    fixed = {'IfThenElse', 'Self', 'InputTouch', 'InputAction', 'InputKey', 'LoadAsset', 'LoadAssetClass'}
    initial = {'ExecutionSequence', 'MultiGate', 'DoOnceMultiInput', 'FormatText',
               'SwitchInteger', 'SwitchName', 'SwitchString'}
    if any(b'Path = "/Script/BlueprintGraph.K2Node_LoadAssets"' in row for key, row in rows if key == 'Types'):
        fixed.add('LoadAssets')
    for name in sorted(fixed | initial):
        marker = f'Class = "/Script/BlueprintGraph.K2Node_{name}"'.encode()
        nodes = [row for key, row in rows if key == 'K2Nodes' and marker in row]
        actions = [row for key, row in rows if key == 'K2Actions' and marker in row
                   and b'Action = "Default", Graph = "EventGraph"' in row]
        shape = b'Static = true' if name in fixed else b'Static = false'
        if (len(nodes) != 1 or b'Status = "Probed"' not in nodes[0] or len(actions) != 1
                or shape not in actions[0] or b'Direction = ' not in actions[0]):
            raise ValueError(f'Missing or misclassified template for {name}')


def check_native(text, core_only=False):
    if '\n  Version = 4\n' not in text:
        raise ValueError('Expected bootstrap version 4')
    _, redirects = text.split('\n  Redirects = [\n')
    redirects, layouts = redirects.split('\n  NativeLayouts = [\n')
    rows = re.findall(r'\{ Kind = "(\w+)", Old = "([^"]+)", New = "([^"]+)" \}', redirects)
    if not rows or len(rows) != len({(kind, old.casefold()) for kind, old, new in rows}):
        raise ValueError('Absent or ambiguous redirects')
    for kind, old, new in rows:
        if old.casefold() == new.casefold() or (core_only and not new.startswith('/Script/CoreUObject')):
            raise ValueError(f'Unexpected redirect {kind} {old} -> {new}')
    if ('EnumValue', '/Script/CoreUObject.EAxis::AXIS_X', '/Script/CoreUObject.EAxis::X') not in rows:
        raise ValueError('Missing EAxis value redirect')
    if not core_only and ('Function', '/Script/Engine.Actor:AddActorLocalOffset',
                          '/Script/Engine.Actor:K2_AddActorLocalOffset') not in rows:
        raise ValueError('Missing Actor member redirect')
    result = {}
    for path, size, fields in re.findall(r'\{ Struct = "([^"]+)", Size = (\d+), Fields = \[(.*?)\] \}', layouts, re.S):
        if path in result or (core_only and not path.startswith('/Script/CoreUObject.')):
            raise ValueError(f'Unexpected layout {path}')
        offset = 0
        result[path] = {}
        for name, start, width, wire in re.findall(r'Name = "([^"]+)", Offset = (\d+), Width = (\d+), Wire = "(\w+)"', fields):
            if offset != int(start) or int(width) * 8 != int(wire[1:]) or name in result[path]:
                raise ValueError(f'Invalid wire field {path}.{name}')
            result[path][name] = (offset, wire)
            offset += int(width)
        if not offset or offset != int(size):
            raise ValueError(f'Layout does not cover {path}')
    expected = {'/Script/CoreUObject.Vector': {'X': (0, 'f64'), 'Y': (8, 'f64'), 'Z': (16, 'f64')},
                '/Script/CoreUObject.Vector3f': {'Z': (8, 'f32')},
                '/Script/CoreUObject.Box': {'Min.X': (0, 'f64'), 'Max.Y': (32, 'f64'), 'IsValid': (48, 'u8')},
                '/Script/CoreUObject.Guid': {'A': (0, 'u32')},
                '/Script/CoreUObject.Uint64Point': {'Y': (8, 'u64')},
                '/Script/CoreUObject.Color': {'B': (0, 'u8'), 'R': (2, 'u8')}}
    if not core_only:
        expected['/Script/Engine.RichCurveKey'] = {'Time': (3, 'f32'), 'LeaveTangentWeight': (23, 'f32')}
    for path, fields in expected.items():
        if not fields.items() <= result.get(path, {}).items():
            raise ValueError(f'Wrong native layout {path}')


def check_defaults(text):
    check_native(text)
    types, defaults = text.split('\n  Defaults = [\n')
    defaults, structs = defaults.split('\n  StructDefaults = [\n')
    structs, pins = structs.split('\n  MaterialPins = [\n')
    pins, attributes = pins.split('\n  MaterialAttributes = [\n')
    attributes, slots = attributes.split('\n  PanelSlots = [\n')
    declared = re.findall(r'^    \{ Path = "([^"]+)", Kind = "Struct"', types, re.M)
    if re.findall(r'^    \{ Struct = "([^"]+)"', structs, re.M) != declared:
        raise ValueError('Missing or reordered struct defaults')
    if not re.search(r'Struct = "/Script/Engine.RichCurveKey", Values = \[\s*'
                     r'\{ Name = "InterpMode", Value = "RCIM_Linear"', structs):
        raise ValueError('Missing constructor default on RichCurveKey')
    texture = pins.split('Class = "/Script/Engine.MaterialExpressionTextureSample",')[1].split('\n    { Class')[0]
    if ('Name = "Apply View MipBias", Field = "AutomaticViewMipBiasValue"' not in texture
            or 'Name = "RGBA", Mask = 15' not in texture):
        raise ValueError('Missing material input or output bindings')
    if not re.search(r'Property = "MP_Roughness".*Default = \[0.5, 0, 0, 0\]', attributes):
        raise ValueError('Missing material roughness')
    if 'Panel = "/Script/UMG.CanvasPanel", Slot = "/Script/UMG.CanvasPanelSlot"' not in slots:
        raise ValueError('Missing canvas slot class')
    classes = set(re.findall(r'^    \{ Path = "([^"]+)", Kind = "Class"', types, re.M))
    objects = {}
    cdo_classes = set()
    for row in defaults.split('    { Class = "')[1:]:
        cls, path = row.split('\n')[0].split('", Object = "')
        path = path.split('"')[0]
        if path in objects:
            raise ValueError(f'Duplicate default object {path}')
        if ':' not in path:
            cdo_classes.add(cls)
        objects[path] = dict(re.findall(r'\{ Name = "([^"]+)", Value = "([^"]*)"', row))
    if cdo_classes != classes:
        raise ValueError('CDOs do not match the exported classes')
    for name, field, value in [('Actor', 'NetPriority', '1'), ('Pawn', 'NetPriority', '3'),
                               ('Character', 'NetPriority', '3'), ('Character', 'JumpMaxCount', '1'),
                               ('Character:CharMoveComp', 'MaxWalkSpeed', '600'),
                               ('Character:CollisionCylinder', 'CapsuleRadius', '34'),
                               ('Material', 'BlendMode', 'BLEND_Opaque')]:
        if objects[f'/Script/Engine.Default__{name}'].get(field) != value:
            raise ValueError(f'Expected {name}.{field} = {value}')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('editor', type=Path)
    parser.add_argument('project', type=Path)
    parser.add_argument('vsl', type=Path)
    args = parser.parse_args()
    schema = Path(__file__).resolve().parents[2] / 'ue_asset/profiles/built-in/bootstrap/ue_reflection.vsl'
    with tempfile.TemporaryDirectory(prefix='bootstrap test ') as folder:
        def export(modules, out, *options):
            command = [args.editor.resolve(), args.project.resolve(), '-run=VerySLBootstrap',
                       f'-Out={out}', f'-Modules={modules}', '-unattended', '-NullRHI',
                       '-NoSound', '-NoSplash', '-NoP4', '-stdout', *options]
            log = out.with_suffix('.log')
            with log.open('wb') as stream:
                run = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT, timeout=240)
            return run.returncode, log.read_bytes()

        templates = Path(folder) / 'templates.vsl'
        code, log = export('BlueprintGraph', templates, '-ProbeK2')
        if code:
            raise RuntimeError(log.decode(errors='replace')[-3000:])
        check_templates(templates)
        tags = Path(folder) / 'tags.vsl'
        code, log = export('GameplayTags', tags)
        if code:
            raise RuntimeError(log.decode(errors='replace')[-3000:])
        defaults = tags.read_text(encoding='utf-8').split('\n  Defaults = [\n')[1].split('\n  StructDefaults = [\n')[0]
        settings = defaults.split('Object = "/Script/GameplayTags.Default__GameplayTagsSettings"')[1].split('\n    { Class')[0]
        if 'Name = "ConfigFileName"' in settings:
            raise ValueError('Local gameplay tags config path leaked into defaults')

        for modules in ['Engine+CoreUObject+UMG', 'UMG+CoreUObject+Engine']:
            out = Path(folder) / f'{modules}.vsl'
            code, log = export(modules, out)
            if code:
                raise RuntimeError(log.decode(errors='replace')[-3000:])
            check_defaults(out.read_text(encoding='utf-8'))
        stable = Path(folder) / 'stable.vsl'
        changed = compare(Path(folder) / 'Engine+CoreUObject+UMG.vsl', out, stable)
        check_defaults(stable.read_text(encoding='utf-8'))
        for snapshot in [out, stable]:
            subprocess.run([args.vsl.resolve(), 'check', '--profile', schema, snapshot], check=True)
        original = out.read_bytes()
        text = original.decode('utf-8')
        paths = re.findall(r'^    \{ Path = "([^"]+)"', text, re.M)
        if not paths or len(paths) != len(set(paths)) or any(
                not p.startswith(('/Script/Engine.', '/Script/CoreUObject.', '/Script/UMG.')) for p in paths):
            raise ValueError('Missing, duplicate or unexpected module paths')
        for pattern in [r'Path = "/Script/Engine.Actor", Kind = "Class".*Super = "/Script/CoreUObject.Object"',
                        r'Path = "/Script/CoreUObject.Vector", Kind = "Struct"',
                        r'Kind = "Enum".*Values = \[', r'Kind = "ArrayProperty".*Element = \{',
                        r'Kind = "MapProperty".*Key = \{.*Value = \{',
                        r'Path = "/Script/Engine.KismetSystemLibrary:PrintString".*WorldContext = "WorldContextObject"',
                        r'Name = "SweepHitResult".*Direction = "Out".*Target = "/Script/Engine.HitResult"',
                        r'Name = "ReturnValue".*Direction = "Return"']:
            if not re.search(pattern, text):
                raise ValueError(f'Missing reflection data for {pattern}')
        core = Path(folder) / 'core.vsl'
        code, log = export('CoreUObject', core)
        if code:
            raise RuntimeError(log.decode(errors='replace')[-3000:])
        core_text = core.read_text(encoding='utf-8')
        check_native(core_text, core_only=True)
        modified = Path(folder) / 'modified.vsl'
        for marker in ['Wire = "f64"', '::AXIS_X"']:
            modified.write_text(core_text.replace(marker, 'changed', 1), encoding='utf-8')
            try:
                compare(core, modified, stable)
            except ValueError as exc:
                if 'Snapshot structure differs' not in str(exc):
                    raise
            else:
                raise ValueError(f'Stable snapshot accepted a change to {marker}')
        check_defaults(stable.read_text(encoding='utf-8'))
        for section in ['MaterialPins', 'MaterialAttributes', 'PanelSlots']:
            if f'  {section} = [\n  ]' not in core_text:
                raise ValueError(f'{section} leaked into the CoreUObject snapshot')
        code, log = export('Engine+MissingTestModule', out)
        if not code or b'No loaded reflected types for MissingTestModule' not in log or out.read_bytes() != original:
            raise ValueError('Invalid module must fail and preserve the previous snapshot')
        print(f'Bootstrap passed for {len(paths)} types, {changed} variable defaults')


if __name__ == '__main__':
    main()
