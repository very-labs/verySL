import argparse
import csv
import re
from collections import Counter
from pathlib import Path

from offline_path_report import (DEPENDENCIES, EVIDENCE_COLUMNS, LOCATION, RESULT, asset_reason, check_location,
                                 evidence, load, path_key, read_assets, read_replays, records, remaining, report, same_instance)
from offline_report import checked, local_key


IDENTITY = ('Class', 'PropertyPath', 'TypeSignature')
POSITION = ('Source', 'Export', 'Ordinal', 'ValueId')
PREVIOUS = ('Status', 'AssetStatus', 'Reason', 'AssetReason', '原因分类')
WITNESS = ('Operation', 'Action', 'FieldReason', 'AssetReason', *EVIDENCE_COLUMNS, 'Target', 'TargetSource', 'CurveSource')
ORDER = {'instance-order', 'component-order', 'delegate-order', 'key-swap', 'slot-swap', 'notify-swap'}
SCALAR = {'replace', 'fill', 'clear', 'empty-string', 'none'}


def identity(row):
    return local_key(row['class']), row['field'] + row['member'], row['signature']


def location(row):
    return tuple(row[k] for k in LOCATION)


def action(row):
    effect = row['effect']
    if effect == 'remove-default':
        return '删除空值或默认标签'
    if effect in ORDER:
        return '重排或交换'
    if effect == 'removed':
        return '联动删除目标或槽位'
    if row['operation'] == 'record':
        return '准备依赖并联动修改' if row['preparation'] else '联动修改'
    if row['preparation']:
        return '准备依赖后单值修改'
    if effect in ('clear', 'empty-string', 'none'):
        return '单值清空或复位'
    if row['structural']:
        return '显式容器内单值修改'
    if row['names_added']:
        return '扩名后单值修改'
    if row['receipt'] or row['relocated']:
        return '凭据或重定位单值修改'
    return '已有非空引用替换' if row.get('target') else '普通单值修改'


def direct(row):
    return (row['operation'] == 'value' and row['effect'] in ('replace', 'fill') and not row['preparation'] and
            not row['structural'] and not row['names_added'] and not row['receipt'] and not row['relocated'])


def validate(field, asset):
    key = path_key(field)
    checked(same_instance(field, asset), ('different instance or dependency', key))
    checked(field['status'] == asset['status'] == 'verified' and field['batch'] == asset['batch'] == 1, key)
    checked(all(k in field and k in asset and type(field[k]) is type(asset[k]) and field[k] == asset[k] for k in RESULT),
            ('different field and asset evidence', key))
    checked(re.fullmatch('[0-9a-f]{64}', field['result_digest']), ('missing package digest', key))
    checked(all(type(field[k]) is bool for k in ('structural', 'receipt', 'relocated')) and
            type(field['names_added']) is int and field['names_added'] >= 0 and (field['receipt'] or not field['names_added']), key)
    op, effect, prep = field['operation'], field['effect'], field['preparation']
    checked((op == 'value' and effect in SCALAR) or (op == 'record' and effect in SCALAR | ORDER | {'removed'}) or
            (op == 'prune' and effect == 'remove-default' and field['structural'] and field['receipt']), ('effect', key))
    target, source, curve = (field[k] for k in DEPENDENCIES)
    checked(all(isinstance(s, str) for s in (target, source, curve)) and
            (not source or source != field['source']) and (not curve or curve not in (field['source'], source)), key)
    existing = op == 'value' and effect == 'replace' and re.fullmatch(r'(Import:-|Export:)[1-9][0-9]*:.+', target)
    checked((not prep and (not target or existing) and not source and not curve) or
            (op != 'prune' and target.startswith('/') and ((prep == 'import' and not curve) or
             (op == 'value' and effect == 'replace' and prep == 'soft' and source and not curve) or
             (op == 'record' and ((prep == 'local' and not curve) or (prep == 'atlas' and source and curve))))),
            ('preparation', key))


def load_pairs(fields, assets):
    left, right = read_replays(fields, 'Path'), read_replays(assets)
    checked(left and left.keys() == right.keys(), ('witness coverage', len(left.keys() - right.keys()), len(right.keys() - left.keys())))
    pairs = {}
    for k, field in left.items():
        validate(field, right[k])
        name = identity(field)
        checked(name not in pairs, ('choose one operation per path per report', name))
        pairs[name] = field, right[k]
    return pairs


def witness(pair):
    if not pair:
        return [''] * len(WITNESS)
    field, asset = pair
    return [field['operation'], action(field), field['reason'], asset['reason'], *evidence(field), *(field[k] for k in DEPENDENCIES)]


