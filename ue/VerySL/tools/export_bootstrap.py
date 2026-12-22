"""Export a module bundle from an editor project, with optional targeted refreshes."""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile

import bootstrap_bundle as bb
import stable_defaults


def export(editor, project, outdir, mode='full', modules=None, layout='compact',
           max_bytes=bb.MAX_BYTES, stable=False, probe_k2=False, include_config=False, gc=False):
    roots = [s.strip() for s in modules.split(',')] if modules is not None else []
    if any(not re.fullmatch(r'[a-zA-Z0-9_-]+', name) for name in roots):
        raise ValueError('Expected comma-separated module names')
    command = [str(editor), str(project.resolve()), '-run=VerySLBootstrap', '-unattended', '-NullRHI', '-NoP4']
    if probe_k2:
        command.append('-ProbeK2')
    if include_config:
        command.append('-IncludeConfig')
    partial = mode == 'incremental' and roots and (outdir / 'manifest.vsl').is_file()
    if partial:
        command.append('-Modules=' + '+'.join(roots))
    with tempfile.TemporaryDirectory(prefix='vsl-bootstrap-') as temp:
        def capture(name):
            path = Path(temp) / name
            subprocess.run([*command, f'-Out={path}'], check=True)
            return path

        source = capture('first.vsl')
        if stable:
            stable_file = Path(temp) / 'stable.vsl'
            changed = stable_defaults.compare(source, capture('second.vsl'), stable_file)
            print(f'Unstable defaults: {changed}')
            source = stable_file
        return bb.bundle(source, outdir, mode=mode, modules=modules, layout=layout,
                         max_bytes=max_bytes, gc=gc, require_complete=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('editor')
    parser.add_argument('project', type=Path)
    parser.add_argument('outdir', type=Path)
    parser.add_argument('--mode', choices=['full', 'incremental'], default='full')
    parser.add_argument('--modules', help='Comma-separated root modules to export or refresh')
    parser.add_argument('--layout', choices=['compact', 'module'], default='compact')
    parser.add_argument('--max-bytes', type=int, default=bb.MAX_BYTES)
    parser.add_argument('--stable', action='store_true', help='Compare two independent UE runs')
    parser.add_argument('--probe-k2', action='store_true')
    parser.add_argument('--include-config', action='store_true')
    parser.add_argument('--gc', action='store_true', help='Collect unused shards when no readers are active')
    try:
        result = export(**vars(parser.parse_args()))
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))
    print(f"{len(result['modules'])} modules in {len(result['files'])} files")
