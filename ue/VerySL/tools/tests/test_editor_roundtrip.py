import argparse
import json
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import NamedTuple


class Case(NamedTuple):
    cls: str
    factory: str
    prop: str
    field: str
    kind: str
    before: object
    after: object
    guard: str
    stable: object


CASES = (
    Case('PhysicalMaterial', 'PhysicalMaterialFactoryNew', 'Friction', 'friction',
         'f32', 0.25, 0.75, 'restitution', 0.125),
    Case('TextureRenderTarget2D', 'TextureRenderTargetFactoryNew', 'SizeX', 'size_x',
         'i32', 128, 256, 'size_y', 64),
    Case('Material', 'MaterialFactoryNew', 'TwoSided', 'two_sided',
         'bool', True, False, 'opacity_mask_clip_value', 0.25),
    Case('Blueprint', 'BlueprintFactory', 'BlueprintDescription', 'blueprint_description',
         'str', 'Seed', 'Expanded offline description', 'blueprint_category', 'Stable'),
    Case('MaterialInstanceConstant', 'MaterialInstanceConstantFactoryNew', 'bOverridePhysMaterial',
         'override_phys_material', 'bool', True, False, 'override_blendable_priority', True),
    Case('DataTable', 'DataTableFactory', 'ImportKeyField', 'import_key_field',
         'str', 'Row', 'ExpandedRowKey', 'ignore_missing_fields', True),
    Case('UserDefinedEnum', 'EnumFactory', 'EnumDescription', 'EnumDescription',
         'vsl', 'Before', 'Expanded enum description', 'Guard', 'Fixed'),
    Case('ReverbEffect', 'ReverbEffectFactory', 'DecayTime', 'decay_time',
         'f32', 0.5, 2.25, 'density', 0.75),
    Case('SoundMix', 'SoundMixFactory', 'Duration', 'duration',
         'f32', 3.25, 6.5, 'fade_out_time', 0.125),
)


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def editor(root, stage, mode):
    import unreal

    assets = unreal.get_editor_subsystem(unreal.EditorAssetSubsystem)
    if stage in ('bulk_control', 'bulk_edited'):
        texture = assets.load_asset('/Game/' + mode)
        check(isinstance(texture, unreal.Texture2D), 'expected Texture2D')
        bias = texture.get_editor_property('lod_bias')
        check(bias == int(stage == 'bulk_edited'), 'unexpected LOD bias')
        task = unreal.AssetExportTask()
        task.object = texture
        task.filename = str(root / (stage + '.png'))
        task.automated = True
        task.prompt = False
        check(unreal.Exporter.run_asset_export_task(task), 'cannot read texture source')
        (root / (stage + '.json')).write_text(json.dumps({'lod_bias': bias}), encoding='utf-8')
        return
    tools = unreal.AssetToolsHelpers.get_asset_tools()
    results = {}
    for case in CASES:
        for variant in ('Control', 'Edited'):
            name = case.cls + variant
            if stage == 'create':
                maker = getattr(unreal, case.factory)()
                if case.cls == 'Blueprint':
                    maker.set_editor_property('parent_class', unreal.PlayerStart)
                if case.cls == 'DataTable':
                    maker.set_editor_property('struct', unreal.load_object(None, '/Script/Engine.MirrorTableRow'))
                cls = (unreal.load_class(None, '/Script/Engine.UserDefinedEnum')
                       if case.cls == 'UserDefinedEnum' else getattr(unreal, case.cls))
                obj = tools.create_asset(name, '/Game', cls, maker)
                check(obj, f'create {name}')
                if case.cls == 'UserDefinedEnum':
                    obj.set_editor_property(case.field, unreal.Text(case.before))
                    assets.set_metadata_tag(obj, case.guard, case.stable)
                else:
                    obj.set_editor_property(case.field, case.before)
                    obj.set_editor_property(case.guard, case.stable)
                if case.cls == 'TextureRenderTarget2D':
                    obj.set_editor_property('clear_color', unreal.LinearColor(0.25, 0.5, 0.125, 1.0))
                if case.cls == 'DataTable':
                    csv = 'Row,Name,MirroredName,MirrorEntryType,bEnabled\nPair,Left,Right,Bone,True\n'
                    check(unreal.DataTableFunctionLibrary.fill_data_table_from_csv_string(obj, csv), name)
            else:
                obj = assets.load_asset('/Game/' + name)
            check(obj and obj.get_class().get_name() == case.cls, f'load {name}')
            changed = stage != 'create' and variant == 'Edited'
            value = case.after if changed else case.before
            expected = [value, case.stable]
            if case.cls == 'UserDefinedEnum':
                actual = [str(obj.get_editor_property(case.field)), assets.get_metadata_tag(obj, case.guard)]
            else:
                actual = [obj.get_editor_property(case.field), obj.get_editor_property(case.guard)]
            check(actual == expected, f'{stage} {name}: {actual} != {expected}')
            if case.cls == 'TextureRenderTarget2D':
                color = obj.get_editor_property('clear_color')
                red = 0.75 if changed and mode == 'patch' and os.environ.get('VSL_EDITOR_LAYOUT') == '1' else 0.25
                check((color.r, color.g, color.b, color.a) == (red, 0.5, 0.125, 1.0), f'{stage} {name}: {color}')
                actual.extend((color.r, color.g, color.b, color.a))
            if case.cls == 'DataTable':
                tables = unreal.DataTableFunctionLibrary
                check([str(n) for n in tables.get_data_table_row_names(obj)] == ['Pair'], name)
                expected_cell = 'Left' if changed and mode == 'rebuild' else 'Right'
                cell = list(tables.get_data_table_column_as_string(obj, 'MirroredName'))
                check(cell == [expected_cell], f'{stage} {name}.MirroredName: {cell} != {[expected_cell]}')
                check(list(tables.get_data_table_column_as_string(obj, 'Name')) == ['Left'], name)
                actual.extend(cell)
            if case.cls == 'MaterialInstanceConstant':
                parent = assets.load_asset('/Game/Material' + variant)
                if stage == 'create':
                    unreal.MaterialEditingLibrary.set_material_instance_parent(obj, parent)
                check(parent and obj.get_editor_property('parent') == parent, f'parent {name}')
            if case.cls == 'Material':
                reference = assets.load_asset('/Game/PhysicalMaterial' + variant)
                if stage == 'create':
                    obj.set_editor_property('phys_material', reference)
                check(reference and obj.get_editor_property('phys_material') == reference, f'reference {name}')
            if case.cls == 'Blueprint':
                if stage != 'verify':
                    unreal.BlueprintEditorLibrary.compile_blueprint(obj)
                generated = obj.generated_class()
                check(generated and generated.get_name() == name + '_C', f'generated class {name}')
                default = unreal.get_default_object(generated)
                if stage == 'create':
                    default.set_editor_property('tags', ['Fixture'])
                    default.set_editor_property('player_start_tag', 'InitialStart')
                tags = [str(t) for t in default.get_editor_property('tags')]
                check(tags == ['InitialStart' if changed else 'Fixture'], f'{stage} {name}.Tags: {tags}')
                tag = str(default.get_editor_property('player_start_tag'))
                updated = 'OfflineStart' if mode == 'patch' else 'Fixture'
                check(tag == (updated if changed else 'InitialStart'), f'{stage} {name}.PlayerStartTag: {tag}')
                actual.extend((tag, tags))
            if stage != 'verify':
                check(assets.save_loaded_asset(obj, False), f'save {name}')
            results[name] = actual
    (root / (stage + '.json')).write_text(json.dumps(results), encoding='utf-8')


