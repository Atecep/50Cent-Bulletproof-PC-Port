#!/usr/bin/env python3
"""Inspect an original Xbox XBE using Python's standard library.

Run with --help for options.
Does not modify the original file or extract game content.
"""
from __future__ import annotations

import argparse
import hashlib
import contextlib
import io
import json
import re
import subprocess
import tempfile
import tomllib
import struct
import sys
from pathlib import Path

from runtime_coverage import MISSING, SDK, inventory

# Layout fields that may legitimately be omitted from a build's layout.toml
# even when their fallback macro in layout.h is kUnknown (0xFFFFFFFFu).
OPTIONAL_LAYOUT_FIELDS = {
    'CDevice_RefCount',
    'CDevice_VertexShaderHandle',
    'CDevice_ReportPages',
    'CDevice_OverlaySurface',
    'CDevice_OverlayFlip',
    'RenderState_Deferred',
    'RenderState_DeferredCount',
    'RenderState_Complex',
    'RenderState_ComplexAbsent',
    'TextureState_Sampler',
    'MixBins_Mask',
    'Voices_Shared',
    'Listener_SideLate',
    'Centre_Share',
    'Listener_Unsent',
}


def layout_fields(header_path: Path) -> tuple[set[str], set[str]]:
    text = header_path.read_text(encoding='utf-8')
    required: set[str] = set()
    optional: set[str] = set()
    for name, default in re.findall(r'^#ifndef XDK_(\w+)\s*\n\s*#define XDK_\1\s+(\S+)', text, re.MULTILINE):
        is_unknown = default.lower() in {'0xffffffffu', '0xffffffff'}
        if name in OPTIONAL_LAYOUT_FIELDS or not is_unknown:
            optional.add(name)
        else:
            required.add(name)
    return required, optional


def u32(blob: bytes, offset: int) -> int:
    if offset < 0 or offset + 4 > len(blob):
        raise ValueError(f"Offset 0x{offset:X} outside file")
    return struct.unpack_from('<I', blob, offset)[0]


