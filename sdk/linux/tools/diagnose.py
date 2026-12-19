"""Resolve guest addresses and review optional indirect-call feedback, without editing a title."""
import argparse
from collections import Counter, defaultdict
import contextlib
import io
import json
from pathlib import Path
import re
import struct
import subprocess
import tomllib

from inspect_xbe import inspect, SDK, inventory


def address(value):
    if type(value) is not int or not 0 <= value <= 0xffffffff:
        raise ValueError(f'not a guest address: {value!r}')
    return value


def records(path):
    with path.open(encoding='utf-8') as stream:
        for i, line in enumerate(stream, 1):
            try:
                row = json.loads(line)
                if row['kind'] not in ('call', 'jmp', 'state') or not re.fullmatch('[a-f0-9]{40}', row['sha1']):
                    raise ValueError('invalid event')
                address(row['site'])
                address(row['thread'])
                if row['kind'] == 'state':
                    if not isinstance(row['state'], dict) or not row['state']:
                        raise ValueError('missing register values')
                else:
                    address(row['target'])
                yield row
            except (TypeError, KeyError, ValueError) as error:
                raise ValueError(f'{path}:{i}: {error}') from error


def configs(path, ancestors=()):
    path = path.resolve()
    if len(ancestors) >= 32:
        raise ValueError('config include nesting exceeds 32 levels')
    if path in ancestors:
        raise ValueError(f'recursive TOML include: {path}')
    with path.open('rb') as f:
        data = tomllib.load(f)
    for name in data.get('includes', []):
        yield from configs(path.parent / name, (*ancestors, path))
    yield data