def run_stage(commandlet, project, stage, mode, check_layout):
    root = project.parent
    script = root / 'probe.py'
    args = [commandlet, project, '-run=PythonScript', f'-script="{script}"',
            '-unattended', '-nullrhi', '-nosplash', '-nosound', '-nop4', '-NoAnalytics',
            '-NoPythonPipInstall', '-NoLiveCoding', '-NoCrashDialog', '-NoZenAutoLaunch',
            '-DDC=Roundtrip', '-DDC-ForceMemoryCache', '-NoShaderCompile', '-stdout', '-FullStdOutLogOutput']
    log = root / (stage + '.log')
    print('UE:', stage, flush=True)
    with log.open('wb') as stream:
        result = subprocess.run(args, cwd=root, env=dict(os.environ, VSL_EDITOR_STAGE=stage, VSL_EDITOR_MODE=mode,
                                                       VSL_EDITOR_LAYOUT='1' if check_layout else '0'),
                                stdout=stream, stderr=subprocess.STDOUT, timeout=300)
    report = root / (stage + '.json')
    if result.returncode or not report.is_file():
        raise RuntimeError(f'{stage}: exit {result.returncode}\n{log.read_text(errors="replace")[-5000:]}')
    print(report.read_text(encoding='utf-8'), flush=True)


