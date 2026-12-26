#!/usr/bin/env python3
"""Compare UE editor event graphs (JSON) with a raw EventGraph projection (VSL)."""
import argparse
import ast
from collections import defaultdict
import json
import re
from pathlib import Path


def projection(text):
    # Only the record/list syntax emitted by project_event_graphs.
    tokens = iter(re.findall(r'"(?:\\.|[^"\\])*"|[\w./-]+|[^\s,]', text))

    def take(expected):
        actual = next(tokens, None)
        if actual != expected:
            raise ValueError(f'expected {expected}, got {actual}')

    def value(token):
        if token == '{':
            fields = {}
            for key in tokens:
                if key == '}':
                    return fields
                if key in fields:
                    raise ValueError(f'duplicate field {key}')
                take('=')
                fields[key] = value(next(tokens, None))
        elif token == '[':
            items = []
            for item in tokens:
                if item == ']':
                    return items
                items.append(value(item))
        elif token is not None:
            if token.startswith('"'):
                return ast.literal_eval(token)
            return int(token) if token.isdecimal() else token
        raise ValueError('truncated projection')

    take('package')
    take('/ue/graphs')
    graphs = []
    for name in tokens:
        take(':')
        take('/ue/blueprint/EventGraph')
        graphs.append(value(next(tokens, None)))
    return graphs


def insert(table, key, item):
    if key in table:
        raise ValueError(f'duplicate {key}')
    table[key] = item


def snapshot(graph, editor):
    nodes, pins, links = {}, {}, {}
    rows = graph['nodes' if editor else 'Nodes']
    endpoints = []
    for node in rows:
        name, cls, guid, items = (node[k.lower() if editor else k] for k in ('Name', 'Class', 'Guid', 'Pins'))
        insert(nodes, name, (cls, guid.upper()))
        endpoints.append([])
        for pin in items:
            label, uid, category = (pin[k.lower() if editor else k] for k in ('Name', 'Id', 'Category'))
            direction = ('.Out' if pin['output'] else '.In') if editor else pin['Direction']
            if direction not in ('.Out', '.In'):
                raise ValueError(f'invalid direction {direction}')
            key = (name, uid.upper())
            insert(pins, key, (label, direction, category))
            endpoints[-1].append(key)

    def link(src, dst, kind):
        if pins[src][1] != '.Out' or pins[dst][1] != '.In':
            raise ValueError(f'wrong direction {src} -> {dst}')
        insert(links, (src, dst), kind)

    if editor:
        reverse = set()
        for node, keys in zip(rows, endpoints):
            for pin, key in zip(node['pins'], keys):
                for target in pin['links']:
                    owner, uid = target.rsplit('.', 1)
                    peer = (owner, uid.upper())
                    if pin['output']:
                        link(key, peer, '.Exec' if pin['category'] == 'exec' else '.Data')
                    elif (peer, key) in reverse:
                        raise ValueError(f'duplicate reverse link {peer} -> {key}')
                    else:
                        reverse.add((peer, key))
        if reverse != links.keys():
            raise ValueError(f'asymmetric editor links: {reverse ^ links.keys()}')
    else:
        for edge in graph['Links']:
            def endpoint(side):
                i, j = edge[side + 'Node'], edge[side + 'Pin']
                if not isinstance(i, int) or not isinstance(j, int) or not (0 <= i < len(rows) and 0 <= j < len(endpoints[i])):
                    raise ValueError(f'invalid {side} endpoint {i}/{j}')
                return endpoints[i][j]
            link(endpoint('From'), endpoint('To'), edge['Kind'])
    return {'nodes': nodes, 'pins': pins, 'links': links}


def check_flow(graph, links, events, actions):
    rows = graph['Nodes']
    entries = graph['Entries']
    if any(type(i) is not int or not 0 <= i < len(rows) for i in entries):
        raise ValueError('invalid entry index')
    if sorted(entries) != [i for i, n in enumerate(rows) if n['Pattern'] in ('Event', 'Entry')]:
        raise ValueError('entry list disagrees with node patterns')
    roots = {rows[i]['Name'] for i in entries}
    if not actions.keys() <= roots:
        raise ValueError(f'missing Enhanced Input entries {actions.keys() - roots}')
    if not events.keys() <= roots:
        raise ValueError(f'missing UE events {events.keys() - roots}')
    forward, inputs = defaultdict(set), defaultdict(set)
    for ((source, _), (target, _)), kind in links.items():
        if kind == '.Exec':
            forward[source].add(target)
        else:
            inputs[target].add(source)

    def closure(start, edges):
        seen, todo = set(), set(start)
        while todo:
            node = todo.pop()
            seen.add(node)
            todo.update(edges[node] - seen)
        return seen

    executed = closure(roots, forward)
    needed = closure(executed, inputs)
    for row in rows:
        name = row['Name']
        if name in actions and row.get('InputAction', '') != actions[name]:
            raise ValueError(f'{name} expected input action {actions[name]}, got {row.get("InputAction")}')
        flow = '.Execution' if name in executed else '.Dependency' if name in needed else '.Unreached'
        if row['Flow'] != flow:
            raise ValueError(f'{name} expected {flow}, got {row["Flow"]}')
        if events.get(name) not in (None, '', 'None', row['Function']):
            raise ValueError(f'{name} expected event {events[name]}, got {row["Function"]}')


def check(oracle, projected):
    expected, actual, events, actions = {}, {}, {}, {}
    for graph in oracle:
        if graph['kind'] == 'event':
            insert(expected, graph['graph'], snapshot(graph, True))
            events[graph['graph']] = {n['name']: n['event'] for n in graph['nodes'] if 'event' in n}
            actions[graph['graph']] = {n['name']: n['inputAction'] for n in graph['nodes'] if 'inputAction' in n}
    for graph in projected:
        insert(actual, graph['Name'], snapshot(graph, False))
        if graph['Name'] in expected:
            check_flow(graph, expected[graph['Name']]['links'], events[graph['Name']], actions[graph['Name']])
    if expected.keys() != actual.keys():
        raise ValueError(f'graph names differ: UE {list(expected)}, projection {list(actual)}')
    for name, tables in expected.items():
        for kind, left in tables.items():
            right = actual[name][kind]
            if left != right:
                key = next(k for k in (*left, *right) if left.get(k) != right.get(k))
                raise ValueError(f'{name} {kind} {key}: UE {left.get(key)}, projection {right.get(key)}')
        print(name, *(f'{k}={len(v)}' for k, v in tables.items()))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('oracle', type=Path)
    parser.add_argument('projection', type=Path)
    args = parser.parse_args()
    try:
        check(json.loads(args.oracle.read_text(encoding='utf-8-sig')),
              projection(args.projection.read_text(encoding='utf-8-sig')))
    except (OSError, SyntaxError, ValueError, KeyError, TypeError, AttributeError) as error:
        parser.exit(1, f'EventGraph check failed: {error}\n')
