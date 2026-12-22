"""Exercise the installed CLI's workspace write and undo paths."""
from pathlib import Path
from subprocess import run
import sys
from tempfile import TemporaryDirectory

exe = Path(sys.argv[1]).resolve()


def cli(*args, fail=False):
    result = run([exe, *args], capture_output=True, text=True)
    if result.returncode != (1 if fail else 0):
        raise RuntimeError(f"{args}: {result.returncode} {result.stderr}")
    return result.stdout


with TemporaryDirectory() as temp:
    root = Path(temp)
    ws, backup, journal = root / 'workspace', root / 'backup', root / 'journal'
    a, b = ws / 'a.vsl', ws / 'nested' / 'a.vsl'
    b.parent.mkdir(parents=True)
    options = ['--workspace', ws, '--journal', journal]
    save = ['--backup', backup]
    codemod = ['codemod', '--rename-field', 'Config:hp=health']
    for command in [codemod, ['rename', '/a/Player', 'Hero'],
                    ['move', '/a/Player', '/b/Host', '--doc', b.resolve()],
                    ['extract', '/a/Player', 'Wrap'], ['inline', '/a/Port'],
                    ['change-type', '/a/Port', 'double']]:
        a.write_text('package /a\nPlayer: Config { hp = 1 }\nPort : int32 = 1\n')
        b.write_text('package /b\nusing /a\nHost { x <- /a.Player.hp }\nUse : int32 = ${Port}\n')
        start = [cli('hash', p) for p in (a, b)]
        before = [p.read_bytes() for p in (a, b)]
        journal.write_bytes(b'old')
        cli(*command, *options, *save, '--dry-run')
        assert journal.read_bytes() == b'old' and before == [p.read_bytes() for p in (a, b)]
        cli(*command, *options, *save)
        assert (backup / 'a.vsl').read_bytes() == before[0]
        if command[0] != 'change-type':
            assert (backup / 'nested' / 'a.vsl').read_bytes() == before[1]
            assert b.read_bytes() != before[1]
        edited = [p.read_bytes() for p in (a, b)]
        assert edited[0] != before[0]
        cli('undo', *options, '--dry-run')
        assert edited == [p.read_bytes() for p in (a, b)]
        if command == codemod:
            b.write_bytes(edited[1] + b'\n')
            cli('undo', *options, fail=True)
            assert a.read_bytes() == edited[0] and b.read_bytes() == edited[1] + b'\n'
            b.write_text('Other = 1')
            cli('undo', *options, fail=True)
            assert a.read_bytes() == edited[0]
            b.write_bytes(edited[1])
        cli('undo', *options)
        assert start == [cli('hash', p) for p in (a, b)]
    journal.write_bytes(b'unchanged')
    before = [p.read_bytes() for p in (a, b)]
    cli('codemod', '--rename-field', 'Config:missing=health', *options)
    for bad in ['new.vsl', 'new.vslb', 'A.VSL', '.vsl-recovery', '.vsl-workspace.lock']:
        cli(*codemod, '--workspace', ws, '--journal', ws / bad, fail=True)
    marker = ws / '.vsl-recovery'
    marker.write_bytes(b'not a recovery marker')
    cli(*codemod, *options, fail=True)
    assert marker.read_bytes() == b'not a recovery marker'
    marker.unlink()
    if sys.platform != 'win32':
        import fcntl
        with (ws / '.vsl-workspace.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            cli(*codemod, *options, fail=True)
    cli(*codemod, '--workspace', ws, '--journal', a, fail=True)
    cli(*codemod, *options, '--backup', ws / 'bad', fail=True)
    cli(*codemod, *options, '--backup', journal, fail=True)
    cli(*codemod, '--workspace', ws, *save, '--journal', backup / 'a.vsl', fail=True)
    assert journal.read_bytes() == b'unchanged' and before == [p.read_bytes() for p in (a, b)]
    binary = b.with_suffix('.vslb')
    cli('pack', b, binary)
    b.unlink()
    original_hash = cli('hash', binary)
    cli(*codemod, *options, *save)
    assert binary.read_bytes().startswith(b'VSLB') and cli('hash', binary) != original_hash
    cli('undo', *options)
    assert cli('hash', binary) == original_hash
    before[0] = a.read_bytes()
    try:
        (ws / 'alias.vsl').symlink_to(a)
    except OSError:
        pass  # Windows may not grant permission to create symlinks.
    else:
        cli(*codemod, *options, fail=True)
        assert a.read_bytes() == before[0]
    assert not list(root.rglob('.vsl-stage-*'))
