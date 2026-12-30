import argparse
import csv
import hashlib
import json
from collections import Counter, defaultdict
from pathlib import Path


MUTATION_COLUMNS = {
    'sampled': '分层抽样', 'unsupported': '无可测叶', 'mut_try': '实改尝试', 'mut_blocked': '实改安全拒绝',
    'mut_ok': '整包复读通过', 'mut_restored': '逆改整包逐字节还原', 'mut_failed': '意外失败',
}
TYPE_COLUMNS = {
    'exports': 'Export', 'tags': '标准标签', 'special': '特殊布局', 'partial': '特殊前缀', 'unread': '入口失败',
    'props': '顶层属性', 'opaque': '顶层回退', 'nested': '含嵌套回退', 'reflected': '反射辅助只读',
    'empty': '无余段', 'guid': '仅GUID前缀', 'unknown': '未注册余段', 'rejected': '布局拒绝',
    'decoded': '余段已投影', 'limited': '其中部分或摘要', 'preserved': '原片相同', 'encoded': '独编复读相同',
    'bool_try': '布尔试', 'bool_ok': '布尔过', 'str_try': '变长字串试', 'str_ok': '变长字串过',
    'str_blocked': '变长安全拒绝',
    **MUTATION_COLUMNS,
}
FIELD_COLUMNS = {
    'total': '出现', 'opaque': '顶层回退', 'nested': '含嵌套回退', 'reflected': '反射辅助只读',
    'skipped': '跳过值', 'fixed': '定长标记', 'attempted': '原值编码抽查', 'exact': '逐字节相同',
    **MUTATION_COLUMNS,
}
FIELD_GROUPS = ('Property', 'StructName', 'StructSignature', 'Container', 'NativeStruct')


def checked(ok, context):
    if not ok:
        raise ValueError(f'inconsistent or incomplete corpus: {context}')


def local_key(key):
    if not key.startswith('local:'):
        return key
    suffix = hashlib.sha256(key.encode()).hexdigest()[:12]
    return f"Local:{key.rsplit(':', 1)[1]}@{suffix}"


def check_mutations(row, count, context):
    checked(all(type(row[k]) is int and row[k] >= 0 for k in MUTATION_COLUMNS), context)
    checked(row['sampled'] == row['unsupported'] + row['mut_try'] <= count, context)
    checked(row['mut_try'] == row['mut_ok'] + row['mut_blocked'], context)
    checked(not row['mut_failed'] and row['mut_ok'] == row['mut_restored'], context)


