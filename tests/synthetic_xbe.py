"""Build and exercise a minimal XBE assembled from scratch."""
from pathlib import Path
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import tomllib


def generate(root, *, boot=False, build=5849):
    root = Path(root)
    (root / 'assets').mkdir(parents=True, exist_ok=True)
    (root / 'config').mkdir(exist_ok=True)
    base = 0x10000
    entry = base + 0x1000
    data = bytearray(0x1008)
    data[:4] = b'XBEH'
    for offset, value in {
        0x104: base, 0x108: 0x1000, 0x10C: 0x2000, 0x11C: 1,
        0x120: base + 0x180, 0x128: entry ^ 0xA8FC57AB,
        0x130: 0x10000, 0x158: (entry + 4) ^ 0x5B6D40B6,
        0x160: 1, 0x164: base + 0x1D0,
    }.items():
        struct.pack_into('<I', data, offset, value)
    struct.pack_into('<6I', data, 0x180, 6, entry, 8, 0x1000, 8, base + 0x1C0)
    data[0x1C0:0x1C6] = b'.text\0'
    struct.pack_into('<8sHHHH', data, 0x1D0, b'XAPILIB', 1, 0, build, 0)
    data[0x1000:0x1003] = b'\x31\xc0\xc3'  # xor eax, eax; ret
    if boot:
        # push 7; call dword ptr [0x11010]; ret. The ordinal handler exits the host.
        code = bytes.fromhex('6a 07 ff 15 10 10 01 00 c3')
        data.extend(bytes(0x18 - 8))
        struct.pack_into('<I', data, 0x158, (entry + 0x10) ^ 0x5B6D40B6)
        struct.pack_into('<6I', data, 0x180, 6, entry, 0x18, 0x1000, 0x18, base + 0x1C0)
        data[0x1000:0x1000 + len(code)] = code
        struct.pack_into('<I', data, 0x1010, 0x80000031)
    image = root / 'assets/default.xbe'
    image.write_bytes(data)
    config = root / 'config/game.toml'
    config.write_text('[xbe]\npath = "assets/default.xbe"\nentry = 0x11000\n'
                      'out = "generated/game"\nxdk = 5849\npartitions = 1\n'
                      'code_sections = [".text"]\n')
    return image, config


def test_mixed_xdk(root, scanner):
    image, _ = generate(root)
    data = bytearray(image.read_bytes())
    struct.pack_into('<I', data, 0x160, 2)
    struct.pack_into('<8sHHHH', data, 0x1e0, b'DSOUND', 1, 0, 4831, 0)
    data[0x1c0:0x1c7] = b'DSOUND\0'
    image.write_bytes(data)
    primary = root / 'xdk/5849'
    primary.mkdir(parents=True)
    (primary / 'layout.toml').write_text('')
    (primary / 'signatures.toml').write_text('[symbols]\nProbe = {}\n')
    extra = root / 'xdk/4831'
    extra.mkdir()
    fingerprint = 0
    for byte in data[0x1000:0x1003]:
        fingerprint = (fingerprint * 0x100000001b3 + byte + 1) & ((1 << 64) - 1)
    sig = f'{{sec="DSOUND", len=3, hash="{fingerprint:#x}"}}'
    for ambiguous in (False, True):
        symbols = f'[symbols]\nProbe = {sig}\n'
        if ambiguous:
            symbols += f'Other = {sig}\n'
        (extra / 'signatures.toml').write_text(symbols)
        result = subprocess.run([scanner, image, primary.parent], text=True, capture_output=True, check=True)
        config = tomllib.loads(result.stdout)
        if config['xbe']['xdk'] != 5849 or config['symbols']['Probe'] != (0 if ambiguous else 0x11000):
            raise ValueError(result)
    (primary / 'signatures.toml').write_text('[symbols]\nProbe = {count=2, nth=2}\n')
    result = subprocess.run([scanner, image, primary.parent], text=True, capture_output=True)
    if not result.returncode or 'invalid nth/count' not in result.stderr:
        raise ValueError(result)


def test(recompiler, scanner, xdk, inspector, scratch):
    # Child tools that use temporary files should stay under the test build directory.
    os.environ.update(TMPDIR=str(scratch), TMP=str(scratch), TEMP=str(scratch))
    with tempfile.TemporaryDirectory(dir=scratch) as work:
        work = Path(work)
        test_mixed_xdk(work / "mixed", scanner)
        image, config = generate(work)
        output = work / 'generated'
        subprocess.run([recompiler, config, image, output, '--xdk', xdk], check=True)
        stats = (output / 'x86_recomp_stats.txt').read_text()
        if 'functions 1\n' not in stats or 'unimplemented' in stats:
            raise ValueError(stats)
        result = subprocess.check_output([sys.executable, "-B", inspector, image], text=True)
        if 'Likely XDK build: 5849' not in result:
            raise ValueError(result)
        report = json.loads(subprocess.check_output([sys.executable, "-B", inspector, image, '--json'], text=True))
        if report['likely_xdk_build'] != 5849 or report['kernel_imports']:
            raise ValueError(report)
        broken_output = subprocess.run([recompiler, config, image, config, '--xdk', xdk],
                                       capture_output=True, text=True)
        if broken_output.returncode != 1 or 'xbe_recomp:' not in broken_output.stderr:
            raise ValueError(broken_output)

        tail = work / 'zero-tail.xbe'
        blob = bytearray(image.read_bytes()[:0x1001])
        struct.pack_into('<II', blob, 0x188, 5, 0x1000)
        struct.pack_into('<I', blob, 0x190, 1)
        blob[0x1000] = 0xb8  # mov eax, imm32, with the immediate in the virtual zero tail
        tail.write_bytes(blob)
        subprocess.run([recompiler, config, tail, output, '--xdk', xdk], check=True)
        if 'mov eax, 0x00' not in (output / 'x86_recomp.0.cpp').read_text():
            raise ValueError('Instruction ending in the virtual zero tail was not translated')
        config.write_text(config.read_text().replace('partitions = 1', 'partitions = -1'))
        bad_config = subprocess.run([recompiler, config, image, output, '--xdk', xdk],
                                    capture_output=True, text=True)
        if bad_config.returncode != 1 or '[xbe].partitions' not in bad_config.stderr:
            raise ValueError(bad_config)
        config.write_text(config.read_text().replace('partitions = -1', 'partitions = 1'))
        invalid = work / 'invalid.xbe'
        invalid.write_bytes(image.read_bytes()[:0x181])
        result = subprocess.run([recompiler, config, invalid, output, '--xdk', xdk],
                                capture_output=True, text=True)
        if result.returncode != 1 or 'invalid XBE header' not in result.stderr:
            raise ValueError(f'Invalid image result: {result}')


if __name__ == '__main__':
    test(*(Path(arg) for arg in sys.argv[1:]))