def inspect(path: Path, xdk: Path, kernel: dict, report: dict) -> None:
    blob = path.read_bytes()
    if blob[:4] != b'XBEH':
        raise ValueError('Invalid XBE header (expected XBEH). Check ISO extraction.')

    base = u32(blob, 0x104)
    headers_size = u32(blob, 0x108)
    section_count = u32(blob, 0x11C)
    section_table_va = u32(blob, 0x120)
    if section_count > 1024:
        raise ValueError(f'Implausible section count: {section_count}')

    def va_to_off(va: int, size: int = 1) -> int:
        header_offset = va - base
        if va >= base and 0 <= header_offset and header_offset + size <= min(headers_size, len(blob)):
            return header_offset
        table_offset = section_table_va - base
        if not (0 <= table_offset and table_offset + section_count * 56 <= len(blob)):
            raise ValueError('Section headers are invalid or outside the XBE header')
        for i in range(section_count):
            section_offset = table_offset + 56 * i
            virtual_addr = u32(blob, section_offset + 4)
            raw_addr = u32(blob, section_offset + 12)
            raw_size = u32(blob, section_offset + 16)
            displacement = va - virtual_addr
            if 0 <= displacement and displacement + size <= raw_size and raw_addr + displacement + size <= len(blob):
                return raw_addr + displacement
        raise ValueError(f'Cannot locate VA 0x{va:08X} in XBE file')

    report.update(file=str(path), size=len(blob), sha1=hashlib.sha1(blob).hexdigest(),
                  sha256=hashlib.sha256(blob).hexdigest(), image_base=base,
                  sections=[], warnings=[], libraries=[], xdk_builds=[])
    print(f'File: {path}')
    print(f'Size: {len(blob):,} bytes')
    print(f'SHA-1: {report["sha1"]}')
    print(f'SHA-256: {report["sha256"]}')
    print(f'Image base: 0x{base:08X} | Sections: {section_count}')

    image_size = u32(blob, 0x10C)
    report['virtual_size'] = image_size
    print(f'Virtual size: {image_size:#x}')
    table_offset = section_table_va - base
    if not 0 <= table_offset <= min(headers_size, len(blob)) - section_count * 56:
        raise ValueError('Invalid section table')
    for i in range(section_count):
        off = section_table_va - base + i * 56
        flags, va, size, raw, raw_size, name_va = struct.unpack_from('<6I', blob, off)
        name_off = va_to_off(name_va)
        name = blob[name_off:name_off + 64].split(b'\0', 1)[0].decode('ascii', errors='replace')
        report['sections'].append(dict(name=name, address=va, virtual_size=size,
                                       file_offset=raw, file_size=raw_size, flags=flags))
        print(f'  section {name}: VA {va:#010x}, size {size:#x}, file {raw:#x}+{raw_size:#x}, flags {flags:#x}')
        if raw + raw_size > len(blob):
            warn(report, f'{name} section data exceeds file bounds')

    report_imports(blob, va_to_off, base, image_size, kernel, report)
    cert_va = u32(blob, 0x118)
    if cert_va:
        try:
            cert_offset = va_to_off(cert_va, 0x5C)
            title_id = u32(blob, cert_offset + 8)
            title = blob[cert_offset + 12: cert_offset + 92].decode('utf-16-le', errors='replace').split('\x00', 1)[0]
            report.update(title_id=title_id, title=title)
            print(f'Title ID: {title_id:08X}')
            print(f'Title: {title or "(no title in certificate)"}')
        except (ValueError, struct.error) as exc:
            warn(report, f'could not decode certificate ({exc})')

    count = u32(blob, 0x160)
    versions_va = u32(blob, 0x164)
    if count > 128:
        raise ValueError(f'Implausible library version count: {count}')
    if not count or not versions_va:
        print('No library version table available; XDK build could not be inferred.')
        return

    start = va_to_off(versions_va, count * 16)
    print('\nLinked libraries (XDK build numbers):')
    builds: list[int] = []
    for i in range(count):
        name_bytes, major, minor, build, flags = struct.unpack_from('<8sHHHH', blob, start + 16 * i)
        name = name_bytes.rstrip(b'\x00 ').decode('ascii', errors='replace')
        report['libraries'].append(dict(name=name, major=major, minor=minor, build=build, flags=flags))
        hint = ''
        if name.upper().startswith(('D3D', 'XGR', 'D3DX')):
            hint = ' [graphics]'
        elif name.upper().startswith(('DSOUND', 'XACT', 'WMA', 'XMEDIA')):
            hint = ' [audio/media]'
        print(f'  {name or "(unnamed)":9s} {major}.{minor}.{build} (flags 0x{flags:04X}){hint}')
        if build:
            builds.append(build)

    if builds:
        preferred = [lib['build'] for name in ('D3D8', 'D3D8LTCG', 'XAPILIB')
                     for lib in report['libraries'] if lib['name'] == name and lib['build']]
        candidate = (preferred or builds)[0]
        print(f'\nLikely XDK build: {candidate} (verify with XboxXBERecomp xbe_symbols)')
        report['likely_xdk_build'] = candidate
        print(f'XDK metadata directory: {xdk}')
        required_layouts, optional_layouts = layout_fields(SDK / 'runtime/xdk/layout.h')
        for build in sorted(set(builds)):
            folder = xdk / str(build)
            signatures = (folder / 'signatures.toml').is_file()
            ltcg_sets = sorted(p.name for p in folder.glob('ltcg_*.toml') if p.is_file())
            layout_file = folder / 'layout.toml'
            layout = layout_file.is_file()
            row = dict(build=build, signatures=signatures, ltcg_sets=ltcg_sets, layout=layout)
            report['xdk_builds'].append(row)
            ltcg_note = f', ltcg {len(ltcg_sets)} ({", ".join(ltcg_sets)})' if ltcg_sets else ''
            print(f'  {build}: signatures {"present" if signatures else "missing"}{ltcg_note}, '
                  f'layout {"present" if layout else "missing"}')
            if layout:
                try:
                    entries = tomllib.loads(layout_file.read_text(encoding='utf-8')).get('layout', {})
                    if not isinstance(entries, dict):
                        raise ValueError('expected a [layout] table')
                    def valid_field(key: str) -> bool:
                        return type(entries.get(key)) is int and 0 <= entries[key] < 0xffffffff
                    row['unknown_layout_fields'] = sorted(
                        key for key in required_layouts if not valid_field(key))
                    row['missing_optional_layout_fields'] = sorted(
                        key for key in optional_layouts if not valid_field(key))
                    if row['unknown_layout_fields']:
                        warn(report, f'XDK {build} lacks runtime layout fields: ' +
                             ', '.join(row['unknown_layout_fields']))
                except (OSError, ValueError) as exc:
                    row['layout_error'] = str(exc)
                    warn(report, f'cannot read {layout_file}: {exc}')
        print('Signature matches and layout compatibility require verification.')


def warn(report, message):
    report['warnings'].append(message)
    print(f'warning: {message}')


