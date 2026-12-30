import argparse
import csv
import json
import re
from collections import Counter, defaultdict
from pathlib import Path

from offline_report import checked, local_key


STATES = ('verified', 'guarded', 'protected', 'unavailable', 'rejected', 'blocked')
BODY = ('verified', 'hidden', 'rejected', 'unprojectable')
LOCATION = ('source', 'export', 'ordinal', 'value')
DEPENDENCIES = ('target', 'target_source', 'curve_source')
EFFECT = ('effect', 'preparation', 'structural', 'receipt', 'names_added', 'relocated')
RESULT = (*EFFECT, 'result_digest')
EVIDENCE_COLUMNS = ('Effect', 'Preparation', 'Structural', 'Receipt', 'NamesAdded', 'Relocated', 'ResultBlake3')
OPERATIONS = ('insert', 'remove', 'reorder', 'duplicate', 'set', 'unset', 'binding-count')
CONTAINERS = ('ArrayProperty', 'MapProperty', 'SetProperty', 'OptionalProperty')


def path_key(row):
    return tuple(row[k] for k in ('class', 'field', 'type', 'member', 'signature', 'operation'))


def top_kind(key):
    return key[2].split('(', 1)[0]


def struct_name(key):
    if key[2].startswith('StructProperty('):
        return key[2][len('StructProperty('):].split('(', 1)[0].split(')', 1)[0]
    return None


def ratio(n, total):
    return f'{n / total:.2%}' if total else '—'


def owner_group(key):
    owner = key[0]
    if owner.startswith('local:'):
        if owner.rsplit(':', 1)[-1] in ('RigVMMemory_Work', 'RigVMMemory_Literal'):
            return '包内 RigVMMemory_Work / RigVMMemory_Literal'
        return '其他包内生成类'
    return '以 /Script/ 开头的类路径' if owner.startswith('/Script/') else '其他类路径'


def remaining(row):
    reason = row['reason']
    labels = {
        'enum declaration absent': '不能确认枚举声明或原值',
        'no reversible visible enumerator': '缺少可逆的可见枚举值',
        'legacy reflection': '旧式布局依赖反射补全',
        'layout selector': '布局选择器',
        'protected struct': '专用结构保护',
        'text identity': '文本标识或历史类型',
        'transient reference cache': '临时引用缓存拒绝非空赋值',
        'delegate binding': '委托对象和函数需成对处理',
        'pin member identity': '引脚成员引用需整体校验',
        'inapplicable pin flag': '当前引脚类型不适用该标志',
        'pin type requires a paired category': '引脚类别和子类别必须匹配',
        'no alternative pin type object': '包内缺少类型匹配的引脚对象',
        'instanced type identity': '实例类型、声明与载荷需一致',
        'texture argument signature': '纹理节点参数需与表达式和连接匹配',
        'Niagara type discriminator': 'Niagara 类型区分值必须与类型对象匹配',
        'no known Niagara value layout': '无法单独确定 Niagara 参数长度',
        'no compatible Niagara type': '包内没有兼容的 Niagara 替代类型',
        'no compatible imported Niagara enum': '包内没有兼容的 Niagara 枚举',
        'Niagara enum requires integer storage': 'Niagara 枚举需要整数存储',
        'Niagara parameter store object slot': 'Niagara 对象槽位和类型记录需匹配',
        'parameter offsets require a matching slot permutation': '参数偏移需要调整对应槽位',
        'no alternative material output': '当前材质表达式没有其他合适输出',
        'unverified material output': '未确认材质的表达式输出',
        'target unchanged by value edit': '候选没有改变目标值',
        'delegate target': '委托目标',
        'duplicate field name and index': '同名且同静态下标，不能唯一定位',
        'unaddressable field name': '字段名无法按路径定位',
        'unverified original target': '原引用类型无法核实',
        'missing reflected object declaration': '缺少匹配的对象声明',
        'no compatible package object': '原包无兼容对象',
        'opaque or identity string': '没有安全候选的字符串或标识',
        'no alternative soft path': '原包无其他软路径',
        'no soft path table': '缺少原包软路径表',
        'no alternative target': '选中的替代引用与原引用相同',
        'symbolic value': '没有替代值的符号引用',
        'removal record': '删除或替换记录',
    }
    if reason in labels:
        return labels[reason]
    for part, label in (('metadata key and instance type', '元数据键和实例类型必须一起修改'),
                        ('Niagara parameter store offsets', '参数偏移、别名和槽位数据需匹配'),
                        ('Niagara emitter mode', '发射器模式、实例和版本必须一致'),
                        ('actor component slot', '组件槽需要所属对象的真实组件'),
                        ('player mapping override', '映射覆盖需要同一上下文的设置对象'),
                        ('animation notify attachment', '动画通知需要完整的从属关系和时间信息'),
                        ('movie scene event', '事件入口、端点、引脚和参数必须一致')):
        if part in reason:
            return label
    if 'map keys and set membership' in reason:
        return '不支持该 Map 键或 Set 成员变更'
    if row['status'] == 'guarded':
        return '嵌套对象或接口引用变更' if row['member'] else '不支持非空赋值的顶层引用'
    if row['status'] == 'rejected':
        leaf = row['signature'].rsplit(' / ', 1)[-1]
        if leaf.startswith(('StructProperty(ExpressionInput(', 'StructProperty(ScalarMaterialInput(',
                            'StructProperty(Vector2MaterialInput(', 'StructProperty(MaterialAttributesInput(')):
            return '材质输入的目标、掩码等限制'
        if leaf.startswith(('StructProperty(MovieSceneFloatChannel(', 'StructProperty(MovieSceneDoubleChannel(')):
            return '时序通道的键、外推或默认值限制'
    return {'rejected': '候选不符合写入条件', 'unavailable': '其他无可逆候选',
            'blocked': '重排受限', 'protected': '其他保护'}[row['status']]