def write_pairs(out, pairs, filename='witnesses.csv'):
    with (out / filename).open('w', encoding='utf-8-sig', newline='') as stream:
        writer = csv.writer(stream)
        writer.writerow([*IDENTITY, *POSITION, *WITNESS])
        for name, pair in sorted(pairs.items()):
            writer.writerow([*name, *location(pair[0]), *witness(pair)])


def current_gaps(paths, body, pairs, same):
    for name, (field, _) in same.items():
        key = (*path_key(field)[:-1], 'value')
        checked(key in paths and body.get(key, {}).get('status') != 'verified' and name in pairs and
                location(paths[key]) == location(field) != location(pairs[name][0]), ('not an alternate gap location', name))
    return {**pairs, **same}


def check_replacement(name, pairs, row):
    checked(name in pairs, ('missing original witness', name))
    first = pairs[name][0]
    checked(path_key(row) == path_key(first) and row['operation'] == 'value' and location(first) == location(row) and
            first['effect'] in ('clear', 'empty-string') and row['effect'] == 'replace' and row['target'] and
            first['result_digest'] != row['result_digest'], ('not a same-position nonempty replacement', name))


def write_replacements(out, pairs, replacements):
    counts = Counter()
    for name, (row, _) in replacements.items():
        check_replacement(name, pairs, row)
        counts[row['preparation'] or 'existing'] += 1
    with (out / 'replacements.csv').open('w', encoding='utf-8-sig', newline='') as stream:
        writer = csv.writer(stream)
        writer.writerow([*IDENTITY, *POSITION, 'FirstEffect', 'FirstResultBlake3', *WITNESS])
        for name, pair in sorted(replacements.items()):
            first = pairs[name][0]
            writer.writerow([*name, *location(first), first['effect'], first['result_digest'], *witness(pair)])
    return counts


def write_gaps(out, paths, body, pairs):
    counts = Counter()
    with (out / 'field-gaps.csv').open('w', encoding='utf-8-sig', newline='') as stream:
        writer = csv.writer(stream)
        writer.writerow([*IDENTITY, *POSITION, 'Status', 'Reason', 'AssetStatus', 'AssetReason', '原因分类', '专项位置',
                         *('Witness' + k for k in POSITION + WITNESS)])
        for k, row in sorted(paths.items()):
            if k[-1] != 'value' or body.get(k, {}).get('status') == 'verified':
                continue
            name = identity(row)
            pair = pairs.get(name)
            asset = body.get(k)
            reason = asset_reason(asset) if asset else remaining(row)
            match = '同一位置' if pair and location(pair[0]) == location(row) else '其他实例' if pair else '无'
            counts[match] += 1
            writer.writerow([*name, *location(row), row['status'], row['reason'], asset['status'] if asset else '',
                             asset['reason'] if asset else '', reason, match,
                             *(location(pair[0]) if pair else [''] * len(POSITION)), *witness(pair)])
    return counts


def read_moves(files, roots):
    moves = {}
    for file in files:
        for change in records(file):
            old, new = change['old'], change['current']
            check_location(old, roots)
            name = identity(old)
            checked(change['kind'] == 'Position' and old['operation'] == 'value' and name not in moves, name)
            if new is not None:
                check_location(new, roots)
                checked(new['operation'] == 'value' and path_key(old)[:3] == path_key(new)[:3] and
                        location(old)[:3] == location(new)[:3], ('changed property', name))
                same = new['member'] == old['member'] and old['signature'] == new['signature']
                child = new['member'].startswith(old['member'] + '.') and (
                    new['signature'] == old['signature'] or new['signature'].startswith(old['signature'] + ' / '))
                checked((same and new['value'] != old['value']) or child, ('changed member or redundant move', name))
            moves[name] = old, new
    return moves


def compare_previous(previous, moves, pairs):
    seen, used = set(), set()
    with previous.open(encoding='utf-8-sig', newline='') as stream:
        reader = csv.DictReader(stream)
        checked(set(IDENTITY + POSITION) <= set(reader.fieldnames or []), previous)
        for index, row in enumerate(reader, 1):
            name = tuple(row[k] for k in IDENTITY)
            pos = (row['Source'], *(int(row[k]) for k in POSITION[1:]))
            checked(name not in seen and pos[1] >= 0 and pos[2] >= 0 and pos[3] > 0, name)
            seen.add(name)
            state, current, expected = '同位置', name, pos
            if name in moves:
                old, new = moves[name]
                checked(location(old) == pos, ('wrong original location', name))
                if new is None:
                    yield index, name, pos, '原版未序列化', None, None, row, None
                    continue
                current, expected = identity(new), location(new)
                state = '值编号调整' if current == name else '原片展开后子值'
            checked((current, expected) not in used, ('reused destination', current, expected))
            used.add((current, expected))
            pair = pairs.get(current)
            if not pair or location(pair[0]) != expected:
                state, pair = '缺少原位复验', None
            yield index, name, pos, state, current, expected, row, pair
    checked(seen and moves.keys() <= seen, ('unused remapping', len(moves.keys() - seen)))