def literal(case, value):
    if case.cls == 'UserDefinedEnum':
        return '{ History = "None", Invariant = ' + json.dumps(value) + ' }'
    return json.dumps(value)


def patch(cli, case, source, dest):
    value = case.after if case.kind == 'str' else literal(case, case.after)
    args = [cli, 'patch-prop', source, '--export', source.stem, '--type', case.kind,
            '--value', value, '--out', dest, '--prop']
    return [*args, 'NonexistentField'], [*args, case.prop]


def rebuild(cli, case, source, dest):
    model = dest.with_suffix('.vsl')
    invalid = dest.with_suffix('.invalid.vsl')
    subprocess.run([cli, 'export', source, '--view', 'fields', '--out', model], check=True)
    subprocess.run([cli, 'rebuild', model, '--base', source, '--out', dest.with_suffix('.unchanged')], check=True)
    check(source.read_bytes() == dest.with_suffix('.unchanged').read_bytes(), f'lossy rebuild: {source.name}')
    text = model.read_text(encoding='utf-8')
    dest.with_suffix('.base.vsl').write_text(text, encoding='utf-8')
    fields = list(re.finditer(rf'(?m)^[ \t]*({re.escape(case.prop)})\s*=\s*(.+)$', text))
    check(len(fields) == 1, f'expected one {case.prop} in {source.name}')
    field = fields[0]
    check(field[2] == literal(case, case.before), f'unexpected {case.prop}: {field[2]}')
    rejected = text[:field.start(1)] + 'NonexistentField' + text[field.end(1):]
    text = text[:field.start(2)] + literal(case, case.after) + text[field.end(2):]
    if case.cls == 'DataTable':
        check(text.count('MirroredName = "Right"') == 1, 'expected one MirroredName cell')
        rejected = text.replace('MirroredName = "Right"', 'MirroredName = true')
        text = text.replace('MirroredName = "Right"', 'MirroredName = "Left"')
    if case.cls == 'Blueprint':
        check(text.count('PlayerStartTag = "InitialStart"') == 1, 'expected one PlayerStartTag')
        text = text.replace('PlayerStartTag = "InitialStart"', 'PlayerStartTag = "Fixture"')
        tags = list(re.finditer(r'(?m)^\s*Tags\s*=\s*\[\s*("Fixture")\s*\]', text))
        check(len(tags) == 1, 'expected one CDO Tags array')
        tag = tags[0]
        rejected = text[:tag.start(1)] + 'true' + text[tag.end(1):]
        text = text[:tag.start(1)] + '"InitialStart"' + text[tag.end(1):]
    invalid.write_text(rejected, encoding='utf-8')
    model.write_text(text, encoding='utf-8')
    args = ['--base', source, '--out', dest]
    return [cli, 'rebuild', invalid, *args], [cli, 'rebuild', model, *args]


def compare_delta(cli, vsl, source, dest):
    delta = dest.with_suffix('.vsld')
    patched = dest.with_suffix('.patched')
    subprocess.run([vsl, 'diff', dest.with_suffix('.base.vsl'), dest.with_suffix('.vsl'), '--out', delta],
                   check=True, stdout=subprocess.DEVNULL)
    args = [cli, 'patch', source, delta, '--view', 'fields', '--out', patched]
    subprocess.run(args, check=True)
    check(patched.read_bytes() == dest.read_bytes(), f'delta differs from rebuild: {source.name}')
    stale = subprocess.run([cli, 'patch', dest, delta, '--view', 'fields', '--out', patched], capture_output=True)
    check(stale.returncode != 0 and patched.read_bytes() == dest.read_bytes(), f'stale patch: {source.name}')