def asset_reason(row):
    reason = row['reason']
    if row['status'] == 'hidden':
        return '正文无可见变化'
    if row['status'] == 'unprojectable':
        return '改后无法投影'
    if reason.startswith('unsupported asset edit: preserve object identities'):
        return '对象身份、继承、引用或字段结构保护'
    if reason.startswith('asset package path, using or SourceBlake3 mismatch'):
        return '包路径、using 或原包摘要不匹配'
    if 'map keys and set membership' in reason:
        return '正文不允许变更 Map 键或 Set 成员'
    return '其他写入限制（见 AssetReason）'


def records(path):
    with path.open(encoding='utf-8') as stream:
        for line in stream:
            row = json.loads(line)
            checked(row['kind'] != 'Issue', row)
            yield row


def check_location(row, roots):
    for name in ('source', 'target_source', 'curve_source'):
        source = row.get(name, '')
        if name != 'source' and not source:
            continue
        root, sep, path = source.partition('/')
        checked(sep and root.isdecimal() and 1 <= int(root) <= roots and path.endswith(('.uasset', '.umap')) and
                '\\' not in path and ':' not in path and not {'', '.', '..'}.intersection(path.split('/')), source)
    checked(all(type(row[k]) is int and row[k] >= 0 for k in LOCATION[1:]), path_key(row))
    checked(row['operation'] not in ('value', 'record', 'prune') or row['value'] > 0, path_key(row))


def same_instance(left, right):
    return path_key(left) == path_key(right) and all(type(left[k]) is type(right[k]) and left[k] == right[k] for k in LOCATION) and all(
        left.get(k, '') == right.get(k, '') for k in DEPENDENCIES)


def evidence(row):
    return [row.get(k, '') for k in RESULT]


