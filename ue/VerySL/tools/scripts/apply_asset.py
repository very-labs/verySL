"""Stage an editor plan, verify it in a fresh process and optionally publish it."""

import argparse
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile
import uuid

from blake3 import blake3


def unique(pairs):
    result = {}
    keys = set()
    for key, value in pairs:
        if key.casefold() in keys:
            raise ValueError(f'duplicate plan key: {key}')
        keys.add(key.casefold())
        result[key] = value
    return result


def read_plan(path):
    if path.stat().st_size > 64 << 20:
        raise ValueError('oversized editor plan')
    plan = json.loads(path.read_text(encoding='utf-8'), object_pairs_hook=unique)
    if (not isinstance(plan, dict) or set(plan) != {'version', 'package', 'class', 'parent', 'rowStruct',
                                                   'sourceBlake3', 'steps'} or type(plan['version']) is not int or
            plan['version'] != 1 or not isinstance(plan['steps'], list) or not 0 < len(plan['steps']) <= 4096 or
            not all(isinstance(plan[key], str) and '\0' not in plan[key] for key in plan.keys() - {'version', 'steps'}) or
            not re.fullmatch(r'/Game/(?:\w+/)*\w+', plan['package']) or len(plan['package']) > 512 or
            not re.fullmatch(r'(?:[0-9a-f]{64})?', plan['sourceBlake3'])):
        raise ValueError('expected a compiled /Game/ plan')
    ids = {'asset', 'cdo'}
    for step in plan['steps']:
        if (not isinstance(step, dict) or set(step) != {'id', 'kind', 'fields'} or
                not all(isinstance(step[k], str) and re.fullmatch('[a-zA-Z_][a-zA-Z_0-9]{0,127}', step[k])
                        for k in ('id', 'kind')) or step['id'].lower() in ids or not isinstance(step['fields'], dict) or
                not all(isinstance(v, str) and '\0' not in v for v in step['fields'].values())):
            raise ValueError('invalid plan step or duplicate id')
        ids.add(step['id'].lower())
    return plan


def local(root, path):
    if not path.is_relative_to(root) or path.resolve() != path or path.is_symlink():
        raise ValueError(f'expected a project-local path without links: {path}')
    return path


def digest(path):
    if not path.is_file() or path.is_symlink() or not path.stat().st_size:
        raise ValueError(f'expected a nonempty regular file: {path}')
    return blake3().update_mmap(str(path)).hexdigest()


def check_target(root, path, expected):
    local(root, path)
    if path.parent.exists():
        conflicts = {path.with_suffix(s).name.casefold() for s in
                     ('.uasset', '.umap', '.uexp', '.ubulk', '.uptnl', '.m.ubulk', '.upayload')}
        for peer in path.parent.iterdir():
            if peer.name != path.name and peer.name.casefold() in conflicts:
                raise ValueError(f'conflicting package or sidecar: {peer}')
    if (digest(path) if path.exists() else '') != expected:
        raise ValueError(f'missing, stale or unexpected target: {path}')


def run_editor(editor, project, plan_path, stage, mode, log, extra):
    flags = {'stage': [], 'inventory': ['-Inventory'], 'verify': ['-Verify'], 'published': ['-Verify', '-Published']}[mode]
    args = [editor, project, '-run=VerySLApply', f'-Plan={plan_path}', f'-Stage={stage}', *flags,
            '-unattended', '-NullRHI', '-NoSound', '-NoSplash', '-NoP4', '-NoAnalytics', '-NoPythonPipInstall',
            '-NoLiveCoding', '-NoCrashDialog', '-stdout', '-FullStdOutLogOutput', *extra]
    with log.open('xb') as stream:
        result = subprocess.run(args, stdout=stream, stderr=subprocess.STDOUT)
    marker = b'VerySLApply: ' + {'stage': b'staged', 'inventory': b'inventory'}.get(mode, b'verified') + b' '
    with log.open('rb') as stream:
        if result.returncode or not any(marker in line for line in stream):
            stream.seek(0)
            details = []
            for line in stream:
                if any(key in line for key in (b'Error:', b'Fatal error', b'Ensure condition failed')):
                    details.append(line[:1024].decode('utf-8', 'replace').rstrip())
                    if len(details) == 6:
                        break
            raise RuntimeError(f'{mode} failed (exit {result.returncode}): {log}\n' + '\n'.join(details))


