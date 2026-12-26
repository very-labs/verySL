"""Opt-in cross-platform UBT PostBuildSteps wrapper for VerySL bootstrap export."""

import argparse
import os
from pathlib import Path
import sys


def editor_cmd_path(engine_dir: Path, platform: str) -> Path:
    exe = 'UnrealEditor-Cmd.exe' if platform == 'Win64' else 'UnrealEditor-Cmd'
    return engine_dir / 'Binaries' / platform / exe


def is_enabled(env=None) -> bool:
    source = os.environ if env is None else env
    return source.get('VSL_AUTO_EXPORT_BOOTSTRAP', '').strip() == '1'


def resolve_uproject(project_dir: Path, project_name: str | None) -> Path | None:
    if project_name:
        candidate = project_dir / f'{project_name}.uproject'
        return candidate if candidate.is_file() else None
    matches = sorted(project_dir.glob('*.uproject'))
    return matches[0] if len(matches) == 1 else None


def run_postbuild(engine_dir: Path,
                  project_dir: Path,
                  platform: str,
                  target_type: str,
                  project_name: str | None = None,
                  env=None,
                  exporter=None) -> int:
    source = os.environ if env is None else env
    if target_type != 'Editor':
        return 0
    if not is_enabled(source):
        return 0

    editor = editor_cmd_path(engine_dir, platform)
    if not editor.is_file():
        print(f'VerySL postbuild: editor binary not found: {editor}', file=sys.stderr)
        return 0

    uproject = resolve_uproject(project_dir, project_name)
    if uproject is None:
        print(f'VerySL postbuild: project file not found in: {project_dir}', file=sys.stderr)
        return 0

    out_env = source.get('VSL_BOOTSTRAP_OUT', '').strip()
    outdir = Path(out_env) if out_env else project_dir / 'Saved' / 'VerySL' / 'bootstrap'
    mode = source.get('VSL_BOOTSTRAP_MODE', 'incremental').strip() or 'incremental'
    modules = source.get('VSL_BOOTSTRAP_MODULES', '').strip() or None
    stable = source.get('VSL_BOOTSTRAP_STABLE', '').strip() == '1'
    probe_k2 = source.get('VSL_BOOTSTRAP_PROBE_K2', '').strip() == '1'
    include_config = source.get('VSL_BOOTSTRAP_INCLUDE_CONFIG', '').strip() == '1'

    if exporter is None:
        scripts_dir = str(Path(__file__).resolve().parents[1] / 'scripts')
        if scripts_dir not in sys.path:
            sys.path.insert(0, scripts_dir)
        import export_bootstrap
        exporter = export_bootstrap.export

    result = exporter(
        editor,
        uproject,
        outdir,
        mode=mode,
        modules=modules,
        stable=stable,
        probe_k2=probe_k2,
        include_config=include_config,
    )
    print(f"VerySL postbuild: exported {len(result['modules'])} modules into {outdir}")
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--engine-dir', type=Path, required=True)
    parser.add_argument('--project-dir', type=Path, required=True)
    parser.add_argument('--project-name', default=None)
    parser.add_argument('--platform', required=True)
    parser.add_argument('--target-type', required=True)
    args = parser.parse_args(argv)
    return run_postbuild(
        engine_dir=args.engine_dir,
        project_dir=args.project_dir,
        project_name=args.project_name,
        platform=args.platform,
        target_type=args.target_type,
    )


if __name__ == '__main__':
    raise SystemExit(main())