def load(path):
    paths, counts, classes, totals, declared = {}, {}, {}, Counter(), set()
    for row in records(path):
        kind = row['kind']
        if kind == 'Path':
            key = path_key(row)
            top = key[:3]
            checked(key not in paths and (row['signature'] == row['type'] or row['signature'].startswith(row['type'] + ' / ')), key)
            checked(counts.setdefault(top, row['count']) == row['count'] > 0, top)
            checked(row['operation'] in ('empty', 'opaque', 'value', *OPERATIONS) and row['status'] in STATES, key)
            checked(row['source'] and row['seen'] >= 1 and 0 <= row['refused'] <= row['attempts'] <= row['seen'], key)
            checked(row['attempts'] == row['refused'] + int(row['status'] in ('verified', 'guarded')), key)
            checked(row['status'] not in ('rejected', 'blocked') or row['refused'], key)
            if row['operation'] == 'opaque':
                checked(row['status'] == 'protected', key)
            if row['operation'] == 'empty':
                checked(row['status'] == 'unavailable', key)
            paths[key] = row
        elif kind == 'Class':
            checked(row['key'] not in classes and not row['unread'], row['key'])
            checked(row['exports'] == row['tags'] + row['special'] + row['partial'], row['key'])
            classes[row['key']] = row
        elif kind == 'Property':
            checked(row['key'] not in declared, row)
            declared.add(row['key'])
        else:
            checked(kind == 'Total' and row['key'] not in totals, row)
            totals[row['key']] = row['count']
    checked(classes and len({local_key(k) for k in classes}) == len(classes) and declared and not totals['unread'] and
            totals['layout_checked'] == totals['.uasset'] + totals['.umap'] > 0, 'package inventory')
    by_owner = Counter()
    checked(len({(k[0], k[1] + k[3], k[4], k[5]) for k in paths}) == len(paths), 'ambiguous property paths')
    for key, n in counts.items():
        checked(key[0] in classes, key)
        by_owner[key[0]] += n
    for row in paths.values():
        check_location(row, totals['roots'])
    for name, row in classes.items():
        checked(by_owner[name] == row['props'], name)
    return paths, counts, classes, totals, declared


def shards(files):
    for file in files:
        if file.is_dir():
            parts = sorted(file.glob('*.out.jsonl'))
            checked(parts, ('empty shard directory', file))
            yield from parts
        else:
            yield file


def read_replays(files, kind='AssetPath'):
    result = {}
    for file in shards(files):
        totals, sources, batches, rows = Counter(), set(), Counter(), []
        for row in records(file):
            if row['kind'] == 'Total':
                checked(row['key'] not in totals and type(row['count']) is int and row['count'] >= 0, row)
                totals[row['key']] = row['count']
                continue
            checked(row['kind'] == kind and row['status'] in (BODY if kind == 'AssetPath' else ('verified',)), row)
            key = path_key(row)
            checked(key[-1] in ('value', 'record', 'prune') and key not in result, key)
            checked(key[4] == key[2] or key[4].startswith(key[2] + ' / '), key)
            checked(all(type(row[k]) is int for k in ('seen', 'attempts', 'refused')) and row['seen'] == row['attempts'] == 1, key)
            width = row.get('batch', 1)
            checked(type(width) is int and width >= 1 and (width == 1 or
                    (kind == 'AssetPath' and key[-1] == 'value' and row['status'] == 'verified')), key)
            checked(row['refused'] == int(row['status'] == 'rejected'), key)
            if row.get('result_digest'):
                checked(width == 1 and re.fullmatch('[0-9a-f]{64}', row['result_digest']), key)
            sources.add(row['source'])
            batches[row['source'], row['export'], width] += 1
            rows.append(row)
            result[key] = row
        checked(not totals['unread'] and totals['layout_checked'] == len(sources) > 0, file)
        checked(all(totals[ext] == sum(s.endswith(ext) for s in sources) for ext in ('.uasset', '.umap')), file)
        checked(all(n % k[-1] == 0 for k, n in batches.items()), ('incomplete asset batch', file))
        for row in rows:
            check_location(row, totals['roots'])
    return result