def load(path):
    groups = defaultdict(dict)
    with path.open(encoding='utf-8') as source:
        for line in source:
            row = json.loads(line)
            kind = row.pop('kind')
            key = local_key(row.pop('key'))
            checked(kind != 'Issue' and key not in groups[kind], (kind, key))
            groups[kind][key] = row
    checked(groups['Reflection'] and groups['Class'] and groups['Registered'], 'missing inventory')
    totals = Counter({k: r['count'] for k, r in groups['Total'].items()})
    count = totals['.uasset'] + totals['.umap']
    checked(count and not totals['unread'] and totals['layout_checked'] == count, 'package layouts')
    checked(totals['saved_hash_checked'] <= count and totals['legacy_toc_packages'] + totals['trailer_packages'] <= count,
            'package directories and saved hashes')
    checked(totals['legacy_toc_blocked_packages'] <= totals['legacy_toc_packages'] and
            totals['legacy_toc_blocked_packages'] <= totals['relocation_blocked_packages'] <= count, 'legacy relocation')
    checked(totals['view_ok'] == totals['view_try'], 'model rebuild')
    for kind in ('bool', 'str'):
        checked(totals[kind + '_packages'] == totals[kind + '_restored_packages'], kind + ' reverse rewrites')
    checked(totals['uncompressed_replayed'] <= totals['payload_headers'] and
            totals['payload_id_blocked'] <= totals['payload_headers'], 'payload checks')
    checked(totals['mut_packages'] == totals['mut_restored_packages'], 'mutation rebuild')
    checked(totals['synthetic_layouts'] == sum(bool(r['width']) for r in groups['Reflection'].values()), 'layouts')
    aggregate = Counter()
    for key, row in groups['Class'].items():
        checked(row['exports'] == sum(row[k] for k in ('tags', 'special', 'partial', 'unread')), key)
        checked(row['tags'] == sum(row[k] for k in ('empty', 'guid', 'unknown', 'rejected', 'decoded')), key)
        checked(row['preserved'] == row['decoded'] >= row['encoded'] and row['limited'] <= row['decoded'], key)
        checked(row['bool_try'] == row['bool_ok'] and row['str_try'] == row['str_ok'] + row['str_blocked'], key)
        check_mutations(row, row['tags'], key)
        aggregate.update({k: row[k] for k in TYPE_COLUMNS})
    for k in ('decoded', 'limited', 'preserved', 'encoded', 'rejected'):
        checked(aggregate[k] == sum(r[k] for r in groups['Layout'].values()), k)
    checked(aggregate['decoded'] - aggregate['encoded'] == totals['no_encoder'], 'independent encoding')
    for field, key in [('total', 'props'), ('opaque', 'opaque'), ('nested', 'nested'), ('reflected', 'reflected')]:
        checked(sum(r[field] for r in groups['Property'].values()) == aggregate[key], field)
    for kind in FIELD_GROUPS:
        for key, r in groups[kind].items():
            checked(r['attempted'] == r['exact'] <= r['total'] and r['opaque'] + r['nested'] <= r['total'], (kind, key))
            check_mutations(r, r['total'], (kind, key))
    for k in MUTATION_COLUMNS:
        checked(sum(r[k] for r in groups['Property'].values()) == aggregate[k], k)
        for group in ('StructName', 'StructSignature'):
            checked(sum(r[k] for r in groups[group].values()) == groups['Property'].get('StructProperty', {}).get(k, 0), group)
        checked(sum(r[k] for r in groups['Container'].values()) == sum(
            groups['Property'].get(t, {}).get(k, 0) for t in ('ArrayProperty', 'MapProperty', 'SetProperty', 'OptionalProperty')),
            ('Container', k))
    for packages, exports in [('mut_packages', 'mut_ok'), ('mut_blocked_packages', 'mut_blocked')]:
        checked(totals[packages] <= aggregate[exports] <= 32 * totals[packages], packages)
    packages = [totals[k] for k in ('str_packages', 'bool_packages', 'mut_packages')]
    exports = [aggregate[k] for k in ('str_ok', 'bool_ok', 'mut_ok')]
    checked(max(packages) <= totals['edited_packages'] <= min(sum(packages), totals['.uasset'] + totals['.umap']), 'edited packages')
    checked(max(exports) <= totals['edited_exports'] <= min(sum(exports), aggregate['tags']), 'edited exports')
    print('布尔、变长字串及分层实改通过去重包数', totals['edited_packages'], '去重导出数', totals['edited_exports'])
    print('实改批次', totals['mut_packages'], '安全拒绝批次', totals['mut_blocked_packages'],
          '逆改整包逐字节还原批次', totals['mut_restored_packages'])
    print('packages', totals['.uasset'] + totals['.umap'], 'classes', len(groups['Class']), dict(aggregate))
    return groups


def mutation_notes(row):
    if not row['sampled']:
        return ['未分层实改抽测']
    notes = []
    if row['unsupported']:
        notes.append('含无可测叶或不支持的投影')
    if row['mut_blocked']:
        notes.append('含批次重排拒绝')
    if row['mut_restored']:
        notes.append('仅验证抽样叶的整包往返')
    return notes


