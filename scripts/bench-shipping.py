#!/usr/bin/env python3
"""Benchmark shipping builds and runtime opens with only the Python standard library.

python3 scripts/bench-shipping.py --cli build/vsl --probe build/sdk-smoke/runtime_probe \
    --output build/shipping.json [--workspace DIR --profile FILE]

All bakes use disposable sources. Times include process startup, but exclude
fixture creation and byte comparisons. The probe's open_us excludes startup.
"""

import argparse
import json
import os
from pathlib import Path
import platform
import re
import shutil
from statistics import median
import subprocess
import tempfile
import time


EXAMPLES = ('01-minimal', '04-table', '05-anchors', '06-relations', '07-profile', '08-strings')
FANOUT_GROUP = 8


def run(command):
    start = time.perf_counter()
    proc = subprocess.run(command, capture_output=True, text=True)
    elapsed = round((time.perf_counter() - start) * 1000, 3)
    if proc.returncode:
        raise RuntimeError(f'{command[0]} exited {proc.returncode}: {proc.stderr or proc.stdout}')
    return elapsed, proc.stdout.strip()


def bake(args, source, output, jobs, full=False):
    cmd = [args.cli, 'bake', '--workspace', source, '--out', output, '--jobs', str(jobs)]
    if full:
        cmd.append('--full')
    for profile in args.profile:
        cmd.extend(['--profile', profile])
    elapsed, text = run(cmd)
    counts = re.search(r'\bbuilt=(\d+) reused=(\d+)\b', text)
    if not counts:
        raise RuntimeError(f'unexpected bake output: {text}')
    return dict(jobs=jobs, wall_ms=elapsed, built=int(counts[1]), reused=int(counts[2]))


def compare(a, b):
    """Compare actual bytes, including manifest and pack, without buffering a whole pack."""
    def names(root):
        return {p.relative_to(root) for p in root.rglob('*') if p.is_file()}

    left, right = names(a), names(b)
    if left != right:
        raise RuntimeError(f'output set mismatch: {sorted(left ^ right)[:5]}')
    for name in sorted(left):
        with (a / name).open('rb') as x, (b / name).open('rb') as y:
            while True:
                block = x.read(1024 * 1024)
                if block != y.read(1024 * 1024):
                    raise RuntimeError(f'byte mismatch in {name}')
                if not block:
                    break
    return len(left)


def measure(args, output):
    manifest = json.loads((output / 'manifest.json').read_text(encoding='utf-8'))
    member = max((e for e in manifest['entries'] if e['path'].endswith('.vslb')),
                 key=lambda e: (e['size'], e['path']))
    pack = output / 'shipping.vspk'
    samples = []
    for _ in range(args.opens):
        wall, text = run([args.probe, pack, 'measure', member['path']])
        fields = dict(item.split('=', 1) for item in text.split())
        sample = {k: float(v) if k == 'open_us' else int(v) for k, v in fields.items()}
        if sample['bytes'] != member['size'] or 'entries' not in sample:
            raise RuntimeError(f'unexpected runtime measurement: {text}')
        samples.append(dict(sample, wall_ms=wall))
    return dict(member=member['path'], pack_bytes=pack.stat().st_size, samples=samples,
                median_open_us=median(s['open_us'] for s in samples))


def prepare(args, source, case):
    source.mkdir()
    if case == 'generated':
        # One provider per group, with unrelated groups available for reuse.
        for i in range(args.documents):
            provider = i - i % FANOUT_GROUP
            doc = source / f'group{provider}' / f'doc{i}.vsl'
            doc.parent.mkdir(exist_ok=True)
            body = (f'using /doc{provider}\nCopy : int32 = ${{Amount}}\n'
                    if i != provider else 'Amount : int32 = 1\n')
            fields = ''.join(f'F{j} : int32 = {i+j}\n' for j in range(args.fields))
            doc.write_text(f'package /doc{i}\n{body}{fields}', encoding='utf-8')
        return
    if case == 'examples':
        root = Path(__file__).resolve().parents[1] / 'examples'
        files = [root / (name + '.vsl') for name in EXAMPLES]
    else:
        root = args.workspace
        files = [p for p in root.rglob('*') if p.suffix in ('.vsl', '.vslb') and p.is_file()]
        if not files:
            raise ValueError('workspace has no .vsl or .vslb documents')
    for path in files:
        if path.is_symlink() or root not in path.resolve().parents:
            raise ValueError(f'expected an ordinary workspace file: {path}')
        target = source / path.relative_to(root)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, target)


