import csv
import json
import tempfile
import unittest
from pathlib import Path

from offline_path_report import path_key, read_assets, read_replays
from offline_witness_report import (IDENTITY, POSITION, action, compare_previous, current_gaps, direct, identity, load_pairs,
                                    location, read_moves, write_previous, write_replacements)


class EvidenceTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.field = {'kind': 'Path', 'class': 'local:1/Fixture.uasset:Example_C', 'field': 'Data', 'member': '.Item',
                      'type': 'StructProperty(Example)', 'signature': 'StructProperty(Example) / IntProperty', 'operation': 'value',
                      'status': 'verified', 'reason': 'field edit', 'count': 1, 'seen': 1, 'attempts': 1, 'refused': 0,
                      'source': '1/Fixture.uasset', 'export': 1, 'ordinal': 0, 'value': 2, 'batch': 1, 'target': '',
                      'target_source': '', 'curve_source': '', 'effect': 'replace', 'preparation': '', 'structural': False,
                      'receipt': False, 'names_added': 0, 'relocated': False, 'result_digest': 'a' * 64}
        self.asset = dict(self.field, kind='AssetPath', reason='asset and field bytes match')
        self.fields = self.shard('field', self.field)
        self.assets = self.shard('asset', self.asset)

    def shard(self, name, *rows):
        path = self.root / name / '0.out.jsonl'
        path.parent.mkdir(exist_ok=True)
        totals = [dict(kind='Total', key=k, count=1) for k in ('.uasset', 'roots', 'layout_checked')]
        path.write_text(''.join(json.dumps(r) + '\n' for r in (*rows, *totals)), encoding='utf-8')
        return path.parent

    def previous(self, *items):
        path = self.root / 'old.csv'
        with path.open('w', encoding='utf-8-sig', newline='') as stream:
            writer = csv.writer(stream)
            writer.writerow((*IDENTITY, *POSITION, 'Status', 'AssetStatus', '原因分类'))
            for row in items:
                writer.writerow((*identity(row), *location(row), 'verified', 'rejected', '正文拒写'))
        return path

    def test_pair(self):
        pairs = load_pairs([self.fields], [self.assets])
        self.assertEqual(pairs[identity(self.field)], (self.field, self.asset))
        key = path_key(self.field)
        body = {key: self.asset}
        self.assertEqual(read_assets([], {key: self.field}, body), body)
        self.assertEqual(read_assets([self.assets], {key: self.field}), body)
        with self.assertRaises(ValueError):
            read_assets([self.assets], {key: self.field}, body)
        with self.assertRaises(ValueError):
            read_assets([], {key: dict(self.field, ordinal=1)}, body)

    def test_bad_replays(self):
        for change in (dict(result_digest='b' * 64), dict(result_digest='x'), dict(export=2), dict(value=3),
                       dict(receipt=0), dict(target='/Script/Engine.Actor'), dict(target_source='1/Other.uasset'),
                       dict(source='1/../Fixture.uasset'), dict(source='1//Fixture.uasset'), dict(source='2/Fixture.uasset'),
                       dict(effect='clear'), dict(seen=True), dict(batch=2), dict(status='hidden'), dict(operation='record')):
            with self.subTest(change=change), self.assertRaises(ValueError):
                load_pairs([self.fields], [self.shard('bad', dict(self.asset, **change))])
        with self.assertRaises(ValueError):
            read_replays([self.assets, self.assets])
        with self.assertRaises(ValueError):
            read_replays([self.shard('bad', self.asset, dict(kind='Issue'))])
        with self.assertRaises(ValueError):
            read_replays([self.shard('bad', self.asset, dict(kind='Total', key='roots', count=1))])
        with self.assertRaises(ValueError):
            load_pairs([self.fields], [])

    def test_labels(self):
        labels = {action(dict(self.field, **change)) for change in (
            {}, dict(effect='clear'), dict(target='Import:-2:Other'), dict(preparation='import'), dict(names_added=1, receipt=True), dict(structural=True),
            dict(receipt=True), dict(operation='record'), dict(operation='record', preparation='local'),
            dict(operation='record', effect='removed'), dict(operation='record', effect='key-swap'),
            dict(operation='prune', effect='remove-default'))}
        self.assertEqual(len(labels), 12)
        self.assertEqual(action(dict(self.field, operation='record', effect='notify-swap')), '重排或交换')
        for change in (dict(effect=''), dict(effect='removed'), dict(names_added=1), dict(preparation='local'),
                       dict(target='Export:-3:Other'), dict(target='Import:-2:Other', effect='clear'),
                       dict(operation='prune'), dict(result_digest=''), dict(operation='record', effect='remove-default')):
            with self.subTest(change=change), self.assertRaises(ValueError):
                load_pairs([self.shard('l', dict(self.field, **change))], [self.shard('r', dict(self.asset, **change))])

    def test_soft_path(self):
        spec = dict(target='/Game/Other.Other', target_source='1/Other.uasset', preparation='soft')
        def pair(**change):
            row = dict(spec, **change)
            return load_pairs([self.shard('l', dict(self.field, **row))], [self.shard('r', dict(self.asset, **row))])
        self.assertEqual(action(pair()[identity(self.field)][0]), '准备依赖后单值修改')
        for change in (dict(operation='record'), dict(effect='clear'), dict(target_source=''),
                       dict(target_source=self.field['source']), dict(curve_source='1/Curve.uasset')):
            with self.subTest(change=change), self.assertRaises(ValueError):
                pair(**change)

    def test_current_locations(self):
        key, name = path_key(self.field), identity(self.field)
        pairs = load_pairs([self.fields], [self.assets])
        same = {name: (dict(self.field, export=2, operation='record'), dict(self.asset, export=2, operation='record'))}
        paths = {key: dict(self.field, export=2, status='protected')}
        self.assertEqual(current_gaps(paths, {}, pairs, same), same)
        self.assertEqual(pairs[name][0]['export'], 1)
        for data, body, orig in ((paths, {}, same), (paths, {}, {}), ({key: self.field}, {}, pairs), (paths, {key: self.asset}, pairs)):
            with self.assertRaises(ValueError):
                current_gaps(data, body, orig, same)

    def test_replacements(self):
        name = identity(self.field)
        cleared = {name: (dict(self.field, effect='clear'), dict(self.asset, effect='clear'))}
        def replace(**changes):
            params = dict({'target': 'Import:-2:Other', 'result_digest': 'c' * 64}, **changes)
            alt = {name: (dict(self.field, **params), dict(self.asset, **params))}
            return write_replacements(self.root, cleared, alt)
        self.assertEqual(replace(), {'existing': 1})
        for change in (dict(effect='clear'), dict(target=''), dict(operation='record'), dict(ordinal=4), dict(result_digest='a' * 64)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                replace(**change)

    def test_direct(self):
        self.assertTrue(direct(self.field))
        self.assertTrue(direct(dict(self.field, effect='fill')))
        for change in (dict(operation='record'), dict(operation='prune', effect='remove-default'), dict(effect='empty-string'),
                       dict(effect='none'), dict(effect='clear'), dict(effect='key-swap'), dict(structural=True),
                       dict(names_added=1), dict(receipt=True), dict(relocated=True), dict(preparation='import')):
            with self.subTest(change=change):
                self.assertFalse(direct(dict(self.field, **change)))
        name = identity(self.field)
        cleared = {name: (dict(self.field, effect='clear'), dict(self.asset, effect='clear'))}
        def review(previous, moves, pairs, **changes):
            opts = dict({'target': 'Import:-2:Other', 'result_digest': 'c' * 64}, **changes)
            alt = {name: (dict(self.field, **opts), dict(self.asset, **opts))}
            write_previous(self.root, self.previous(previous), moves, pairs, alt)
            with (self.root / 'original-gaps.csv').open(encoding='utf-8-sig', newline='') as stream:
                return next(csv.DictReader(stream))
        row = review(self.field, {}, cleared)
        self.assertEqual((row['OriginalStatus'], row['OriginalAssetStatus'], row['Original原因分类']), ('verified', 'rejected', '正文拒写'))
        self.assertEqual((row['Effect'], row['AlternativeEffect'], row['直接赋值依据']), ('clear', 'replace', '同位非空替换'))
        alt = review(self.field, {}, cleared, structural=True)
        self.assertEqual((alt['AlternativeAction'], alt['直接赋值依据']), ('显式容器内单值修改', ''))
        self.assertFalse(review(dict(self.field, export=7), {}, cleared)['AlternativeEffect'])
        old = dict(self.field, member='', value=1)
        expanded = review(old, {identity(old): (old, self.field)}, {name: (self.field, self.asset)})
        self.assertEqual((expanded['定位结果'], expanded['直接赋值依据']), ('原片展开后子值', ''))
        with self.assertRaises(ValueError):
            review(self.field, {}, cleared, ordinal=5)

    def test_previous(self):
        pairs = load_pairs([self.fields], [self.assets])
        old = dict(self.field, value=7)
        self.assertEqual(list(compare_previous(self.previous(old), {}, pairs))[0][3], '缺少原位复验')
        other = dict(self.field, member='.Flag', value=5)
        path = self.root / 'moves.jsonl'
        moves = [dict(kind='Position', old=old, current=self.field), dict(kind='Position', old=other, current=None)]
        path.write_text(''.join(json.dumps(r) + '\n' for r in moves), encoding='utf-8')
        positions = read_moves([path], 1)
        found, actions = write_previous(self.root, self.previous(old, other), positions, pairs)
        self.assertEqual(found, {'值编号调整': 1, '原版未序列化': 1})
        self.assertEqual(actions, {'普通单值修改': 1})
        with self.assertRaises(ValueError):
            list(compare_previous(self.previous(old, old), {}, pairs))
        with self.assertRaises(ValueError):
            list(compare_previous(self.previous(self.field), positions, pairs))
        for change in (dict(member='.Other'), dict(export=3), dict(ordinal=3), dict(source='1/Other.uasset'), dict(value=7),
                       dict(member='.Item.Sub', signature='StructProperty(Example) / BoolProperty')):
            path.write_text(json.dumps(dict(moves[0], current=dict(self.field, **change))), encoding='utf-8')
            with self.subTest(change=change), self.assertRaises(ValueError):
                read_moves([path], 1)


if __name__ == '__main__':
    unittest.main()