def limits(category, row, layout, native):
    if not row:
        if layout:
            return '合成布局已验；真实原生标签有抽查' if native else '仅合成布局；无匹配原生标签抽查'
        if category in ('Enum', 'Delegate', 'Struct'):
            return '反射声明；无独立导出证据'
        return '无直接导出样本；未验证'
    result = []
    for key, message in [('unread', '入口失败'), ('partial', '仅特殊前缀'), ('special', '特殊布局只读投影'),
                         ('opaque', '有顶层回退'), ('nested', '有嵌套回退'), ('reflected', '有反射辅助只读'),
                         ('unknown', '有未注册余段'), ('rejected', '布局拒绝'), ('limited', '有部分或摘要投影'),
                         ('str_blocked', '有重排拒绝')]:
        if row[key]:
            result.append(message)
    if row['decoded'] > row['encoded']:
        result.append('无完整独编')
    if not row['bool_ok'] and not row['str_ok']:
        result.append('无布尔或变长字串写回实测')
    return '；'.join(result + mutation_notes(row))


def type_rows(g):
    yield ['种类', '类型', '反射字段数', '布局字节', '真实原生标签抽查', '直接声明', '实测派发目标',
           *TYPE_COLUMNS.values(), '边界']
    for key in sorted(g['Reflection'].keys() | g['Class'].keys() | g['Registered'].keys()):
        declared = g['Reflection'].get(key, {})
        category = declared.get('category', 'LocalClass' if key.startswith('Local:') else 'ExportClass')
        row = g['Class'].get(key, {})
        width = declared.get('width') or ''
        native = g['NativeStruct'].get(key, {}).get('exact', '')
        registration = g['Registered'].get(key)
        direct = '' if registration is None else ('仅本类' if registration['exact'] else '是')
        yield [category, key, declared.get('members', ''), width, native, direct, row.get('target', ''),
               *(row.get(k, '') for k in TYPE_COLUMNS), limits(category, row, width, native)]


def field_rows(g):
    yield ['层级', '类型或签名', *FIELD_COLUMNS.values(), '边界']
    for kind in FIELD_GROUPS:
        for key, row in sorted(g[kind].items()):
            notes = []
            if kind == 'NativeStruct':
                notes.append('原生布局；编码抽查不代表可唯一定位')
            elif not row['total']:
                notes.append('无真实顶层样本')
            else:
                if row['opaque']:
                    notes.append('全部回退' if row['total'] == row['opaque'] else '部分回退')
                if row['nested']:
                    notes.append('含未展开子值')
                if row['reflected']:
                    notes.append('含旧标签只读补全')
                if not row['attempted']:
                    notes.append('未抽查编码')
                notes.extend(mutation_notes(row))
            yield [kind, key, *(row[k] for k in FIELD_COLUMNS), '；'.join(notes)]


def main():
    parser = argparse.ArgumentParser(
        description='校验聚合结果并生成类型、字段覆盖表。不同字段层级重叠，只有 Property 行可相加。',
        epilog='分层实改限 4 MiB、2000 导出以内的包，每包最多抽 32 个导出，每导出只取一处，每类与签名组合最多 3 个。'
               '类满 12 且签名满 6 后停止；优先 Optional、MovieScene、InstancedStruct 和 PCG 选择器。排除跳过值、回退、只读反射补全、'
               '布局选择器、路径歧义和超过 32 KiB 的投影。仅改明确类型的叶，不改集合、映射键和对象引用。无可测叶包括'
               '空值、未支持的结构或不满足可逆条件的值。安全拒绝按整包批次归属，非单字段拒绝；通过须复读全值、'
               '核对旁路字节并逆改还原整包。布尔与变长字串另计，也检查逆改后整包字节。')
    parser.add_argument('input', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    groups = load(args.input)
    args.out.mkdir(parents=True, exist_ok=True)
    for name, rows in [('types', type_rows(groups)), ('fields', field_rows(groups))]:
        path = args.out / f'offline-coverage-{name}.csv'
        with path.open('w', encoding='utf-8', newline='') as dest:
            csv.writer(dest, lineterminator='\n').writerows(rows)


if __name__ == '__main__':
    main()