def analyse(args):
    kernel, hle = inventory()
    image = {}
    with contextlib.redirect_stdout(io.StringIO()):
        inspect(args.image, args.xdk, kernel, image)
    if 'entry' not in image:
        raise ValueError('cannot identify the XBE entry point')
    names = defaultdict(set)
    symbols, data, switches = {}, {}, {}
    for config in configs(args.config):
        symbols.update(config.get('symbols', {}))
        data.update(config.get('data', {}))
        for key, name in config.get('functions', {}).items():
            if name:
                names[int(key, 0)].add(name)
        for override in config.get('switch', []):
            switches[override['at']] = override['targets']
    for name, va in symbols.items():
        if va:
            names[va].add(name)
    exclusions = {va for va in data.values() if va}
    thunk = image['kernel_thunk']
    for i, row in enumerate(image['kernel_imports']):
        slot = thunk + 4*i
        names[slot].add(f"import {row['ordinal']} {row['name']}")
        exclusions.update(range(slot, slot+4))
    exclusions.update(range(thunk+4*len(image['kernel_imports']), thunk+4*len(image['kernel_imports'])+4))
    edges = Counter()
    addresses = set(map(address, args.address))
    traps = []
    for path in args.log:
        with path.open(errors='replace') as stream:
            for line in stream:
                match = re.search(r'guest trap at ([0-9a-fA-F]{8}): (.*)', line)
                if match:
                    va = int(match[1], 16)
                    addresses.add(va)
                    traps.append(dict(address=va, reason=match[2]))
                miss = re.search(r'indirect call to ([0-9A-Fa-f]{8}) .*return address ([0-9A-Fa-f]{8})', line)
                if miss:
                    addresses.update(int(v, 16) for v in miss.groups())
    for path in sorted({p.resolve() for p in args.events}):
        for row in records(path):
            if row['sha1'] != image['sha1']:
                raise ValueError(f'{path}: wrong XBE SHA-1')
            if row['kind'] != 'state':
                edges[row['site'], row['kind'], row['target']] += 1
                addresses.update((row['site'], row['target']))
    if not addresses:
        raise ValueError('no addresses, traps or indirect branches to analyse')
    proc = subprocess.run([args.recompiler, args.config, args.image, '--xdk', args.xdk, '--diagnose'],
                          text=True, input=''.join(f'{v}\n' for v in sorted(addresses)), capture_output=True)
    if proc.returncode:
        raise ValueError(proc.stderr.strip())
    index = {}
    for line in proc.stdout.splitlines():
        value, kind, flow, instruction, owners, known = line.split('\t')
        va = int(value)
        if known:
            switches[va] = [int(x) for x in known.split()]
        if va in exclusions:
            kind = 'data-or-import'
        if va >= 0xfd000000:
            kind = 'runtime-thunk-range'
            if 0xfe000000 <= va < 0xfe000000 + 400*4 and va % 4 == 0:
                ordinal = (va - 0xfe000000)//4
                names[va].add(f"kernel {ordinal} {kernel.get(ordinal, {}).get('name', '?')}")
        functions = [dict(entry=int(f), offset=va-int(f), names=sorted(names[int(f)])) for f in owners.split()]
        index[va] = dict(address=va, classification=kind, flow=flow, instruction=instruction,
                         names=sorted(names[va]), functions=functions)
    if index.keys() != addresses:
        raise ValueError('incomplete CFG report, rebuild xbe_recomp')
    calls, jumps, feedback = set(), defaultdict(set), []
    for (site, op, target), count in sorted(edges.items()):
        status = index[target]['classification']
        if index[site]['flow'] != op or not index[site]['functions']:
            status = 'source-mismatch'
        elif status == 'candidate':
            if op == 'call':
                calls.add(target)
            else:
                jumps[site].add(target)
        feedback.append(dict(site=site, kind=op, target=target, count=count, status=status))
    suggestions = []
    if calls:
        suggestions.append('[functions]\n' + '\n'.join(f'"0x{v:08X}" = ""' for v in sorted(calls)))
    for site, targets in sorted(jumps.items()):
        merged = sorted(targets.union(switches.get(site, [])))
        suggestions.append(f'[[switch]]\nat = 0x{site:08X}\ntargets = [' +
                           ', '.join(f'0x{v:08X}' for v in merged) + ']')
    return dict(sha1=image['sha1'], addresses=list(index.values()), traps=traps, feedback=feedback,
                suggestions=suggestions, warnings=image['warnings'],
                kernel_review=[r for r in image['kernel_imports'] if r['status'] in ('stub', 'unimplemented')],
                hle_review=[dict(name=k, address=v, status=hle.get(k, {}).get('status', 'unknown'))
                            for k, v in symbols.items() if not v or hle.get(k, {}).get('status') in (None, 'unimplemented', 'stub')])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--recompiler', type=Path, required=True)
    parser.add_argument('--xdk', type=Path, default=SDK.parent / 'xdk')
    parser.add_argument('--events', type=Path, nargs='+', default=[])
    parser.add_argument('--address', type=lambda v: int(v, 0), action='append', default=[])
    parser.add_argument('--log', type=Path, action='append', default=[])
    parser.add_argument('--json', action='store_true')
    try:
        args = parser.parse_args()
        report = analyse(args)
    except (OSError, ValueError, KeyError, TypeError, struct.error) as error:
        parser.exit(2, f'diagnose: {error}\n')
    if args.json:
        print(json.dumps(report, indent=2))
        return
    print('XBE', report['sha1'])
    for warning in report['warnings']:
        print('Warning:', warning)
    for r in report['addresses']:
        print(f"{r['address']:#010x} {r['classification']} {', '.join(r['names'])} {r['instruction']}")
        for f in r['functions']:
            print(f"  in {f['entry']:#010x} {f['offset']:+#x} {' '.join(f['names'])}")
    for trap in report['traps']:
        print(f"Trap {trap['address']:#010x} {trap['reason']}")
    for r in report['feedback']:
        print(f"{r['site']:#010x} {r['kind']} -> {r['target']:#010x} x{r['count']} {r['status']}")
    for r in report['kernel_review']:
        print('Kernel', r['ordinal'], r['name'], r['status'])
    for r in report['hle_review']:
        print('HLE', r['name'], r['status'] if r['address'] else 'unmatched')
    if report['suggestions']:
        print('Review only. Merge manually. A switch replaces inferred targets.')
        print('\n\n'.join(report['suggestions']))


if __name__ == '__main__':
    main()