def write_previous(out, previous, moves, pairs, replacements=None):
    replacements = replacements or {}
    matches = list(compare_previous(previous, moves, pairs))
    assignments = Counter()
    with (out / 'original-gaps.csv').open('w', encoding='utf-8-sig', newline='') as stream:
        writer = csv.writer(stream)
        writer.writerow(['序号', *IDENTITY, *POSITION, *('Original' + k for k in PREVIOUS), '定位结果', 'CurrentPropertyPath',
                         'CurrentTypeSignature', 'CurrentValueId', *WITNESS, *('Alternative' + k for k in WITNESS), '直接赋值依据'])
        for index, name, pos, state, current, expected, row, pair in matches:
            item = witness(pair)
            if state == '原片展开后子值':
                item[1] = '原片展开：' + item[1]
            alternative = replacements.get(name) if pair and current == name else None
            if alternative:
                check_replacement(name, pairs, alternative[0])
            basis = ''
            if pair and current == name and direct(pair[0]):
                basis = '首次实改'
            elif alternative and direct(alternative[0]):
                basis = '同位非空替换'
            if basis:
                assignments[basis] += 1
            writer.writerow([index, *name, *pos, *(row.get(k, '') for k in PREVIOUS), state, *(current[1:] if current else ('', '')),
                             expected[3] if expected else '', *item, *witness(alternative), basis])
    print('direct assignments', sum(assignments.values()), assignments)
    return Counter(m[3] for m in matches), Counter(m[3] if m[3] == '原片展开后子值' else action(m[-1][0]) for m in matches if m[-1])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--witness-fields', type=Path, nargs='+', required=True)
    parser.add_argument('--witness-assets', type=Path, nargs='+', required=True)
    parser.add_argument('--same-fields', type=Path, nargs='+')
    parser.add_argument('--same-assets', type=Path, nargs='+')
    parser.add_argument('--alternative-fields', type=Path, nargs='+')
    parser.add_argument('--alternative-assets', type=Path, nargs='+')
    parser.add_argument('--inventory', type=Path)
    parser.add_argument('--assets', type=Path, nargs='+', default=[])
    parser.add_argument('--previous', type=Path)
    parser.add_argument('--positions', type=Path, nargs='+', default=[])
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    if (args.assets or args.previous) and not args.inventory or args.positions and not args.previous:
        parser.error('use --assets/--previous with --inventory and --positions with --previous')
    if bool(args.same_fields) != bool(args.same_assets) or args.same_fields and not args.inventory:
        parser.error('use --same-fields and --same-assets together with --inventory')
    if bool(args.alternative_fields) != bool(args.alternative_assets):
        parser.error('use --alternative-fields and --alternative-assets together')
    pairs = load_pairs(args.witness_fields, args.witness_assets)
    same = load_pairs(args.same_fields, args.same_assets) if args.same_fields else {}
    alternatives = load_pairs(args.alternative_fields, args.alternative_assets) if args.alternative_fields else {}
    args.out.mkdir(parents=True, exist_ok=True)
    if args.inventory:
        data = load(args.inventory)
        paths, _, _, totals, _ = data
        for field, _ in pairs.values():
            checked((*path_key(field)[:-1], 'value') in paths, ('not in current inventory', identity(field)))
            check_location({**field, 'target_source': '', 'curve_source': ''}, totals['roots'])
        verified = {path_key(asset): asset for _, asset in pairs.values() if asset['operation'] == 'value'}
        body = read_assets(args.assets, paths, verified)
        current = current_gaps(paths, body, pairs, same)
        report(*data, body, args.out)
        print('automatic gaps', write_gaps(args.out, paths, body, current))
        if same:
            write_pairs(args.out, same, 'current-witnesses.csv')
        if args.previous:
            moves = read_moves(args.positions, totals['roots'])
            print('original gaps', *write_previous(args.out, args.previous, moves, pairs, alternatives))
    if alternatives:
        print('replacements', write_replacements(args.out, pairs, alternatives))
    write_pairs(args.out, pairs)
    print('witnesses', len(pairs), Counter(action(field) for field, _ in pairs.values()))


if __name__ == '__main__':
    main()
