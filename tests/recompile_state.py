"""Execute synthetic IA-32 sequences through the real translator."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from synthetic_xbe import generate

recomp, compiler, sdk, scratch = sys.argv[1:]
sdk = Path(sdk)
with tempfile.TemporaryDirectory(dir=scratch) as tmp:
    root = Path(tmp)
    image, config = generate(root)
    data = bytearray(image.read_bytes()[:4096]) + bytearray(256)
    struct.pack_into('<I', data, 0x158, 0x110fc ^ 0x5B6D40B6)
    struct.pack_into('<6I', data, 0x180, 6, 0x11000, 256, 4096, 256, 0x101c0)
    # Dispatch by ESI, with an interior zero followed by reachable code.
    data[4096:4103] = bytes.fromhex('ff 24 b5 c0 10 01 00')
    cases = ['f6 f9', '', '66 f7 f9', 'f7 f9', 'f6 f1', '66 f7 f1', 'f7 f1',
             'db e3 d9 e8 d9 ee 0f ae 00', '0f ae 08 dd 30', 'dd 20 d9 30',
             '66 d9 20 66 dd 30', '0f 6e c1 0f ae 00 0f 77',
             'cd 2d cc b8 37 13 00 00']
    for i, code in enumerate(cases):
        if not code:
            continue
        pos = 16 + 12 * i
        struct.pack_into('<I', data, 4096 + 192 + i * 4, 0x11000 + pos)
        payload = bytes.fromhex(code + ' c3')
        data[4096 + pos:4096 + pos + len(payload)] = payload
    image.write_bytes(data)
    subprocess.run([recomp, config, image, root, '--xdk', sdk.parent / 'xdk'], check=True)
    source, = root.glob('x86_recomp.*.cpp')
    (root / 'table.bin').write_bytes(data[4096 + 192:])
    subprocess.run([compiler, '-std=c++20', '-O2', '-I', sdk / 'runtime', '-I', root,
                    source, Path(__file__).with_suffix('.cpp'), '-o', root / 'probe'], check=True)
    subprocess.run([root / 'probe'], cwd=root, check=True)