def read_assets(files, paths, verified=None):
    if not files and verified is None:
        return {}
    selected = {k for k, v in paths.items() if k[-1] == 'value' and v['status'] == 'verified'}
    body = read_replays(files)
    if verified is not None:
        for key, row in verified.items():
            if key in selected and same_instance(row, paths[key]):
                checked(key not in body and row['status'] == 'verified' and row['batch'] == 1, key)
                body[key] = row
    checked(body.keys() == selected, ('asset coverage', len(selected - body.keys()), len(body.keys() - selected)))
    for key, row in body.items():
        field = paths[key]
        checked(same_instance(row, field), ('asset instance', key))
        if field.get('result_digest'):
            checked(row.get('result_digest') == field['result_digest'], ('asset result', key))
        if row['status'] == 'verified' and 'effect' in row and 'effect' in field:
            checked(all(row[k] == field[k] and type(row[k]) is type(field[k]) for k in EFFECT), ('asset effect', key))
    return body


def single_checks(files, paths, body):
    if not files:
        return set()
    selected = {path_key(row) for file in shards(files) for row in records(file) if row['kind'] == 'AssetPath'}
    combined = {k for k, row in body.items() if row.get('batch', 1) > 1}
    checked(selected and selected <= combined, 'expected only previously combined paths')
    checked({k[4] for k in selected} == {k[4] for k in combined}, 'missing combined type signatures')
    checks = read_assets(files, {k: paths[k] for k in selected})
    for k, row in checks.items():
        checked(row.get('batch') == 1 and row['status'] == 'verified', ('single replay', k))
    return selected


