"""Targeted XDK 5849 symbol scanner and layout tests."""
from pathlib import Path
import json
import struct
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'sdk/linux/tools'))
import inspect_xbe
import runtime_coverage


def fnv_masked_hash(masked):
    h = 0
    for b in masked:
        h = (h * 0x100000001B3 + b + 1) & ((1 << 64) - 1)
    return h


def make_xbe(sections, libs, entry_va=0x11000):
    base = 0x10000
    hdr_size = 0x1000
    sec_table_off = 0x180
    sec_names_off = sec_table_off + len(sections) * 56
    # place library descriptors safely after names
    cursor = sec_names_off
    name_vas = []
    for name, _, _ in sections:
        name_vas.append(base + cursor)
        cursor += len(name) + 1
    cursor = (cursor + 3) & ~3
    lib_table_off = cursor
    cursor += len(libs) * 16
    assert cursor < hdr_size

    raw_cursor = hdr_size
    blob = bytearray(hdr_size)
    blob[:4] = b'XBEH'
    for i, (name, va, payload) in enumerate(sections):
        struct.pack_into('<6I', blob, sec_table_off + i * 56,
                         6, va, len(payload), raw_cursor, len(payload), name_vas[i])
        blob.extend(payload)
        raw_cursor += len(payload)
        blob[name_vas[i] - base:name_vas[i] - base + len(name) + 1] = name.encode() + b'\0'
    for i, (lname, build) in enumerate(libs):
        struct.pack_into('<8sHHHH', blob, lib_table_off + i * 16, lname.encode(), 1, 0, build, 0)
    max_va = max(va + len(p) for _, va, p in sections)
    for off, val in {
        0x104: base,
        0x108: hdr_size,
        0x10C: max(0x2000, max_va - base),
        0x11C: len(sections),
        0x120: base + sec_table_off,
        0x128: entry_va ^ 0xA8FC57AB,
        0x130: 0x10000,
        0x158: (entry_va + 4) ^ 0x5B6D40B6,
        0x160: len(libs),
        0x164: base + lib_table_off,
    }.items():
        struct.pack_into('<I', blob, off, val)
    return bytes(blob)


def test_xdk_5849(xdk, scanner, inspector, scratch):
    req, opt = inspect_xbe.layout_fields(ROOT / 'sdk/linux/runtime/xdk/layout.h')
    expected_builds = {'5849'}
    for b in sorted(expected_builds):
        d = xdk / b
        lt = tomllib.loads((d / 'layout.toml').read_text(encoding='utf-8'))
        lf = set(lt.get('layout', {}).keys())
        miss = req - lf
        assert miss == set(), f'{b}: {miss}'
        st = tomllib.loads((d / 'signatures.toml').read_text(encoding='utf-8'))
        for sec in ('symbols', 'anchors'):
            for k, v in st.get(sec, {}).items():
                if isinstance(v, dict):
                    assert 0 <= v.get('nth', 0) < v.get('count', 1), (b, k, v)
                    assert 'bytes' not in v and 'code' not in v

    # Preserve all 5 local XDK 5849 XTLIDs
    syms5849 = tomllib.loads((xdk / '5849/signatures.toml').read_text(encoding='utf-8'))['symbols']
    for name, xtlid in {
        'CDirectSoundStream_GetVoiceProperties': 0xB0081,
        'CDirectSoundStream_SetOutputBuffer': 0xB0098,
        'IDirectSoundBuffer_PlayEx': 0xB005A,
        'IDirectSoundBuffer_SetRolloffFactor': 0xB007A,
        'IDirectSoundStream_SetPitch': 0xB0099,
    }.items():
        assert syms5849[name]['xtlid'] == xtlid, (name, syms5849[name])

    # LTCG sets detected by inspect_xbe & runtime_coverage
    ltcg_files = sorted(p.name for p in (xdk / '5849').glob('ltcg_*.toml'))
    assert ltcg_files == ['ltcg_1.toml', 'ltcg_2.toml', 'ltcg_3.toml', 'ltcg_4.toml'], ltcg_files
    _, hle = runtime_coverage.inventory()
    assert any(v.get('ltcg_builds') == ['5849'] for v in hle.values())

    # The vendored build must be accepted by xbe_symbols without nearest-build fallback
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        for b in sorted(expected_builds):
            img = Path(tmp) / f'{b}.xbe'
            img.write_bytes(make_xbe([('.text', 0x11000, b'\x31\xC0\xC3')], [('D3D8', int(b))]))
            res = subprocess.run([scanner, img, xdk], text=True, capture_output=True, check=True)
            cfg = tomllib.loads(res.stdout)
            assert cfg['xbe']['xdk'] == int(b), (b, cfg['xbe'])
        # Unknown build 9999 must still fail strictly (no nearest-build fallback)
        img9999 = Path(tmp) / '9999.xbe'
        img9999.write_bytes(make_xbe([('.text', 0x11000, b'\x31\xC0\xC3')], [('D3D8', 9999)]))
        res9999 = subprocess.run([scanner, img9999, xdk], text=True, capture_output=True)
        assert res9999.returncode != 0 and 'no usable XDK' in res9999.stderr

        # inspect_xbe reports the 4 ltcg_sets for 5849
        img5849 = Path(tmp) / '5849.xbe'
        rep = json.loads(subprocess.check_output(
            [sys.executable, "-B", inspector, img5849, '--xdk', xdk, '--json'], text=True))
        assert rep['xdk_builds'][0]['ltcg_sets'] == ltcg_files