def edit_copy(source, case):
    if case == 'generated':
        path = source / 'group0/doc0.vsl'
        data = path.read_bytes().replace(b'Amount : int32 = 1', b'Amount : int32 = 2', 1)
        path.write_bytes(data)
        return 'change_provider', path.relative_to(source).as_posix()
    path = next(iter(sorted(source.rglob('*.vsl'))), None)
    if path is None:
        # A binary-only project can exercise addition without re-encoding its documents.
        path = source / 'ShippingBenchExtra.vsl'
        path.write_bytes(b'package /ShippingBenchExtra\nExtra : int32 = 1\n')
        return 'add_document', path.name
    with path.open('ab') as target:
        target.write(b'\nShippingBenchExtra : int32 = 1\n')
    return 'append_entry', path.relative_to(source).as_posix()


def benchmark(args, case):
    with tempfile.TemporaryDirectory(prefix='vsl-shipping-') as tmp:
        root = Path(tmp)
        source, reference, out = root / 'source', root / 'reference', root / 'out'
        prepare(args, source, case)
        size = sum(p.stat().st_size for p in source.rglob('*') if p.is_file())
        builds, checks = {}, {}

        def step(name, dest, jobs, full, expected):
            result = bake(args, source, dest, jobs, full)
            builds[name] = result
            if expected is not None and (result['built'], result['reused']) != expected:
                raise RuntimeError(f'{case}/{name}: expected built,reused={expected}, got {result}')
            return result

        serial = step('serial_full', reference, 1, True, None)
        n = serial['built']
        if not n or serial['reused']:
            raise RuntimeError(f'invalid serial baseline: {serial}')
        step('parallel_full', out, args.jobs, True, (n, 0))
        checks['parallel_vs_serial'] = compare(reference, out)
        step('unchanged', out, args.jobs, False, (0, n))
        checks['unchanged_vs_full'] = compare(reference, out)
        runtime = measure(args, out)
        edit, path = edit_copy(source, case)
        expected = None
        if case == 'generated':
            affected = min(n, FANOUT_GROUP)
            expected = (affected, n - affected)
        partial = step('partial', out, args.jobs, False, expected)
        after = n + int(edit == 'add_document')
        if not partial['built'] or partial['built'] + partial['reused'] != after:
            raise RuntimeError(f'invalid partial rebuild: {partial}')
        step('modified_full', root / 'clean', 1, True, (after, 0))
        checks['partial_vs_clean'] = compare(root / 'clean', out)
        return dict(case=case, documents=n, source_bytes=size, edit=edit, edited_file=path,
                    builds=builds, byte_identical_file_counts=checks, runtime=runtime)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('cli', 'probe', 'output'):
        parser.add_argument('--' + key, required=True, type=Path)
    parser.add_argument('--workspace', type=Path)
    parser.add_argument('--profile', type=Path, action='append', default=[])
    parser.add_argument('--documents', type=int, default=512)
    parser.add_argument('--fields', type=int, default=64)
    parser.add_argument('--jobs', type=int, default=min(8, max(2, os.cpu_count() or 2)))
    parser.add_argument('--opens', type=int, default=5)
    args = parser.parse_args()
    if min(args.opens, args.fields, args.documents) < 1 or not 2 <= args.jobs <= 1024:
        parser.error('positive counts required and --jobs must be in [2,1024]')
    dest = args.output.resolve()
    if args.workspace:
        args.workspace = args.workspace.resolve(strict=True)
        if not args.workspace.is_dir() or dest == args.workspace or args.workspace in dest.parents:
            parser.error('provide a workspace directory and a report outside it')
    inputs = [args.cli, args.probe, *args.profile]
    if args.output.is_symlink() or any(dest == path.resolve(strict=True) for path in inputs):
        parser.error('report must be separate from inputs and not a symlink')
    args.cli, args.probe = args.cli.resolve(), args.probe.resolve()
    cases = ['workspace'] if args.workspace else ['examples', 'generated']
    report = dict(schema_version=1, platform=platform.platform(), cpu_count=os.cpu_count(),
                  jobs=args.jobs, profiles=len(args.profile), cases=[benchmark(args, c) for c in cases])
    if not args.workspace:
        report.update(examples=EXAMPLES, generated_fields=args.fields, group_size=FANOUT_GROUP)
    dest.parent.mkdir(parents=True, exist_ok=True)
    # Replace the report instead of truncating a possible hard link to a source file.
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        staged = Path(tmp) / 'report.json'
        staged.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
        staged.replace(dest)


if __name__ == '__main__':
    main()