def report(paths, counts, classes, totals, declared, body, out, repeated=()):
    out.mkdir(parents=True, exist_ok=True)
    values = {k: r for k, r in paths.items() if k[-1] == 'value'}
    passed = {k for k, r in values.items() if r['status'] == 'verified'}
    visible = {k for k, r in body.items() if r['status'] == 'verified'}
    solo = {k for k in visible if body[k].get('batch', 1) == 1}
    per_field, per_asset, operations = defaultdict(Counter), defaultdict(Counter), defaultdict(Counter)
    with (out / 'field-paths.csv').open('w', encoding='utf-8-sig', newline='') as file:
        writer = csv.writer(file)
        writer.writerow(['Class', 'PropertyPath', 'TypeSignature', 'Operation', 'Status', 'Reason', 'Seen', 'Attempts',
                         'Refused', 'AssetStatus', 'AssetReason', 'AssetBatch', 'Source', 'Export', 'Ordinal', 'ValueId',
                         'AssetSoloRecheck', *EVIDENCE_COLUMNS])
        for key, row in sorted(paths.items()):
            top, operation = key[:3], key[-1]
            if operation == 'value':
                per_field[top][row['status']] += 1
            elif operation in OPERATIONS:
                operations[top_kind(top), operation][row['status']] += 1
            else:
                per_field[top][operation] += 1
            if key in body:
                per_asset[top][body[key]['status']] += 1
                if key in visible:
                    per_asset[top]['solo' if key in solo else 'batch'] += 1
            asset = body.get(key, {})
            evidence_row = row if operation == 'value' and row['status'] == 'verified' else {}
            writer.writerow([local_key(key[0]), key[1] + key[3], key[4], operation, row['status'], row['reason'],
                             row['seen'], row['attempts'], row['refused'], asset.get('status', ''), asset.get('reason', ''),
                             asset.get('batch', 1) if asset else '', *(row[k] for k in LOCATION),
                             'verified' if key in repeated else '', *evidence(evidence_row)[:-1], asset.get('result_digest', '')])
    by_class, asset_by_class = defaultdict(Counter), defaultdict(Counter)
    with (out / 'fields.csv').open('w', encoding='utf-8-sig', newline='') as file:
        writer = csv.writer(file)
        columns = (*BODY, 'solo', 'batch')
        writer.writerow(['Class', 'Property', 'TypeSignature', 'Count', *STATES, 'empty', 'opaque', *('asset_' + x for x in columns)])
        for key, n in sorted(counts.items()):
            checked(per_field[key], key)
            by_class[key[0]].update(per_field[key])
            by_class[key[0]]['groups'] += 1
            by_class[key[0]]['changed'] += int(per_field[key]['verified'] > 0)
            asset_by_class[key[0]].update(per_asset[key])
            if body:
                checked(sum(per_asset[key][x] for x in BODY) == per_field[key]['verified'], key)
            writer.writerow([local_key(key[0]), key[1], key[2], n, *(per_field[key][x] for x in (*STATES, 'empty', 'opaque')),
                             *(per_asset[key][x] if body else '' for x in columns)])
    with (out / 'classes.csv').open('w', encoding='utf-8-sig', newline='') as file:
        writer = csv.writer(file)
        source = ('exports', 'tags', 'special', 'partial', 'props')
        keys = ('groups', 'changed', *STATES, 'empty', 'opaque')
        writer.writerow(['Class', *source, *keys, *('asset_' + x for x in columns)])
        for name, cls in sorted(classes.items()):
            writer.writerow([local_key(name), *(cls[k] for k in source), *(by_class[name][k] for k in keys),
                             *(asset_by_class[name][k] if body else '' for k in columns)])

    statuses = Counter(row['status'] for row in values.values())
    assets = Counter(row['status'] for row in body.values())
    kinds = {top_kind(k) for k in counts}
    owners = {k[0] for k in counts}
    packages = {values[k]['source'] for k in passed}
    exports = {(values[k]['source'], values[k]['export']) for k in passed}
    tops = {k[:3] for k in passed}
    with_values = {k[:3] for k in values}
    all_values = tops - {k[:3] for k in values.keys() - passed}
    trials = sum(r['attempts'] for r in values.values())
    attempted = sum(r['attempts'] > 0 for r in values.values())
    refused = sum(r['refused'] for r in values.values())
    lines = [
        '# UE 离线字段实改核验：自动单值候选', '',
        f"扫描 {totals['layout_checked']:,} 个包（{totals['.uasset']:,} 个资产、{totals['.umap']:,} 张地图），"
        f"{sum(r['exports'] for r in classes.values()):,} 个导出、{sum(counts.values()):,} 个顶层属性实例。",
        f'按类、字段名（含静态下标）和顶层类型去重，共 **{len(counts):,}** 组，其中 **{len(tops):,}** 组至少一个值实改通过（{ratio(len(tops), len(counts))}）。',
        f'可见值路径全部通过 {len(all_values):,} 组，部分通过 {len(tops - all_values):,} 组，无通过值 {len(with_values - tops):,} 组，'
        f'没有可枚举值 {len(counts) - len(with_values):,} 组。“全部”只指已展开的值，不含原片和空容器。',
        f'按类、完整成员路径和类型签名细分，共 **{len(values):,}** 条值路径，**{len(passed):,}** 条实改通过（{ratio(len(passed), len(values))}），'
        f'取自 {len(packages):,} 个包、{len(exports):,} 个导出、{len({k[0] for k in passed}):,} 个类键。全部导出有 {len(classes):,} 个类键，'
        f'其中 {len(owners):,} 个含顶层标签。', '',
        '每条成功路径只要求一个真实实例：单独改值，文本、VSLB 复编，写包、复读新值，检查相邻标签、余段和其他导出，再从新包逆改并逐字节比较整包。',
        '单值候选包含清空、显式容器编辑、扩名和凭据撤销；不包含准备依赖、整组联动、删除默认标签或改用其他操作的专项结果。',
        '容器下标归并为 `[]`，Map 区分键和值。签名保留嵌套标签、旧数组元素名及实例结构类型；无独立标签的分量沿用上层 UE 类型。',
        '同路径每包至多试写一次，首次成功后仅计出现次数，普通拒绝最多尝试 8 次。未遍历原生余段内部、未序列化的默认字段或未知原片。', '',
        '## 值路径', '',
        '| 结果 | 条数 | 判据 |', '|---|---:|---|',
    ]
    descriptions = ('实改并还原', '已实际验证拒绝且输出不变', '按布局或身份保护跳过，未试写',
                    '没有合适的可逆候选', '所试候选均被拒绝，不推断所有取值', '包内绝对偏移等阻止重排')
    lines.extend(f'| `{key}` | {statuses[key]:,} | {label} |' for key, label in zip(STATES, descriptions))
    effects = Counter(values[k].get('effect', '') for k in passed)
    if effects and '' not in effects:
        lines += ['', '字段通过项按实际效果拆分：' + '、'.join(f'`{k}` {v:,}' for k, v in sorted(effects.items())) + '。',
                  '其中 `clear` 置空、`empty-string` 写入空串、`none` 复位名称、`fill` 填入非空值，其余 `replace` 为替换。']
    lines += ['', f'有 **{attempted:,}** 条不同路径实际调用了写入接口（含拒写测试），**{len(values) - attempted:,}** 条未试写。',
              f'共尝试 {trials:,} 次，其中 {refused:,} 次普通候选被拒或重排受限，含后续换包成功的早期尝试；预期拒写另计。',
              f"另有 {sum(k[-1] == 'empty' for k in paths):,} 条空投影、{sum(k[-1] == 'opaque' for k in paths):,} 条原片或跳过值记录，均不计为值路径。", '']
    reasons = Counter((r['status'], remaining(r)) for r in values.values() if r['status'] != 'verified')
    if reasons:
        lines += ['### 未通过值路径的原因', '', '| 状态 | 原因 | 条数 |', '|---|---|---:|']
        lines.extend(f'| `{status}` | {reason} | {n:,} |' for (status, reason), n in reasons.most_common())
        lines.append('')
    if body:
        widths = Counter(body[k].get('batch', 1) for k in visible - solo)
        batches = sum(n // w for w, n in widths.items())
        lines += ['## 资产正文复验', '',
                  f"对全部 {len(body):,} 条已通过的字段值路径重放同一实例：**{assets['verified']:,}** 条经正文文本和 VSLB 回写（{ratio(len(visible), len(body))}），"
                  f"与字段接口产物相同且逆改完整还原；{assets['hidden']:,} 条没有可见差异，{assets['rejected']:,} 条正文拒写，"
                  f"{assets['unprojectable']:,} 条改后无法投影。隐藏和拒写均不计为正文通过。",
                  f'正文成功中，单独写回 **{len(solo):,}** 条，另 **{len(visible - solo):,}** 条分 {batches:,} 批合并写回。'
                  '大包或大型导出可合并同一导出的等长改动，检查片段不重叠、复读后所有新值与预期相同；未通过时拆分复验。明细 `AssetBatch` 为本次正文写入的值数。', '',
                  f'以全部值路径为分母，正文通过率为 {ratio(len(visible), len(values))}；只对字段已通过的路径重放正文，未重放不表示正文拒写。', '']
        if repeated:
            lines += [f'另从合并通过的 {len({k[4] for k in repeated}):,} 种完整类型签名中抽取 {len(repeated):,} 条原路径，'
                      f'逐条单独写回并还原，全部通过。合计有 **{len(solo) + len(repeated):,}** 条不同路径具备正文单改证据。'
                      '补测与原批次重叠，不重复计入成功总数。', '']
        limits = Counter((r['status'], asset_reason(r)) for r in body.values() if r['status'] != 'verified')
        if limits:
            lines += ['| 正文结果 | 原因 | 条数 |', '|---|---|---:|']
            lines.extend(f'| `{status}` | {reason} | {n:,} |' for (status, reason), n in limits.most_common())
            lines.append('')
    else:
        lines += ['未附正文复验结果，字段通过不代表正文可写。', '']
    groups = Counter(map(owner_group, values))
    changed = Counter(map(owner_group, passed))
    written = Counter(map(owner_group, visible))
    lines += ['## 按类来源分解值路径', '', '不同包的生成类独立计数。下表单列两类字段密集的 RigVM 内存，避免将路径通过率误读为按类平均的通过率。', '',
              '| 类来源 | 值路径 | 字段通过 | 字段通过率 | 正文通过 |', '|---|---:|---:|---:|---:|']
    for name, n in groups.most_common():
        asset = f'{written[name]:,}' if body else '—'
        lines.append(f'| {name} | {n:,} | {changed[name]:,} | {ratio(changed[name], n)} | {asset} |')
    lines += ['', '## 按类与类型去重', '', '成功指该项下至少有一条值路径通过，不包含结构操作。各行分母不同，不相加。', '',
              '| 口径 | 清单 | 字段通过 | 正文通过 |', '|---|---:|---:|---:|']
    def coverage(label, group):
        def number(keys):
            return len({group(key) for key in keys} - {None})
        asset = f'{number(visible):,}' if body else '—'
        lines.append(f'| {label} | {number(counts):,} | {number(passed):,} | {asset} |')
    coverage('含标签的类键', lambda k: k[0])
    coverage('顶层属性种类', top_kind)
    coverage('顶层字段组', lambda k: k[:3])
    coverage('StructName', struct_name)
    coverage('StructSignature（含非零结构 GUID）', lambda k: k[2] if top_kind(k) == 'StructProperty' else None)
    coverage('Container', lambda k: k[2] if top_kind(k) in CONTAINERS else None)
    lines += ['', '## 逐种类', '', '| 顶层属性 | 实例 | 顶层组 | 有实改的组 | 值路径 | 实改通过 | 正文通过 |', '|---|---:|---:|---:|---:|---:|---:|']
    for kind in sorted(kinds):
        def total(keys):
            return sum(top_kind(key) == kind for key in keys)
        n = sum(v for k, v in counts.items() if top_kind(k) == kind)
        asset = f'{total(visible):,}' if body else '—'
        lines.append(f'| {kind} | {n:,} | {total(counts):,} | {total(tops):,} | {total(values):,} | {total(passed):,} | {asset} |')
    lines += ['', '有实例但没有值路径实改通过：' + ('、'.join(sorted(kinds - {top_kind(k) for k in passed})) or '无') + '。',
              '反射清单中未见真实顶层样本：' + ('、'.join(sorted(declared - kinds)) or '无') + '。', '',
              '## 结构操作与负例', '', '| 顶层属性 | 操作 | 实改通过 | 预期拒绝 | 候选被拒 | 重排受限 | 无可用候选 |', '|---|---|---:|---:|---:|---:|---:|']
    for (kind, name), s in sorted(operations.items()):
        lines.append(f"| {kind} | {name} | {s['verified']:,} | {s['guarded']:,} | {s['rejected']:,} | {s['blocked']:,} | {s['unavailable']:,} |")
    lines += ['', '结构操作与值路径分别统计。显式容器编辑先检查默认模式拒绝；等长数组重排按普通值写入。委托的绑定数保护与对象、函数配对的专项改写分开统计。',
              '此表仅统计输入包，不含合成包测试。离线字节一致不保证任意引用、业务语义或 UE 编辑器重存。实例列不能与路径明细逐行相加。', '',
              '## 如何定位', '',
              '先在 `classes.csv` 按 UE 类查导出和字段数量，再在 `fields.csv` 查顶层属性，最后在 `field-paths.csv` 按 Class、PropertyPath、TypeSignature 和 Operation 定位。',
              '类表和字段表的 `verified` 等列均为值路径条数。`groups` 是顶层组数，`changed` 是其中有实改的组数。包内生成类以短名和来源摘要区分。',
              '明细中的 Source 是输入根序号和相对包名，Export 和 Ordinal 从零计，ValueId 仅在该字段值的解析模型内有效。',
              '`AssetStatus` 为空表示未重放正文。`AssetSoloRecheck` 只标记合并后另做单改复验的条目，不改写原 `AssetBatch`。',
              '`ResultBlake3` 是单次正文重放对应的改后包摘要，只有实际记录时才填写。`Structural`、`Receipt`、`NamesAdded`、`Relocated` 为字段写入所需的条件，不是独立成功数。']
    (out / 'field-report.md').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    print('top', len(counts), 'changed', len(tops), 'values', len(values), dict(statuses), 'asset', dict(assets))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('paths', type=Path)
    parser.add_argument('--assets', type=Path, nargs='+', default=[])
    parser.add_argument('--single-checks', type=Path, nargs='+', default=[])
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    data = load(args.paths)
    body = read_assets(args.assets, data[0])
    report(*data, body, args.out, single_checks(args.single_checks, data[0], body))


if __name__ == '__main__':
    main()