def test_follow_pointers_and_setters(root, scanner):
    # D3D section layout:
    # 0x12000: 16 bytes of unaligned/table padding, then 16 bytes of junk ending with byte 0xB8 (eats start of next fn!)
    # Actually place 0xB8 at 0x1200F so linear sweep swallows 0x12010 (push ebp; mov ebp, esp; mov eax, 0x123456; pop ebp; ret)
    # and a table pointer at 0x12000 pointing to 0x12010.
    d3d = bytearray(0x300)
    struct.pack_into('<I', d3d, 0x00, 0x12010)  # table ptr -> hidden fn
    d3d[0x0F] = 0xB8  # mov eax, imm32 swallows 0x12010..0x12013
    hidden = bytes.fromhex('55 8b ec b8 34 12 00 00 5d c3')  # len 10 (imm 0x1234 < IsAddr)
    d3d[0x10:0x10 + len(hidden)] = hidden
    # Build 30-entry render state setter table at 0x12080 pointing to aligned code at 0x12100 + i*16 (except idx 13 unused still aligned)
    for i in range(30):
        fn_off = 0x100 + i * 16
        d3d[fn_off:fn_off + 3] = b'\x31\xC0\xC3'
        struct.pack_into('<I', d3d, 0x80 + i * 4, 0x12000 + fn_off)
    img = root / 'ptr_setters.xbe'
    img.write_bytes(make_xbe([('.text', 0x11000, b'\x31\xC0\xC3'), ('D3D', 0x12000, bytes(d3d))],
                             [('D3D8', 5849)]))
    xdk = root / 'xdk'
    (xdk / '5849').mkdir(parents=True)
    (xdk / '5849/layout.toml').write_text('')
    h = fnv_masked_hash([0x55, 0x8B, 0xEC, 0xB8, 0x34, 0x12, 0x00, 0x00, 0x5D, 0xC3])
    (xdk / '5849/signatures.toml').write_text(
        f'[symbols]\nHiddenFn = {{sec="D3D", len=10, hash="{h:#x}"}}\n'
        'D3DDevice_SetRenderState_PSTextureModes = {}\n'
        'D3DDevice_SetRenderState_DoNotCullUncompressed = {}\n'
    )
    res = subprocess.run([scanner, img, xdk], text=True, capture_output=True, check=True)
    cfg = tomllib.loads(res.stdout)
    assert cfg['symbols']['HiddenFn'] == 0x12010, res.stderr + res.stdout
    assert cfg['symbols']['D3DDevice_SetRenderState_PSTextureModes'] == 0x12100
    assert cfg['symbols']['D3DDevice_SetRenderState_DoNotCullUncompressed'] == 0x12100 + 29 * 16


