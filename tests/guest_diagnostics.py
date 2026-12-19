"""Private synthetic IA-32 fixture with one unresolved CALL and one indirect JMP."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import tomllib

from synthetic_xbe import generate

recompiler, compiler, sdk, scratch = sys.argv[1:]
sdk = Path(sdk)


def run(*args, expected=0, **kwargs):
    result = subprocess.run(args, text=True, capture_output=True, **kwargs)
    if result.returncode != expected:
        raise ValueError(result)
    return result.stdout


with tempfile.TemporaryDirectory(dir=scratch) as work:
    root = Path(work)
    image, config = generate(root)
    data = bytearray(image.read_bytes()[:4096]) + bytearray(64)
    struct.pack_into('<I', data, 0x158, 0x1103c ^ 0x5B6D40B6)
    struct.pack_into('<6I', data, 0x180, 6, 0x11000, 80, 4096, 64, 0x101c0)
    data[4096:4100] = bytes.fromhex('ff d0 ff e1')
    data[4112:4116] = bytes.fromhex('31 c0 c3 c3')
    image.write_bytes(data)
    original = config.read_text() + 'gap_fill=false\npointer_seeds=false\ndata_ranges=[[0x11020,0x11024]]\n'
    compile_args = [recompiler, config, image, root, '--xdk', sdk.parent / 'xdk']
    config.write_text(original)
    run(*compile_args)
    source, = root.glob('x86_recomp.*.cpp')
    assert 'guest_diag' not in source.read_text()
    config.write_text(original + 'checkpoints=[0x11001]\n')
    run(*compile_args, expected=1)
    config.write_text(original + 'checkpoints=[0x11000]\nicall_feedback=true\n[functions]\n"0x11000"="Boot"\n')
    saved = config.read_bytes()
    run(*compile_args)
    digest = hashlib.sha1(data).hexdigest()
    harness = root / 'probe.cpp'
    harness.write_text('''#include "x86_recomp_shared.h"
extern const char kImageSha1[] = "''' + digest + '''";
namespace dispatch {
X86Func* Find(uint32_t t) { return t == 0x11000 ? sub_00011000 : nullptr; }
}
void x86_trap(X86Context&, uint32_t, const char*) { std::abort(); }
void x86_icall(X86Context&, uint8_t*, uint32_t) {}
int main() {
    uint8_t ram[512]{};
    X86Context c{};
    c.esp = 256;
    c.eax = 0x11010;
    c.ecx = 0x11013;
    c.xmm[2].u[0] = 123;
    sub_00011000(c, ram);
    c.eax = 0x11000;
    c.ecx = 0xfe000004;
    sub_00011000(c, ram);
}
''')
    run(compiler, '-std=c++20', '-I', sdk / 'runtime', harness, source, root / 'x86_func_mapping.cpp',
        '-o', root / 'probe')
    first, second = root / 'a.jsonl', root / 'b.jsonl'
    for path in (first, second):
        run(root / 'probe', env=dict(os.environ, XBER_DIAGNOSTICS=str(path)))
    rows = [json.loads(line) for line in first.read_text().splitlines()]
    assert [r['kind'] for r in rows] == ['state', 'call', 'jmp', 'state']
    assert rows[0]['state']['xmm2'].endswith('007b')
    compare = [sys.executable, '-B', sdk / 'tools/compare_diagnostics.py']
    assert json.loads(run(*compare, 'states', first, second))['checked'] == 2
    rows[0]['state']['eax'] += 1
    second.write_text(''.join(json.dumps(r)+'\n' for r in rows))
    diff = json.loads(run(*compare, 'states', first, second, expected=1))
    assert diff['registers'] == {'eax': [0x11010, 0x11011]}
    run(*compare, 'states', first, second, '--ignore', 'eax')
    with second.open('a') as out:
        for target in [0, 0x11000, 0x11001, 0x11002, 0x11018, 0x11020, 0x1103c, 0x11044, 0xfe000004]:
            print(json.dumps(dict(rows[1], target=target)), file=out)
        print(json.dumps(dict(rows[1], site=0x11002)), file=out)
    log = root / 'trap.log'
    log.write_text('guest trap at 00011002: unimplemented: synthetic\n')
    tool = [sys.executable, '-B', sdk / 'tools/diagnose.py', image, '--config', config,
            '--recompiler', recompiler, '--log', log, '--events', first, first, second]
    report = json.loads(run(*tool, '--json'))
    assert report['traps'][0]['address'] == 0x11002
    assert 'Boot' in run(*tool)
    valid = [r for r in report['feedback'] if r['status'] == 'candidate']
    assert [(r['target'], r['count']) for r in valid] == [(0x11010, 2), (0x11013, 2)]
    assert {r['status'] for r in report['feedback']} >= {
        'possible-padding', 'interior', 'function', 'data-or-operand', 'outside', 'runtime-thunk-range', 'source-mismatch'}
    assert saved == config.read_bytes()
    suggestions = '\n'.join(report['suggestions'])
    assert tomllib.loads(suggestions)['switch'][0]['targets'] == [0x11013]
    (root / 'config/review.toml').write_text(suggestions)
    config.write_text('includes=["review.toml"]\n' + saved.decode())
    run(*compile_args)
    assert 'sub_00011010' in source.read_text()
    second.write_text(json.dumps(dict(rows[1], sha1='0'*40)))
    run(*tool, expected=2)
    second.write_text('{')
    run(*tool, expected=2)
    header = struct.pack('<2sI4xIIiiHHI20x', b'BM', 58, 54, 40, 1, -1, 1, 32, 0)
    first.write_bytes(header + bytes(4))
    second.write_bytes(header + bytes([0, 0, 0, 255]))
    run(*compare, 'images', first, second)
    second.write_bytes(header + bytes([1, 0, 0, 255]))
    assert json.loads(run(*compare, 'images', first, second, expected=1))['differences'][0]['changed_pixels'] == 1

    # Hook validation, checkpoints and SEH must agree on the same body.
    config.write_text(original + 'checkpoints=[0x11007]\n[[hook]]\nat=0x11000\ncall="ProbeSEH"\n')
    for offset in (0, 4):
        data[4096:4104] = bytes.fromhex('64 89 25 00 00 00 00 c3')
        data[4099] = offset
        image.write_bytes(data)
        run(*compile_args)
        emitted = source.read_text()
        assert 'ProbeSEH' in emitted and 'guest_diag' in emitted
        assert ('catch (const X86Resume&' in emitted) == (offset == 0)
