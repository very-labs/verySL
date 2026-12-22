import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time


HOST = '127.0.0.1'


def choose_port():
    for _ in range(32):
        with socket.socket() as tcp, socket.socket(type=socket.SOCK_DGRAM) as udp:
            tcp.bind((HOST, 0))
            port = tcp.getsockname()[1]
            try:
                udp.bind((HOST, port))
            except OSError:
                continue
            return port
    raise RuntimeError('no loopback port available')


@contextlib.contextmanager
def running(binary, root, port, env):
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == 'nt' else 0
    with (root / 'server.log').open('a') as log:
        server = subprocess.Popen([binary, '--config', root / 'config'], cwd=root, env=env,
                                  stdout=log, stderr=subprocess.STDOUT, creationflags=flags)
        try:
            deadline = time.monotonic() + 20
            while server.poll() is None and time.monotonic() < deadline:
                try:
                    with socket.create_connection((HOST, port), timeout=0.25):
                        break
                except OSError:
                    time.sleep(0.1)
            else:
                raise RuntimeError('loopback server failed to start')
            yield
        finally:
            if server.poll() is None:
                server.send_signal(signal.CTRL_BREAK_EVENT if os.name == 'nt' else signal.SIGINT)
                try:
                    server.wait(timeout=12)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()
                    raise
        if server.returncode:
            raise RuntimeError(f'server exited with {server.returncode}')


def exercise(binary, client, library, root):
    port = choose_port()
    home = root / 'home'
    repo = root / 'repo'
    fork = root / 'fork'
    for folder in (home, repo, root / 'tmp', root / 'config'):
        folder.mkdir()
    env = {k: os.environ[k] for k in ('PATH', 'SYSTEMROOT', 'WINDIR') if k in os.environ}
    env.update(HOME=str(home), USERPROFILE=str(home), APPDATA=str(home), LOCALAPPDATA=str(home),
               TMPDIR=str(root / 'tmp'), TEMP=str(root / 'tmp'), TMP=str(root / 'tmp'),
               XDG_CONFIG_HOME=str(home / '.config'), XDG_CACHE_HOME=str(home / '.cache'),
               XDG_DATA_HOME=str(home / '.local/share'), NO_PROXY=HOST,
               AWS_EC2_METADATA_DISABLED='true', OTEL_SDK_DISABLED='true')
    if os.name == 'nt':
        paths = [str(library), str(binary.parent)]
        lore_dir = os.environ.get('LORE_LIBRARY_DIR')
        if lore_dir:
            paths.append(lore_dir)
        paths.append(env.get('PATH', ''))
        env['PATH'] = os.pathsep.join(p for p in paths if p)
    config = ''
    for key in ('quic', 'grpc', 'quic_internal', 'grpc_internal', 'http'):
        enabled = 'true' if key in ('quic', 'grpc') else 'false'
        config += f'[server.{key}]\nhost = "{HOST}"\nport = {port}\nenabled = {enabled}\n'
    for kind in ('immutable', 'mutable'):
        path = json.dumps(str(root / kind), ensure_ascii=False)
        config += f'[{kind}_store.local]\npath = {path}\nflush_delay_seconds = 1\n'
    (root / 'config/local.toml').write_text(config, encoding='utf-8')

    def run(mode, work=repo):
        child = dict(env, VSL_LORE_ENDPOINT=f'lore://{HOST}:{port}', VSL_LORE_ROOT=str(work))
        subprocess.run([client, mode], env=child, cwd=root, check=True, timeout=35)

    with running(binary, root, port, env):
        run('init')
    shutil.copytree(repo, fork)
    run('offline')
    with running(binary, root, port, env):
        run('retry')
        run('diverge', fork)
        run('verify')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='vsl-remote-') as tmp:
        exercise(*(Path(arg).resolve() for arg in sys.argv[1:]), Path(tmp).resolve())
