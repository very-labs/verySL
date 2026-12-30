import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def run_cli(cli: str, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run([cli, *args], capture_output=True, text=True)


def check(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def empty_package(cli: str, root: Path) -> None:
    source = root / 'empty.uasset'
    magic = 0x9e2a83c1
    original = struct.pack('<I6i116xI', magic, -2, 864, 232, 0, 0, 144, magic)
    source.write_bytes(original)
    output = root / 'rebuilt.uasset'
    for view in ('asset', 'resolved'):
        for suffix in ('.vsl', '.vslb'):
            model = root / (view + suffix)
            r = run_cli(cli, 'export', source, '--view', view, '--out', model)
            check(r.returncode == 0, r.stderr)
            if suffix == '.vsl':
                lines = model.read_text(encoding='utf-8').strip().splitlines()
                check(lines[-1] == 'package /game/asset' and len(lines) == (2 if view == 'asset' else 1), str(lines))
            output.write_bytes(b'previous')
            r = run_cli(cli, 'rebuild', model, '--base', source, '--out', output)
            if view == 'asset':
                check(r.returncode == 0 and output.read_bytes() == original, r.stderr)
            else:
                check(r.returncode == 1 and 'SourceBlake3' in r.stderr and output.read_bytes() == b'previous', r.stderr)
    for view in ('raw', 'fields', 'diagnostic', 'package'):
        model = root / (view + '.vsl')
        r = run_cli(cli, 'export', source, '--view', view, '--out', model)
        check(r.returncode == 0, r.stderr)
        bound = view in ('raw', 'fields')
        check(('SourceBlake3' in model.read_text(encoding='utf-8')) == bound, view)
        output.write_bytes(b'previous')
        r = run_cli(cli, 'rebuild', model, '--base', source, '--out', output)
        check(r.returncode == (0 if bound else 1) and output.read_bytes() == (original if bound else b'previous'), r.stderr)
    for option in ('--edit-view', '--serialization-view', '--decode-props'):
        for args in (('export', source), ('patch', source, 'missing.vsld', '--out', output)):
            r = run_cli(cli, *args, option)
            check(r.returncode == 2 and 'unknown option' in r.stderr, r.stderr)
    source.write_bytes(original[:24])
    preserved = root / 'preserved.vsl'
    preserved.write_bytes(b'previous')
    for view in ('asset', 'resolved'):
        r = run_cli(cli, 'export', source, '--view', view, '--out', preserved)
        check(r.returncode == 1 and 'truncated' in r.stderr and preserved.read_bytes() == b'previous', r.stderr)


def payload_cases(cli: str, root: Path) -> None:
    source = root / ('tail.uasset' if os.name == 'nt' else 'test"tail.uasset')
    output = root / 'data.bin'
    raw = b'vsl-payload'
    digest = bytes.fromhex('def8d085ab981117767d783b6ce4a7460fe58bf244b6809e2caf0125357430f6')
    fcb = struct.pack('>II4BIQQ', 0xb7756362, 0x9a8b8097, 0, 0, 0, 0, 1, 11, 75) + digest + raw
    entries = [(digest[:20], 0, 75, 11, 0), (b'\xaa' * 20, 91000, 85, 21, 1), (b'\xbb' * 20, -1, -1, 31, 2)]
    table = b''.join(struct.pack('<20sqqq4xB', *item) for item in entries)
    header = struct.pack('<QIIQI', 0xd1c43b2e80a5f697, 2, 28 + len(table), len(fcb), len(entries))
    trailer = header + table + fcb
    original = bytes(48) + trailer + struct.pack('<QQI', 0x29bfca045138de76, len(trailer) + 20, 0x9e2a83c1)
    source.write_bytes(original)
    r = run_cli(cli, 'payload', source, '--json')
    check(r.returncode == 0, r.stderr)
    result = json.loads(r.stdout)
    local, remote, virtual = result['payloads']
    check(result['file'] == str(source) and local['codec'] == 'none' and local['rawSize'] == len(raw), r.stdout)
    check(remote['access'] == 'referenced' and remote['id'] == 'aa' * 20 and remote['offset'] == 91000 and
          remote['codec'] == 'unknown', r.stdout)
    check(virtual['access'] == 'virtualized' and virtual['id'] == 'bb' * 20 and virtual['rawSize'] == 31 and
          virtual['offset'] is None and virtual['compressedSize'] is None, r.stdout)
    r = run_cli(cli, 'payload', source, '--emit-ref', '--verbose')
    check(r.returncode == 0 and r.stdout.splitlines()[1:] == ['@' + 'aa' * 8, '@' + 'bb' * 8], r.stdout)
    for options, expected in [([], raw), (['--raw'], fcb)]:
        r = run_cli(cli, 'payload', source, '--get', '0', '--out', output, *options)
        check(r.returncode == 0 and output.read_bytes() == expected, r.stderr)
    for locator in ('1', '#2', '#-0', '0abc'):
        r = run_cli(cli, 'payload', source, '--get', locator, '--out', output)
        check(r.returncode == 1 and output.read_bytes() == fcb, 'invalid extraction overwrote output')
    r = run_cli(cli, 'payload', source, '--replace', '0', '--from', output, '--out', root / 'destination.uasset')
    check(r.returncode == 1 and 'magic' in r.stderr and source.read_bytes() == original and
          (root / 'destination.uasset').read_bytes() == b'previous', 'trailer alone must not pass package write validation')
    damaged = bytearray(original)
    damaged[-len(fcb) - 20 + 4] ^= 1
    source.write_bytes(damaged)
    r = run_cli(cli, 'payload', source, '--json')
    check(r.returncode == 1 and 'CRC' in r.stderr and not r.stdout, 'bad header produced a partial listing')
    r = run_cli(cli, 'payload', source, '--get', '0', '--raw', '--out', output)
    check(r.returncode == 1 and output.read_bytes() == fcb, 'bad header overwrote destination')


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: test_ue_cli.py <vsl-ue>", file=sys.stderr)
        return 2
    cli = sys.argv[1]
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        r = run_cli(cli, "deps", "/Game/A", "--mount", f"/Game={root}", "--is-a", "/Script/Test.A", "--is-a", "/Script/Test.B")
        check(r.returncode != 0 and "duplicate --is-a" in r.stderr, f"expected duplicate --is-a error: {r.stderr}")

        r = run_cli(cli, "deps", "/Game/A", "--mount", f"/Game={root}", "--fork-bootstrap", str(root / "fork.vsl"))
        check(r.returncode != 0 and "bootstrap overrides require --bootstrap" in r.stderr, f"expected bootstrap error: {r.stderr}")

        r = run_cli(cli, "bp", "uses", "/Game/A", "--mount", f"={root}")
        check(r.returncode != 0 and "expected /Root=Content" in r.stderr, f"expected empty mount root error: {r.stderr}")

        r = run_cli(cli, "bp", "impact", "/Game/A", "1", "--mount", f"/Game={root}", "--entry", "bad_pkg", "1")
        check(r.returncode != 0 and "expected package path for --entry" in r.stderr, f"expected entry error: {r.stderr}")

        r = run_cli(cli, "bp", "uses", "/Game/A", "--mount", f"/Game={root}", "--fork-bootstrap", str(root / "fork.vsl"))
        check(r.returncode != 0 and "bootstrap overrides require --bootstrap" in r.stderr, f"expected bp bootstrap error: {r.stderr}")

        r = run_cli(cli, "scan", str(root), "--limit")
        check(r.returncode == 2 and "missing value for --limit" in r.stderr, f"expected missing value error: {r.stderr}")
        r = run_cli(cli, 'scan', root)
        check(r.returncode == 0 and 'opaque=0, opaque children=0, reflected read-only=0' in r.stdout, r.stderr)
        r = run_cli(cli, 'inspect', root / 'asset.uasset', '--fork-bootstrap', root / 'fork.vsl')
        check(r.returncode == 2 and 'bootstrap overrides require --bootstrap' in r.stderr, r.stderr)

        source = root / 'input.uasset'
        source.write_bytes(b'incomplete')
        output = root / 'destination.uasset'
        output.write_bytes(b'previous')
        for args, expected in [
            (['rebuild', 'missing.vsl'], 2),
            (['patch', source, 'missing.vsld', '--mark-dirty'], 2),
            (['patch-prop', source, '--prop', 'X', '--array-index', '1x'], 2),
            (['patch-prop', source, '--prop', 'X', '--ordinal', '-1'], 2),
            (['patch-prop', source, '--prop', 'X', '--ordinal', '2x'], 2),
            (['patch-prop', source, '--prop', 'X', '--ordinal', '0', '--ordinal', '1'], 2),
            (['rm-prop', source, '--prop', 'X', '--ordinal', '1'], 2),
            (['add-prop', source, '--prop', 'X', '--allow-container-changes'], 2),
            (['patch-prop', source, '--prop', 'X', '--type', 'layout', '--value', '{}'], 2),
            (['rm-prop', source, '--prop', 'X', '--array-index', '-1'], 2),
            (['rm-prop', source, '--prop', 'X', '--dirty-manifest', output], 2),
            (['rm-prop', source, '--prop', 'X', '--dirty-manifest', source], 2),
            (['rm-prop', source, '--prop', 'X', '--dirty-manifest', ''], 2),
            (['rm-prop', source, '--prop', 'X', '--bootstrap', output], 2),
            (['rm-prop', source, '--prop', 'X', '--history-keep', '2', '--history-dir', root], 2),
            (['patch-prop', source, '--prop', 'X', '--raw'], 2),
            (['payload', source, '--replace', '', '--from', source], 2),
            (['payload', source, '--replace', '0', '--from', output], 2),
            (['payload', source, '--replace', '0', '--from', source, '--get', '0'], 2),
            (['payload', source, '--replace', '0', '--from', source, '--raw'], 2),
            (['payload', source, '--get', ''], 2),
            (['patch-prop', source, '--prop', 'X', '--type', 'i32', '--value', '0', '--export', '0', '--export', '1'], 2),
            (['export', source, '--ue5-ver', '1018extra'], 2),
            (['inspect', source], 2),
            (['rm-prop', source, '--prop', 'X'], 1),
            (['rebuild', source, '--base', source], 1),
        ]:
            r = run_cli(cli, *args, '--out', output)
            check(r.returncode == expected, f'{args}: {r.stderr}')
            check(output.read_bytes() == b'previous', 'rejection replaced existing output')
        r = run_cli(cli, 'export', source, '--out', root / '..' / root.name / source.name)
        check(r.returncode == 2 and 'differ' in r.stderr, 'input alias not rejected')
        for args in [
            ['export', source, '--mount', f'/Game={root}'],
            ['export', source, '--view', 'resolved', '--mount', f'/Game={root}', '--mount', f'/Game={root}'],
            ['export', source, '--view', 'resolved', '--mount', f'/Script={root}'],
            ['export', source, '--view', 'resolved', '--mount', f'/Game/../Tmp={root}'],
            ['export', source, '--view', 'resolved', '--view', 'fields'],
            ['export', source, '--view', 'default'],
            ['patch', source, 'delta.vsld', '--view', 'diagnostic'],
            ['patch', source, 'delta.vsld', '--view', 'resolved'],
        ]:
            check(run_cli(cli, *args).returncode == 2, f'invalid resolved export accepted: {args}')
        for options in (['--raw'], ['--json', '--emit-ref'], ['--verbose'], ['--get', '0'], ['--from', source]):
            r = run_cli(cli, 'payload', source, *options)
            check(r.returncode == 2, r.stderr)
        check(source.read_bytes() == b'incomplete', 'input overwritten')
        empty_package(cli, root)
        payload_cases(cli, root)

    print("UE CLI checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
