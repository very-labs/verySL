"""Bundle v4 snapshots by module. --modules selects roots and their dependencies."""

import argparse
from collections import defaultdict
from blake3 import blake3
import json
from pathlib import Path
import re
import tempfile


HEADER = (b'package /ue/reflection\n\nSnapshot : /ue/bootstrap/reflection/UEReflection {\n'
          b'  Version = 4\n  Engine = ')
OWNER = {'Types': 'Path', 'Defaults': 'Object', 'StructDefaults': 'Struct',
         'MaterialPins': 'Class', 'PanelSlots': 'Panel', 'Redirects': 'New', 'NativeLayouts': 'Struct'}
REF = re.compile(rb'(?<!\\)"/Script/([^.:/"\s]+)')
MAX_BYTES = 4 * 1024 * 1024
VERSION = 2
MANIFEST = ('package /ue/bootstrap/bundle\n\nBundle : UEBootstrapBundle {\n'
            f'  Version = {VERSION}\n  Engine = ')
SHARD = re.compile(r'modules/[A-Za-z0-9_-]+/([0-9a-f]{64})\.vsl')


def owner(table, row):
    head = row.split(b'\n', 1)[0]
    explicit = re.match(rb'    \{ Module = "([^"]+)"', head)
    if explicit:
        return explicit[1].decode()
    if table == 'MaterialAttributes':
        return 'Engine'
    if table in OWNER:
        key = OWNER[table].encode() + b' = '
        _, sep, tail = head.partition(key)
        match = REF.match(tail)
        if match:
            return match[1].decode()
        if sep and table == 'Redirects':
            return 'Core'
    raise ValueError(f'Unknown owner for {table} row {head[:100]!r}')


def parse(data):
    # The commandlet indents complete table rows by four spaces, nested fields by more.
    data = data.replace(b'\r\n', b'\n')
    if not data.startswith(HEADER) or not data.rstrip().endswith(b'\n}'):
        raise ValueError('Expected complete UEReflection v4 commandlet output')
    engine, _, body = data[len(HEADER):].rstrip()[:-2].partition(b'\n')
    if not isinstance(json.loads(engine), str):
        raise ValueError('Invalid Engine')
    tables, modules = [], defaultdict(list)
    if not body.endswith(b'\n  ]'):
        raise ValueError('Truncated table')
    for section in body[:-4].split(b'\n  ]\n'):
        header, _, rows = section.partition(b'\n')
        match = re.fullmatch(rb'  (\w+) = \[', header)
        if not match or match[1].decode() in tables:
            raise ValueError(f'Invalid or duplicate table {header!r}')
        name = match[1].decode()
        tables.append(name)
        if not rows:
            continue
        for row in re.split(rb'(?m)(?=^    \{ )', rows):
            if not row:
                continue
            if not row.startswith(b'    { ') or not row.endswith((b' }\n', b' }')):
                raise ValueError(f'Malformed {name} row')
            modules[owner(name, row)].append((name, row.rstrip(b'\n') + b'\n'))
    if 'Types' not in tables:
        raise ValueError('Missing Types')
    return json.loads(engine), tables, dict(modules)


def dependencies(name, rows):
    refs = set()
    for table, row in rows:
        if table == 'Redirects':  # Old names may refer to retired modules.
            continue
        if table in ('Defaults', 'StructDefaults'):
            row = row.partition(b'Values = [')[0]
        refs.update(v.decode() for v in REF.findall(row))
    return refs - {name}


def render(manifest):
    def quote(value):
        return json.dumps(value, ensure_ascii=False)
    lines = [MANIFEST + quote(manifest['engine']), '  Files = [']
    for f in manifest['files']:
        lines.append(f'    {{ Path = "{f["path"]}", Blake3 = "{f["blake3"]}", '
                     f'Bytes = {f["bytes"]}, Modules = {quote(f["modules"])} }}')
    lines.extend(['  ]', '  Modules = ['])
    for name, info in sorted(manifest['modules'].items()):
        lines.append(f'    {{ Name = {quote(name)}, Dependencies = {quote(info["dependencies"])}, '
                     f'Missing = {quote(info["missing"])} }}')
    lines.extend(['  ]', '  Missing = ' + quote(manifest['missing']), '}', ''])
    return '\n'.join(lines).encode()


def checked(root, relative):
    path = root / relative
    if path.resolve() != root.resolve() / relative:
        raise ValueError(f'Unsafe bundle path {relative}')
    return path


def load_previous(root, engine):
    text = (root / 'manifest.vsl').read_text(encoding='utf-8')
    header, _, contents = text.partition('\n  Files = [\n')
    if not header.startswith(MANIFEST) or json.loads(header[len(MANIFEST):]) != engine:
        raise ValueError('Incompatible previous bundle, rebuild in full mode')
    rows, _, rest = contents.partition('\n  ]\n  Modules = [\n')
    if not rows or not rest.endswith('\n}\n'):
        raise ValueError('Incomplete previous manifest')
    old, tables = defaultdict(list), []
    for row in rows.splitlines():
        entry = re.fullmatch(r'    \{ Path = "([^"]+)", Blake3 = "([a-f0-9]{64})", Bytes = (\d+), Modules = (\[.*\]) \}', row)
        match = entry and SHARD.fullmatch(entry[1])
        if not match or match[1] != entry[2]:
            raise ValueError('Invalid shard path')
        data = checked(root, entry[1]).read_bytes()
        if len(data) != int(entry[3]) or blake3(data).hexdigest() != entry[2]:
            raise ValueError(f'Corrupt previous shard {entry[1]}')
        stamp, names, modules = parse(data)
        if stamp != engine or sorted(modules) != json.loads(entry[4]):
            raise ValueError('Mismatched shard metadata')
        tables.extend(t for t in names if t not in tables)
        for name, rows in modules.items():
            old[name].extend(rows)
    return dict(old), tables