def test_same_convention_and_ltcg_and_other_builds(root, scanner):
    # DSOUND fn at 0x12000: mov eax, 0x1111; mov ecx, 0x2222; mov edx, 0x3333; ret 4 (wrong ret vs ref ret=0)
    dsound_fn = bytes.fromhex('b8 11 11 00 00 b9 22 22 00 00 ba 33 33 00 00 c2 04 00')
    # D3D fn at 0x13000: mov eax, 0x4444; ret (found by LTCG set + data recipe)
    d3d_fn = bytes.fromhex('b8 00 31 01 00 c3')
    # D3D data at 0x13100
    d3d = bytearray(0x110)
    d3d[0:len(d3d_fn)] = d3d_fn
    # Other-build shared fn in DSOUND at 0x12040: mov eax, 0x5555; pop? no: mov eax, 0x5555; ret
    shared_fn = bytes.fromhex('b8 55 55 00 00 c3')
    ds = bytearray(0x60)
    ds[0:len(dsound_fn)] = dsound_fn
    ds[0x40:0x40 + len(shared_fn)] = shared_fn
    img = root / 'conv_ltcg.xbe'
    img.write_bytes(make_xbe(
        [('.text', 0x11000, b'\x31\xC0\xC3'), ('DSOUND', 0x12000, bytes(ds)), ('D3D', 0x13000, bytes(d3d))],
        [('D3D8LTCG', 5849), ('DSOUND', 5849)]))
    xdk = root / 'xdk'
    (xdk / '5849').mkdir(parents=True)
    (xdk / '5849/layout.toml').write_text('')
    (xdk / '5849/signatures.toml').write_text(
        '[symbols]\n'
        'WrongConv = {sec="DSOUND", k=[0x1111, 0x2222, 0x3333], ret=0, regs=[]}\n'
        'LtcgTarget = {}\n'
        'OtherShared = {}\n'
        '[data]\n'
        'LtcgData = {}\n'
    )
    h_d3d = fnv_masked_hash([0xB8, 0x100, 0x100, 0x100, 0x100, 0xC3])
    (xdk / '5849/ltcg_1.toml').write_text(
        f'[symbols]\nLtcgTarget = {{sec="D3D", len=6, hash="{h_d3d:#x}", abi=["eax"]}}\n'
        '[data]\nLtcgData = {in="LtcgTarget", insn=0, op="imm"}\n'
    )
    h_sh = fnv_masked_hash([0xB8, 0x55, 0x55, 0x00, 0x00, 0xC3])
    (xdk / '4831').mkdir()
    (xdk / '4831/layout.toml').write_text('')
    (xdk / '4831/signatures.toml').write_text(
        f'[symbols]\nOtherShared = {{sec="DSOUND", len=6, hash="{h_sh:#x}"}}\n'
    )
    res = subprocess.run([scanner, img, xdk], text=True, capture_output=True, check=True)
    cfg = tomllib.loads(res.stdout)
    assert cfg['symbols']['WrongConv'] == 0 and 'not taken' in res.stderr, res.stderr
    assert cfg['symbols']['LtcgTarget'] == 0x13000, res.stderr
    assert cfg['abi']['LtcgTarget'] == ['eax'], cfg
    assert cfg['data']['LtcgData'] == 0x13100, cfg
    assert cfg['symbols']['OtherShared'] == 0x12040, res.stderr


