import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

cli, consumer = sys.argv[1:]
with TemporaryDirectory() as tmp:
    root = Path(tmp)
    out = root / 'out'
    (root / 'doc.vsl').write_text('package /doc\nA : int32 = 7\n', encoding='utf8')
    subprocess.run([cli, 'bake', '--workspace', root, '--out', out], check=True)
    pack = out / 'shipping.vspk'
    for magic in ['VSLB', 'VSLC']:
        member = 'doc.' + magic.lower()
        subprocess.run([consumer, out / member, magic], check=True)
        subprocess.run([consumer, pack, magic, member], check=True)
        (out / member).write_bytes(b'bad')
        assert subprocess.run([consumer, out / member, magic]).returncode == 1
    assert subprocess.run([consumer, pack, 'VSLB', 'missing']).returncode == 1
    data = bytearray(pack.read_bytes())
    data[-1] ^= 1
    pack.write_bytes(data)
    assert subprocess.run([consumer, pack, 'VSLB', 'doc.vslb']).returncode == 1