def report_imports(blob, va_to_off, base, size, kernel, report):
    report['kernel_imports'] = []
    if u32(blob, 0x15C):
        warn(report, 'non-kernel import directory present; import resolution needs manual review')
    for kind, entry_key, thunk_key in (
        ('retail', 0xA8FC57AB, 0x5B6D40B6),
        ('debug', 0x94859D4B, 0xEFB1F152),
    ):
        entry = u32(blob, 0x128) ^ entry_key
        thunk = u32(blob, 0x158) ^ thunk_key
        if base <= entry < base + size and base <= thunk < base + size:
            break
    else:
        warn(report, 'could not decode entry and kernel thunk addresses')
        return
    print(f'Entry: {entry:#010x} ({kind}), kernel thunk: {thunk:#010x}')
    report.update(entry=entry, image_kind=kind, kernel_thunk=thunk)
    print('Kernel imports (reviewed runtime coverage):')
    for index in range(4096):
        try:
            value = u32(blob, va_to_off(thunk + index * 4, 4))
        except ValueError:
            warn(report, 'kernel thunk table extends beyond file-backed data')
            break
        if not value:
            break
        ordinal = value & 0x7fffffff
        row = kernel.get(ordinal, dict(ordinal=ordinal, name='unknown', status=MISSING))
        report['kernel_imports'].append(row)
        print_row(row, f'{ordinal:3} ')
    else:
        warn(report, 'unterminated or unusually large thunk table')


def print_row(row, prefix=''):
    notes = f' ({row["notes"]})' if 'notes' in row else ''
    print(f'  {prefix}{row["name"]}: {row["status"]}{notes}')


def run_tool(report, name, tool, *args):
    result = subprocess.run([str(tool.resolve()), *map(str, args)], text=True,
                            errors='replace', stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    report.setdefault('tools', {})[name] = dict(exit_code=result.returncode, output=result.stdout)
    print(result.stdout, end='')
    return result.returncode


def compatibility(args, report):
    kernel, hle = inventory()
    xdk = args.xdk.resolve()
    if (xdk / 'xdk').is_dir():
        xdk = xdk / 'xdk'
    inspect(args.image.resolve(), xdk, kernel, report)
    with tempfile.TemporaryDirectory(prefix='xber-analysis-') as work:
        config = args.config
        if args.symbols and not config:
            config = Path(work) / 'game.toml'
            if run_tool(report, 'scanner', args.symbols, args.image.resolve(), xdk,
                        '--out', config, '--name', 'game'):
                return 1
        if config:
            data = tomllib.loads(config.read_text(encoding='utf-8'))
            symbols = data.get('symbols', {})
            if not isinstance(symbols, dict) or any(type(address) is not int for address in symbols.values()):
                raise ValueError(f'{config}: expected integer addresses in [symbols]')
            report['selected_xdk_build'] = data.get('xbe', {}).get('xdk')
            report['unmatched_symbols'] = sorted(name for name, address in symbols.items() if not address)
            report['hle_matches'] = []
            print('Matched XDK symbols (a missing HLE replacement may run as guest code):')
            for name, address in sorted(symbols.items()):
                if address:
                    row = dict(hle.get(name, dict(name=name, status=MISSING)), address=address)
                    print_row(row)
                    report['hle_matches'].append(row)
            print(f'Unmatched scanner symbols: {len(report["unmatched_symbols"])}')
        if args.recompiler:
            print('Recompiler diagnostics:')
            return run_tool(report, 'recompiler', args.recompiler, config.resolve(),
                            args.image.resolve(), Path(work) / 'generated', '--xdk', xdk)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description='Inspect XBE metadata and report runtime coverage.')
    parser.add_argument('image', type=Path)
    parser.add_argument('--xdk', type=Path, default=SDK.parent / 'xdk')
    parser.add_argument('--symbols', type=Path, help='Path to the built xbe_symbols scanner')
    parser.add_argument('--recompiler', type=Path, help='Path to the built xbe_recomp')
    parser.add_argument('--config', type=Path, help='Use existing title TOML instead of scanning')
    parser.add_argument('--json', action='store_true', help='Write a structured compatibility report to stdout')
    args = parser.parse_args()
    if args.recompiler and not (args.config or args.symbols):
        parser.error('--recompiler requires --symbols or --config')
    report = {'schema_version': 1}
    try:
        with contextlib.redirect_stdout(io.StringIO() if args.json else sys.stdout):
            status = compatibility(args, report)
    except (OSError, ValueError, struct.error) as exc:
        report['error'] = str(exc)
        print(f'Error: {exc}', file=sys.stderr)
        status = 1
    if args.json:
        print(json.dumps(report, indent=2))
    return status

if __name__ == '__main__':
    raise SystemExit(main())