def test_calls_title_and_3level_sign(root, scanner):
    # Library fn calls a .text target (which differs in scan image) -> CallsTitle must skip it!
    text_a = bytes.fromhex('b8 01 00 00 00 c3')
    text_b = bytes.fromhex('b8 02 00 00 00 c3')
    # D3D fn at 0x12000: call 0x11000 (rel = -0x1005); ret -> len = 6 > kJumpLen (5)
    d3d = bytearray(0x20)
    d3d[0:6] = bytes.fromhex('e8 fb ef ff ff c3')
    # Lookalikes at 0x12010 and 0x12020? Test depth-3 signing directly with two chains differing only at leaf depth 3:
    # root1(0x13000) -> l1a(0x13010) -> l2a(0x13020) -> l3a(0x13030)
    # root2(0x13040) -> l1b(0x13050) -> l2b(0x13060) -> l3b(0x13070)
    def rel_call(src, dst):
        return b'\xe8' + struct.pack('<i', dst - (src + 5)) + b'\xc3'

    sec = bytearray(0x90)
    sec[0x00:0x06] = rel_call(0x13000, 0x13010)
    sec[0x10:0x16] = rel_call(0x13010, 0x13020)
    sec[0x20:0x26] = rel_call(0x13020, 0x13030)
    sec[0x30:0x36] = bytes.fromhex('b8 aa 00 00 00 c3')
    sec[0x40:0x46] = rel_call(0x13040, 0x13050)
    sec[0x50:0x56] = rel_call(0x13050, 0x13060)
    sec[0x60:0x66] = rel_call(0x13060, 0x13070)
    sec[0x70:0x76] = bytes.fromhex('b8 bb 00 00 00 c3')

    img_sign = root / 'sign.xbe'
    img_sign.write_bytes(make_xbe(
        [('.text', 0x11000, text_a), ('D3D', 0x12000, bytes(d3d)), ('DSOUND', 0x13000, bytes(sec))],
        [('D3D8', 5849)]))
    img_scan = root / 'scan.xbe'
    img_scan.write_bytes(make_xbe(
        [('.text', 0x11000, text_b), ('D3D', 0x12000, bytes(d3d)), ('DSOUND', 0x13000, bytes(sec))],
        [('D3D8', 5849)]))
    cfg_dir = root / 'sign_cfg'
    cfg_dir.mkdir()
    sign_cfg = cfg_dir / 'game.toml'
    sign_cfg.write_text(
        f'[xbe]\npath = "{img_sign.name}"\ncode_sections = [".text", "D3D", "DSOUND"]\n'
        '[symbols]\n'
        'LibCallTitle = 0x12000\n'
        'DeepRoot = 0x13000\n'
        '[functions]\n'
        '0x13010 = "l1a"\n0x13020 = "l2a"\n0x13030 = "l3a"\n'
        '0x13040 = "root2"\n0x13050 = "l1b"\n0x13060 = "l2b"\n0x13070 = "l3b"\n'
        '[abi]\nLibCallTitle = ["ecx"]\n'
    )
    # Place copy of sign.xbe where LoadConfig resolves root / cfg.xbe
    (root / img_sign.name).write_bytes(img_sign.read_bytes())
    xdk = root / 'xdk'
    (xdk / '5849').mkdir(parents=True)
    (xdk / '5849/layout.toml').write_text('')
    subprocess.run([scanner, '--sign', sign_cfg, '--out', xdk / '5849/signatures.toml'], check=True)
    signed = tomllib.loads((xdk / '5849/signatures.toml').read_text(encoding='utf-8'))
    assert signed['symbols']['LibCallTitle']['abi'] == ['ecx']
    assert signed['symbols']['DeepRoot']['deep'] is True
    assert signed['symbols']['DeepRoot'].get('count', 1) == 1, signed['symbols']['DeepRoot']
    res = subprocess.run([scanner, img_scan, xdk], text=True, capture_output=True, check=True)
    scanned = tomllib.loads(res.stdout)
    assert scanned['symbols']['LibCallTitle'] == 0x12000, res.stderr
    assert scanned['abi']['LibCallTitle'] == ['ecx'], scanned
    assert scanned['symbols']['DeepRoot'] == 0x13000, res.stderr


def main():
    scanner, inspector, xdk, scratch = sys.argv[1:]
    test_xdk_5849(Path(xdk), scanner, inspector, scratch)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        t = Path(tmp)
        (t / 'a').mkdir()
        (t / 'b').mkdir()
        (t / 'c').mkdir()
        test_follow_pointers_and_setters(t / 'a', scanner)
        test_same_convention_and_ltcg_and_other_builds(t / 'b', scanner)
        test_calls_title_and_3level_sign(t / 'c', scanner)
    print('xdk_symbols OK')


if __name__ == '__main__':
    main()
