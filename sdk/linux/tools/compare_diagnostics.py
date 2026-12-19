"""Compare selected guest checkpoints or matching Vulkan BMP captures."""
import argparse
from itertools import zip_longest
import json
from pathlib import Path
import struct

from diagnose import records


def states(path, args):
    for row in records(path):
        if row['kind'] != 'state':
            continue
        if args.thread is not None and row['thread'] != args.thread:
            continue
        if args.site and row['site'] not in args.site:
            continue
        for key in args.ignore:
            if key not in row['state']:
                raise ValueError(f'unknown register {key}')
            del row['state'][key]
        yield row


def compare_states(args):
    checked = 0
    for index, (left, right) in enumerate(zip_longest(states(args.left, args), states(args.right, args))):
        if not left or not right:
            return dict(equal=False, index=index, missing='left' if not left else 'right')
        if left['sha1'] != right['sha1']:
            raise ValueError('different XBE revisions')
        checked += 1
        if left == right:
            continue
        a, b = left.pop('state'), right.pop('state')
        result = dict(equal=False, index=index, left=left, right=right)
        if left == right:
            result['registers'] = {k: [a.get(k), b.get(k)] for k in sorted(a.keys() | b.keys())
                                   if a.get(k) != b.get(k)}
        return result
    if not checked:
        raise ValueError('no matching checkpoints')
    return dict(equal=True, checked=checked)


def bmp(path):
    data = path.read_bytes()
    if data[:2] != b'BM' or len(data) < 54:
        raise ValueError(f'{path}: invalid BMP')
    offset, header, width, height, planes, bits, compression = struct.unpack_from('<IIiiHHI', data, 10)
    if (header < 40 or planes != 1 or bits not in (24, 32) or compression or width <= 0 or not height or
            offset < 14 + header):
        raise ValueError(f'{path}: expected uncompressed 24/32-bit BMP')
    step = bits // 8
    stride = (width * step + 3) & ~3
    if offset + abs(height)*stride > len(data):
        raise ValueError(f'{path}: truncated pixels')
    rows = range(abs(height))
    if height > 0:
        rows = reversed(rows)
    pixels = b''.join(data[offset+y*stride:offset+y*stride+width*step] for y in rows)
    return (width, abs(height)), tuple(pixels[c::step] for c in range(3))


def compare_images(args):
    def files(path):
        if path.is_file():
            return {'image': path}
        return {p.name: p for p in path.glob('front_*.bmp')}
    left, right = files(args.left), files(args.right)
    if not left or not right:
        raise ValueError('no captures in one or both inputs')
    changes = []
    for name in sorted(left.keys() | right.keys()):
        if name not in left or name not in right:
            changes.append(dict(name=name, missing='left' if name not in left else 'right'))
            continue
        size, a = bmp(left[name])
        other, b = bmp(right[name])
        if size != other:
            changes.append(dict(name=name, left=size, right=other))
        elif a != b:
            changed = sum(any(x != y for x, y in zip(l, r)) for l, r in zip(zip(*a), zip(*b)))
            changes.append(dict(name=name, size=size, changed_pixels=changed))
    return dict(equal=not changes, paired=len(left.keys() & right.keys()), differences=changes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=['states', 'images'])
    parser.add_argument('left', type=Path)
    parser.add_argument('right', type=Path)
    parser.add_argument('--site', action='append', type=lambda v: int(v, 0))
    parser.add_argument('--thread', type=lambda v: int(v, 0))
    parser.add_argument('--ignore', action='append', default=[])
    args = parser.parse_args()
    try:
        if args.mode == 'images' and (args.site or args.thread is not None or args.ignore):
            parser.error('register and checkpoint options require states')
        result = compare_states(args) if args.mode == 'states' else compare_images(args)
    except (ValueError, OSError, struct.error) as error:
        parser.exit(2, f'compare: {error}\n')
    print(json.dumps(result, indent=2))
    return int(not result['equal'])


if __name__ == '__main__':
    raise SystemExit(main())
