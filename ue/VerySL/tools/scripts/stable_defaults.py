"""Compare two raw commandlet snapshots and flag variable object and struct values."""

import argparse
from itertools import zip_longest
from pathlib import Path
import tempfile


def compare(first, second, output):
    if output.resolve() in (first.resolve(), second.resolve()) or first.samefile(second):
        raise ValueError('Use two independent exports and a separate output')
    changed = 0
    required = {b'  Defaults = [\n'}
    in_values = False
    with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as dest:
        temp = Path(dest.name)
        try:
            with first.open('rb') as a, second.open('rb') as b:
                for number, (left, right) in enumerate(zip_longest(a, b, fillvalue=b''), 1):
                    if left == right:
                        if left == b'  Version = 4\n':
                            required.update((b'  StructDefaults = [\n', b'  Redirects = [\n', b'  NativeLayouts = [\n'))
                        if left.startswith(b'  ') and not left.startswith(b'   '):
                            required.discard(left)
                            in_values = left in (b'  Defaults = [\n', b'  StructDefaults = [\n')
                        dest.write(left)
                        continue
                    prefix, sep, value = left.partition(b', Value = "')
                    other, _, rhs = right.partition(b', Value = "')
                    suffix = b'" }] }\n' if value.endswith(b'" }] }\n') else b'" }\n'
                    if not (in_values and sep and prefix == other and prefix.startswith(b'        { Name = "')
                            and value.endswith(suffix) and rhs.endswith(suffix)
                            and value.endswith(b'" }] }\n') == rhs.endswith(b'" }] }\n')):
                        raise ValueError(f'Snapshot structure differs at line {number}')
                    dest.write(prefix + b', Unstable = true' + suffix[1:])
                    changed += 1
            if required:
                raise ValueError(f'Missing bootstrap sections: {sorted(required)}')
            dest.close()
            temp.replace(output)
        except BaseException:
            dest.close()
            temp.unlink(missing_ok=True)
            raise
    return changed


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('first', 'second', 'output'):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    print('Unstable defaults:', compare(args.first, args.second, args.output))