def checked_write(source, dest, invalid, valid):
    original = source.read_bytes()
    history = dest.with_suffix('.history')
    manifest = dest.with_suffix('.dirty.json') if valid[1] == 'patch-prop' else None
    extra = ['--dirty-manifest', manifest] if manifest else []
    options = [*extra, '--history-dir', history, '--history-keep', '1']

    def sidecars():
        paths = list(history.glob('*'))
        if manifest and manifest.exists():
            paths.append(manifest)
        return {path: path.read_bytes() for path in paths}

    before = sidecars()
    rejected = subprocess.run([*invalid, *options], capture_output=True)
    check(rejected.returncode == 1 and not dest.exists(), f'expected rejection: {source.name} {rejected.stderr}')
    check(source.read_bytes() == original and sidecars() == before, f'rejected edit modified {source.name}')
    dest.write_bytes(original)
    blocked = dest.with_suffix('.blocked')
    blocked.write_bytes(b'not a directory')
    failed = subprocess.run([*valid, *extra, '--history-dir', blocked], capture_output=True)
    check(failed.returncode == 1 and dest.read_bytes() == original and source.read_bytes() == original
          and blocked.read_bytes() == b'not a directory' and sidecars() == before,
          f'failed history write damaged {source.name}: {failed.stderr}')
    subprocess.run([*valid, *options], check=True)
    edited = dest.read_bytes()
    check(edited != original and source.read_bytes() == original, f'wrong edit target: {source.name}')
    archives = list(history.iterdir())
    check(len(archives) == 1 and archives[0].read_bytes() == original, f'wrong history: {source.name}')
    if manifest:
        entries = json.loads(manifest.read_bytes())['entries']
        reason = f'patch-prop {valid[valid.index("--export") + 1]}.{valid[valid.index("--prop") + 1]}'
        check(len(entries) == 1 and entries[0]['package'] == str(dest) and entries[0]['reason'] == reason
              and entries[0]['action'] == 'rescan_asset_registry', f'unexpected manifest: {entries}')
    saved = sidecars()
    rejected = subprocess.run([*invalid, *options], capture_output=True)
    check(rejected.returncode == 1 and dest.read_bytes() == edited and source.read_bytes() == original
          and sidecars() == saved, f'rejected edit damaged {source.name}: {rejected.stderr}')


def check_material_reference(cli, source, dest, bootstrap):
    model = dest.with_suffix('.reference.vsl')
    subprocess.run([cli, 'export', source, '--view', 'fields', '--out', model], check=True)
    text = model.read_text(encoding='utf-8')
    refs = re.findall(r'(?m)^\s*PhysMaterial\s*=\s*"Import:(-\d+):PhysicalMaterialEdited"', text)
    check(len(refs) == 1, 'expected a single physical material import')
    args = ['--export', source.stem, '--prop', 'PhysMaterial', '--type', 'obj']
    old = source.read_bytes()
    invalid = subprocess.run([cli, 'patch-prop', source, *args, '--value', '1', '--bootstrap', bootstrap, '--out', dest],
                             capture_output=True)
    check(invalid.returncode == 1 and not dest.exists() and source.read_bytes() == old and
          b'incompatible object type' in invalid.stderr, f'wrong object type not rejected: {invalid.stderr}')
    subprocess.run([cli, 'patch-prop', source, *args, '--value', '0', '--out', dest], check=True)
    check(dest.read_bytes() != old, 'clearing material reference had no effect')
    restored = dest.with_suffix('.restored.uasset')
    subprocess.run([cli, 'patch-prop', dest, *args, '--value', refs[0], '--bootstrap', bootstrap, '--out', restored], check=True)
    check(restored.read_bytes() == old and source.read_bytes() == old, 'material reference did not roundtrip')
    cleared = dest.with_suffix('.cleared.vsl')
    subprocess.run([cli, 'export', dest, '--view', 'fields', '--bootstrap', bootstrap, '--out', cleared], check=True)
    text = cleared.read_text(encoding='utf-8')
    check(text.count('PhysMaterial = null') == 1, 'material reference did not clear')
    text = text.replace('PhysMaterial = null', f'PhysMaterial = "Import:{refs[0]}:PhysicalMaterialEdited"')
    cleared.write_text(text, encoding='utf-8')
    rebuilt = dest.with_suffix('.rebuilt.uasset')
    subprocess.run([cli, 'rebuild', cleared, '--base', dest, '--bootstrap', bootstrap, '--out', rebuilt], check=True)
    check(rebuilt.read_bytes() == old, 'model reference edit differs from property patch')
    removed = dest.with_suffix('.removed.uasset')
    added = dest.with_suffix('.added.uasset')
    subprocess.run([cli, 'rm-prop', source, '--export', source.stem, '--prop', 'PhysMaterial', '--out', removed], check=True)
    add = [cli, 'add-prop', removed, *args, '--bootstrap', bootstrap, '--out', added, '--value']
    wrong = subprocess.run([*add, '1'], capture_output=True)
    check(wrong.returncode == 1 and not added.exists() and b'incompatible object type' in wrong.stderr,
          f'added invalid material reference: {wrong.stderr}')
    subprocess.run([*add, refs[0]], check=True)
    added.replace(source)