def install(root, path, data, expected):
    check_target(root, path, expected)
    path.parent.mkdir(parents=True, exist_ok=True)
    stream = tempfile.NamedTemporaryFile(dir=path.parent, delete=False, prefix='.vsl-')
    tmp = Path(stream.name)
    try:
        with stream:
            stream.write(data)
        if expected:
            mode = stat.S_IMODE(path.stat().st_mode)
            if not mode & 0o222:
                raise PermissionError(f'read-only asset: {path}')
            tmp.chmod(mode)
        check_target(root, path, expected)
        if expected:
            os.replace(tmp, path)
        else:
            os.link(tmp, path)
    finally:
        local(root, tmp).unlink(missing_ok=True)


def apply(editor, project, plan_path, publish=False, extra=(), offline=None):
    if offline is not None and publish:
        raise ValueError('offline candidates are verification-only; publication requires editor staging')
    project = Path(project).resolve(strict=True)
    if project.suffix != '.uproject' or not project.is_file():
        raise ValueError('expected a project file')
    plan = read_plan(Path(plan_path))
    root = project.parent
    target = root / 'Content' / (plan['package'][6:] + '.uasset')
    baseline = plan['sourceBlake3']
    check_target(root, target, baseline)
    saved = local(root, root / 'Saved' / 'VerySL')
    saved.mkdir(parents=True, exist_ok=True)
    stage = uuid.uuid4().hex
    job = local(root, saved / 'Runs' / stage)
    job.mkdir(parents=True)
    folder = local(root, saved / 'Stages' / stage)
    if folder.exists():
        raise ValueError('stage already exists')
    snapshot = job / 'plan.json'
    snapshot.write_text(json.dumps(plan, ensure_ascii=False), encoding='utf-8')
    pinned = digest(snapshot)
    candidate = folder / target.name

    def run(mode):
        if pinned != digest(snapshot):
            raise RuntimeError('plan changed before execution')
        run_editor(editor, project, snapshot, stage, mode, job / (mode + '.log'), extra)
        if pinned != digest(snapshot):
            raise RuntimeError('plan changed during execution')

    def staged():
        if {entry.name for entry in local(root, folder).iterdir()} != {candidate.name, 'inventory.json'}:
            raise ValueError('missing or unexpected staged files (single-file assets only)')
        return digest(candidate), digest(folder / 'inventory.json')

    lock = saved / 'apply.lock'
    lock.mkdir()
    try:
        check_target(root, target, baseline)
        if offline is None:
            run('stage')
        else:
            source = Path(offline)
            source = source.parent.resolve(strict=True) / source.name
            if not baseline or source.suffix != '.uasset' or source.samefile(target):
                raise ValueError('offline verification requires a separate candidate and a baseline')
            pinned_asset = digest(source)
            check_target(source.parent, source, pinned_asset)
            run('inventory')
            with local(root, candidate).open('xb') as output:
                output.write(source.read_bytes())
            if digest(candidate) != pinned_asset:
                raise RuntimeError('offline candidate changed while staging')
        seal = staged()
        run('verify')
        if staged() != seal:
            raise RuntimeError('staged files changed during verification')
        check_target(root, target, baseline)
        if not publish:
            return candidate
        original = target.read_bytes() if baseline else None
        if original is not None:
            if blake3(original).hexdigest() != baseline:
                raise RuntimeError('baseline changed during backup')
            backup = job / 'original.uasset'
            backup.write_bytes(original)
            if digest(backup) != baseline:
                raise RuntimeError('backup failed')
        data = candidate.read_bytes()
        if blake3(data).hexdigest() != seal[0]:
            raise RuntimeError('candidate changed before publication')
        install(root, target, data, baseline)
        try:
            check_target(root, target, seal[0])
            run('published')
            check_target(root, target, seal[0])
            if staged() != seal:
                raise RuntimeError('staged files changed during final verification')
        except BaseException:
            check_target(root, target, seal[0])
            if original is None:
                target.unlink()
            else:
                install(root, target, original, seal[0])
            check_target(root, target, baseline)
            raise
        return target
    finally:
        local(root, lock).rmdir()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('editor', type=Path)
    parser.add_argument('project', type=Path)
    parser.add_argument('plan', type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--publish', action='store_true', help='replace the target after verifying the editor-staged package')
    mode.add_argument('--offline', type=Path, help='verify a separate offline output without saving or publishing')
    args = parser.parse_args()
    try:
        print(apply(args.editor, args.project, args.plan, args.publish, offline=args.offline))
    except (OSError, RuntimeError, ValueError) as exc:
        sys.exit(f'apply: {exc}')


if __name__ == '__main__':
    main()
