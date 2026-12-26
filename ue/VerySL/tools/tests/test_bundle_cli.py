"""Exercise the Python publisher and C++ loader together without an editor installation."""

from pathlib import Path
import subprocess
import sys
import tempfile

SCRIPTS_DIR = Path(__file__).resolve().parents[1] / 'scripts'
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import bootstrap_bundle as bb


def defaults(field, value):
    return (f'  Defaults = [\n    {{ Object = "/Script/Example.Default__Item", Class = "/Script/Example.Item", '
            f'Values = [{{ Name = "{field}", Value = "{value}" }}] }}\n  ]\n')


def test(cli, root):
    source = root / 'snapshot.vsl'
    out = root / 'test bundle'
    source.write_text(bb.HEADER.decode() + '"5.8"\n  Types = [\n'
                      '    { Path = "/Script/Example.Item", Kind = "Class" }\n'
                      '    { Path = "/Script/Other.Name", Kind = "Struct" }\n  ]\n'
                      + defaults('Count', '1') + '}\n', encoding='utf-8')
    manifest = bb.bundle(source, out, layout='module')
    index = out / 'manifest.vsl'
    fork, project = root / 'fork', root / 'project'
    for directory, value in [(fork, '2'), (project, '3')]:
        (directory / 'Example').mkdir(parents=True)
        (directory / 'Example/item.vsl').write_text('S : UEReflection {\n' + defaults('Count', value) + '}')
    args = ['--fork-bootstrap', fork, '--override-bootstrap', project]

    def check(expected, *options, error=None):
        p = subprocess.run([cli, 'defaults', out, '/Script/Example.Item', 'Count', *options],
                           capture_output=True, text=True)
        if error:
            assert p.returncode == 1 and error in p.stderr, (p.stderr, p.stdout)
        else:
            assert p.returncode == 0 and p.stdout.strip() == expected, (p.stderr, p.stdout)

    (out / 'modules/stale.vsl').write_text('invalid')
    check('1')
    check('2', *args[:2])
    check('3', *args)
    preview = [cli, 'bootstrap', out, '--pins', '/Script/BlueprintGraph.K2Node_ExecutionSequence']
    result = subprocess.run([*preview, '--outputs', '4'], capture_output=True, text=True, check=True)
    assert [row.split('\t')[1] for row in result.stdout.splitlines()[1:]] == [
        'execute', 'then_0', 'then_1', 'then_2', 'then_3']
    for options in [[], ['--outputs', '0'], ['--outputs', '-1'], ['--outputs', '3', '--inputs', '2']]:
        result = subprocess.run([*preview, *options], capture_output=True, text=True)
        assert result.returncode == 1 and not result.stdout, result
    fmt = [cli, 'bootstrap', out, '--pins', '/Script/BlueprintGraph.K2Node_FormatText']
    result = subprocess.run([*fmt, '--arg', 'Player', '--arg', 'Score'], capture_output=True, text=True, check=True)
    assert [row.split('\t')[1] for row in result.stdout.splitlines()[1:]] == ['Format', 'Result', 'Player', 'Score']
    assert 'source=Arguments' in result.stderr
    for options in [[], ['--arg', 'Format'], ['--arg', 'Same', '--arg', 'Same']]:
        result = subprocess.run([*fmt, *options], capture_output=True, text=True)
        assert result.returncode == 1 and not result.stdout, result
    extra = project / 'Example/other.vsl'
    extra.write_text(r'''S : UEReflection {
        K2Nodes = [{ Class = "/Script/Example.Item", Module = "Example", Status = "Probed" }]
        K2Actions = [
            { Class = "/Script/Example.Item", Action = "Z", Graph = "EventGraph", Static = false,
              Pins = [{ Name = "User", Direction = "In", Category = "string", Default = "a\tb\nc" }] }
            { Class = "/Script/Example.Item", Action = "Default", Graph = "EventGraph", Static = true,
              Pins = [{ Name = "Go", Direction = "Out", Category = "exec" }] }
        ]
    }''', encoding='utf-8')
    for module, count in [('Example', 2), ('Other', 0)]:
        report = subprocess.run([cli, 'bootstrap', out, *args, '--templates', '--module', module],
                                check=True, capture_output=True, text=True)
        rows = [line.split('\t') for line in report.stdout.splitlines()]
        assert len(rows) == count + 1 and all(len(row) == 15 for row in rows), rows
        if count:
            assert rows[1][2:6] == ['Default', 'Fixed', '0', 'Go']
            assert rows[2][3] == 'Initial' and rows[2][11] == r'a\tb\nc'
            assert 'fixed=1 initial=1 pins=2' in report.stderr
    extra.write_text('S : UEReflection {\n' + defaults('Size', '7') + '}')
    check('3', *args)
    extra.write_text('S : UEReflection {\n' + defaults('Count', '4') + '}')
    check(None, *args, error='duplicate default')
    clean = index.read_text()
    index.write_text(clean.replace('Version = 2', 'Version = 1'))
    check(None, error='unsupported bootstrap manifest')
    index.write_text(clean.replace('5.8', '5.7'))
    check(None, error='conflicting Engine')
    for bad in ['Example/../Example', 'Example/', 'Example\\child', 'C:Example']:
        index.write_text(clean.replace('modules/Example/', f'modules/{bad}/'))
        check(None, error='bootstrap')
    index.write_text(clean)
    shard = out / manifest['files'][0]['path']
    shard.write_bytes(shard.read_bytes().replace(b'"1"', b'"9"'))
    check(None, error='BLAKE3 mismatch')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as temp:
        test(sys.argv[1], Path(temp))