def edit_packages(cli, root, edit, vsl, bootstrap):
    for case in CASES:
        name = case.cls + 'Edited'
        source = root / 'Content' / (name + '.uasset')
        original = source.read_bytes()
        dest = root / (name + '.uasset')
        invalid, valid = edit(cli, case, source, dest)
        checked_write(source, dest, invalid, valid)
        if edit is rebuild and vsl:
            compare_delta(cli, vsl, source, dest)
        check(source.read_bytes() == original, f'input changed: {name}')
        dest.replace(source)
        if edit is patch and case.cls == 'Material' and bootstrap:
            check_material_reference(cli, source, dest, bootstrap)
        if edit is patch and case.cls == 'TextureRenderTarget2D' and bootstrap:
            args = [cli, 'patch-prop', source, '--bootstrap', bootstrap, '--export', name, '--prop', 'ClearColor',
                    '--type', 'layout', '--out', dest, '--value']
            rejected = subprocess.run([*args, '{ Missing = 0.75 }'], capture_output=True)
            check(rejected.returncode == 1 and not dest.exists(), 'unknown layout field was accepted')
            subprocess.run([*args, '{ R = 0.75 }'], check=True)
            dest.replace(source)
        if edit is patch and case.cls == 'PhysicalMaterial' and bootstrap:
            common = ['--export', name, '--prop', 'Restitution']
            subprocess.run([cli, 'rm-prop', source, *common, '--out', dest], check=True)
            restored = dest.with_suffix('.restored')
            subprocess.run([cli, 'add-prop', dest, *common, '--bootstrap', bootstrap, '--type', 'f32',
                            '--value', '0.125', '--out', restored], check=True)
            restored.replace(source)
        if edit is patch and case.cls == 'Blueprint':
            subprocess.run([cli, 'patch-prop', source, '--export', f'Default__{name}_C', '--prop',
                            'PlayerStartTag', '--type', 'name', '--value', 'OfflineStart', '--out', dest], check=True)
            dest.replace(source)
            args = [cli, 'patch-prop', source, '--export', f'Default__{name}_C', '--prop', 'Tags',
                    '--type', 'vsl', '--out', dest, '--value']
            checked_write(source, dest, [*args, '[true]'], [*args, '["InitialStart"]'])
            dest.replace(source)


def make_project(root):
    (root / 'Content').mkdir()
    (root / 'Config').mkdir()
    (root / 'Config' / 'DefaultEngine.ini').write_text(
        '[DerivedDataCacheGraphs]\nRoundtrip=(Local=(Type=FileSystem, Path="%GAMEDIR%DerivedDataCache"))\n',
        encoding='utf-8')
    project = root / 'Roundtrip.uproject'
    project.write_text(json.dumps({'FileVersion': 3, 'DisableEnginePluginsByDefault': True,
                                   'Plugins': [{'Name': name, 'Enabled': True} for name in
                                               ('PythonScriptPlugin', 'EditorScriptingUtilities')]}), encoding='utf-8')
    shutil.copyfile(__file__, root / 'probe.py')
    return project