def shards(engine, tables, modules, limit, layout):
    prefix = HEADER + json.dumps(engine, ensure_ascii=False).encode() + b'\n'
    openings = {t: f'  {t} = [\n'.encode() for t in tables}
    empty = len(prefix) + sum(len(v) + 4 for v in openings.values()) + 2
    payload = defaultdict(list)
    names = set()
    size = empty

    def emit():
        parts = [prefix]
        for table, opening in openings.items():
            parts.extend([opening, *payload[table], b'  ]\n'])
        return sorted(names), b''.join(parts) + b'}\n'

    for name in sorted(modules):
        rows = modules[name]
        if names and (layout == 'module' or size + sum(len(row) for _, row in rows) > limit):
            yield emit()
            payload.clear()
            names.clear()
            size = empty
        for table, row in rows:
            if names and size + len(row) > limit:
                yield emit()
                payload.clear()
                names.clear()
                size = empty
            payload[table].append(row)
            names.add(name)
            size += len(row)
    if names:
        yield emit()


def publish(path, data):
    if path.exists() and path.read_bytes() == data:
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
        temp = Path(f.name)
        try:
            f.write(data)
            f.close()
            temp.replace(path)
        finally:
            temp.unlink(missing_ok=True)


def collect(root, files):
    keep = {f['path'] for f in files}
    for path in (root / 'modules').glob('*/*.vsl'):
        relative = path.relative_to(root).as_posix()
        match = SHARD.fullmatch(relative)
        if (match and relative not in keep and not path.is_symlink() and path.is_file()
                and path.resolve() == root.resolve() / relative
                and blake3(path.read_bytes()).hexdigest() == match[1]):
            path.unlink()


def bundle(snapshot, outdir, mode='full', modules=None, max_bytes=MAX_BYTES, gc=False, layout='compact',
           *, require_complete=False):
    if max_bytes <= 0:
        raise ValueError('--max-bytes must be positive')
    engine, tables, source = parse(snapshot.read_bytes())
    roots = set(source) if modules is None else {s.strip() for s in modules.split(',') if s.strip()}
    if not roots or roots - source.keys():
        raise ValueError(f'Empty input or unknown selected modules: {sorted(roots - source.keys())}')
    if outdir.is_symlink():
        raise ValueError('Bundle directory may not be a symbolic link')
    index = checked(outdir, 'manifest.vsl')
    checked(outdir, 'modules')
    active = {}
    if mode == 'incremental' and modules is not None and index.exists():
        active, previous = load_previous(outdir, engine)
        tables.extend(t for t in previous if t not in tables)
    versions = [row for row in source.get('Core', []) if row[0] == 'CustomVersions']
    if versions and 'Core' in active and ('Core' not in roots or source['Core'] == versions):
        active['Core'] = [row for row in active['Core'] if row[0] != 'CustomVersions'] + versions
        roots.discard('Core')
    for name in roots:
        active[name] = source[name]
    if versions:
        active.setdefault('Core', source['Core'])
    pending = list(active)
    metadata, missing = {}, set()
    while pending:
        name = pending.pop()
        deps = dependencies(name, active[name])
        for dep in deps - active.keys():
            if dep in source:
                active[dep] = source[dep]
                pending.append(dep)
            else:
                missing.add(dep)
        metadata[name] = {'dependencies': sorted(deps), 'missing': sorted(deps & missing)}
    if require_complete and missing:
        raise ValueError(f'Missing module dependencies: {sorted(missing)}')
    platforms = {json.loads(row.partition(b', Platform = ')[2].partition(b',')[0])
                 for rows in active.values() for key, row in rows if key == 'BuildModules'}
    if len(platforms) > 1:
        raise ValueError('Incompatible module platforms, rebuild in full mode')
    manifest = {'version': VERSION, 'engine': engine, 'files': [], 'modules': metadata, 'missing': sorted(missing)}
    for names, data in shards(engine, tables, active, max_bytes, layout):
        digest = blake3(data).hexdigest()
        directory = names[0] if len(names) == 1 and re.fullmatch('[A-Za-z0-9_-]+', names[0]) else '_shared'
        path = f'modules/{directory}/{digest}.vsl'
        target = checked(outdir, path)
        target.parent.mkdir(parents=True, exist_ok=True)
        publish(target, data)
        manifest['files'].append({'path': path, 'blake3': digest, 'bytes': len(data), 'modules': names})
    publish(index, render(manifest))
    if gc:
        collect(outdir, manifest['files'])
    return manifest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('snapshot', type=Path)
    parser.add_argument('outdir', type=Path)
    parser.add_argument('--mode', choices=['full', 'incremental'], default='full')
    parser.add_argument('--modules', help='Comma-separated root module names')
    parser.add_argument('--max-bytes', type=int, default=MAX_BYTES)
    parser.add_argument('--layout', choices=['compact', 'module'], default='compact')
    parser.add_argument('--require-complete', action='store_true', help='Fail before publication on missing dependencies')
    parser.add_argument('--gc', action='store_true', help='Remove unreferenced generated shards after publication')
    try:
        result = bundle(**vars(parser.parse_args()))
    except (ValueError, KeyError, OSError) as e:
        parser.error(str(e))
    print(f"{len(result['modules'])} modules, {len(result['files'])} files, missing: {result['missing']}")