def texture_roundtrip(cli, commandlet, texture, bootstrap):
    with tempfile.TemporaryDirectory(prefix='VslTexture') as tmp:
        root = Path(tmp).resolve()
        project = make_project(root)
        dest = root / 'Content' / texture.name
        original = texture.read_bytes()
        dest.write_bytes(original)
        run_stage(commandlet, project, 'bulk_control', texture.stem, False)
        check(dest.read_bytes() == original, 'control was resaved')
        edited = root / 'edited.uasset'
        args = [cli, 'add-prop', dest, '--export', texture.stem, '--prop', 'LODBias', '--type', 'i32', '--value', '1',
                '--bootstrap', bootstrap, '--out', edited]
        failure = subprocess.run(args, capture_output=True)
        check(failure.returncode == 1 and b'cannot relocate absolute' in failure.stderr and not edited.exists(),
              'expected a protected absolute texture source without LODBias')
        subprocess.run([*args, '--relocate-verified-bulk'], check=True)
        candidate = edited.read_bytes()
        check(len(candidate) > len(original) and dest.read_bytes() == original, 'expected a separate expanded texture')
        dest.write_bytes(candidate)
        run_stage(commandlet, project, 'bulk_edited', texture.stem, False)
        check(dest.read_bytes() == candidate and texture.read_bytes() == original, 'verification changed an input')
        pixels = (root / 'bulk_control.png').read_bytes()
        check(pixels.startswith(b'\x89PNG\r\n\x1a\n') and pixels == (root / 'bulk_edited.png').read_bytes(),
              'relocated texture source differs')


def roundtrip(cli, commandlet, edit, vsl, bootstrap):
    print('Offline editor:', edit.__name__, flush=True)
    with tempfile.TemporaryDirectory(prefix='VslEditor') as tmp:
        root = Path(tmp).resolve()
        project = make_project(root)
        run_stage(commandlet, project, 'create', edit.__name__, bool(bootstrap))
        controls = {root / 'Content' / (case.cls + 'Control.uasset') for case in CASES}
        originals = {path: path.read_bytes() for path in controls}
        edit_packages(cli, root, edit, vsl, bootstrap)
        for path, data in originals.items():
            check(path.read_bytes() == data, f'control changed: {path.name}')
        packages = controls | {root / 'Content' / (case.cls + 'Edited.uasset') for case in CASES}
        for path in packages:
            os.utime(path, (1_000_000_000, 1_000_000_000))
        run_stage(commandlet, project, 'resave', edit.__name__, bool(bootstrap))
        for path in packages:
            check(path.stat().st_mtime > 1_000_000_000, f'not resaved: {path.name}')
        run_stage(commandlet, project, 'verify', edit.__name__, bool(bootstrap))


def main():
    parser = argparse.ArgumentParser(description='Validate offline edits in a fresh Unreal project.')
    parser.add_argument('cli', type=Path, help='vsl-ue executable')
    parser.add_argument('commandlet', type=Path, help='UnrealEditor-Cmd executable')
    parser.add_argument('--vsl', type=Path, help='compare VSLD patch and rebuild outputs')
    parser.add_argument('--bootstrap', type=Path, help='also exercise native layout and reflected add/remove')
    parser.add_argument('--mode', choices=('patch', 'rebuild', 'both', 'bulk'), default='patch')
    parser.add_argument('--texture', type=Path, help='uncompressed absolute Texture2D fixture without a saved LODBias')
    args = parser.parse_args()
    if args.mode == 'bulk':
        if not args.texture or not args.bootstrap:
            parser.error('bulk requires --texture and --bootstrap')
        texture_roundtrip(args.cli.resolve(strict=True), args.commandlet.resolve(strict=True),
                          args.texture.resolve(strict=True), args.bootstrap.resolve(strict=True))
    for edit in (patch, rebuild):
        if args.mode in ('both', edit.__name__):
            roundtrip(args.cli.resolve(strict=True), args.commandlet.resolve(strict=True), edit, args.vsl, args.bootstrap)


if __name__ == '__main__':
    if 'VSL_EDITOR_STAGE' in os.environ:
        editor(Path(__file__).parent, os.environ['VSL_EDITOR_STAGE'], os.environ['VSL_EDITOR_MODE'])
    else:
        main()
