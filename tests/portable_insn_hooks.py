#!/usr/bin/env python3
"""Verify the portable instruction hook bridge end-to-end against static codegen."""

import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def run(cmd, **kwargs):
    return subprocess.run(cmd, check=True, text=True, **kwargs)


def sha256_tree(root):
    h = hashlib.sha256()
    for p in sorted(root.rglob('*')):
        if p.is_file():
            h.update(p.relative_to(root).as_posix().encode())
            h.update(b'\0')
            h.update(p.read_bytes())
            h.update(b'\0')
    return h.hexdigest()


def build_xbe(code):
    base = 0x10000
    entry = base + 0x1000
    sec_size = len(code)
    data = bytearray(0x1000 + sec_size)
    data[:4] = b'XBEH'
    for offset, value in {
        0x104: base, 0x108: 0x1000, 0x10C: 0x2000, 0x11C: 1,
        0x120: base + 0x180, 0x128: entry ^ 0xA8FC57AB,
        0x130: 0x10000, 0x158: (entry + 0xF0) ^ 0x5B6D40B6,
        0x160: 1, 0x164: base + 0x1D0,
    }.items():
        struct.pack_into('<I', data, offset, value)
    struct.pack_into('<6I', data, 0x180, 6, entry, sec_size, 0x1000, sec_size, base + 0x1C0)
    data[0x1C0:0x1C6] = b'.text\0'
    struct.pack_into('<8sHHHH', data, 0x1D0, b'XAPILIB', 1, 0, 5849, 0)
    data[0x1000:0x1000 + sec_size] = code
    return bytes(data)


def build_synthetic_hook_xbe(path):
    # Layout in .text starting at 0x11000:
    #   0x11000: B8 0A 00 00 00     mov eax, 10         ; VoidBump #1 (before)
    #   0x11005: 83 C0 01           add eax, 1          ; VoidBump #2 (after)
    #   0x11008: BB 00 00 00 00     mov ebx, 0          ; VoidCallGuest (before -> calls sub_00011040)
    #   0x1100D: 85 C9              test ecx, ecx       ; BoolGate (before: on_true=0x11015, on_false=0x11010)
    #   0x1100F: 90                 nop
    #   0x11010: BA 11 11 00 00     mov edx, 0x1111     ; false path
    #   0x11015: 90                 nop                 ; true path
    #   0x11016: 83 F9 01           cmp ecx, 1          ; BoolRet (before: on_true="ret")
    #   0x11019: BA 33 33 00 00     mov edx, 0x3333     ; reached only when BoolRet returns false
    #   0x1101E: C3                 ret
    #
    #   0x11040: B9 02 00 00 00     mov ecx, 2          ; helper called from VoidCallGuest (VoidReentrant inside)
    #   0x11045: BE AA 55 00 00     mov esi, 0x55AA
    #   0x1104A: C3                 ret
    text = bytearray(b'\xCC' * 0x100)
    main_code = bytes([
        0xB8, 0x0A, 0x00, 0x00, 0x00,  # 0x11000
        0x83, 0xC0, 0x01,              # 0x11005
        0xBB, 0x00, 0x00, 0x00, 0x00,  # 0x11008
        0x85, 0xC9,                    # 0x1100D
        0x90,                          # 0x1100F
        0xBA, 0x11, 0x11, 0x00, 0x00,  # 0x11010
        0x90,                          # 0x11015
        0x83, 0xF9, 0x01,              # 0x11016
        0xBA, 0x33, 0x33, 0x00, 0x00,  # 0x11019
        0xC3,                          # 0x1101E
    ])
    helper_code = bytes([
        0xB9, 0x02, 0x00, 0x00, 0x00,  # 0x11040
        0xBE, 0xAA, 0x55, 0x00, 0x00,  # 0x11045
        0xC3,                          # 0x1104A
    ])
    text[0:len(main_code)] = main_code
    text[0x40:0x40 + len(helper_code)] = helper_code
    text[0xF0:0xF4] = b'\x00\x00\x00\x00'
    path.write_bytes(build_xbe(bytes(text)))


def write_configs(cfg_dir, extra_hook=False):
    cfg_dir.mkdir(parents=True, exist_ok=True)
    game_toml = """includes = ["hooks.toml"]

[xbe]
path = "assets/default.xbe"
out = "generated"
partitions = 1
code_sections = [".text"]
gap_fill = false
pointer_seeds = false

[[function]]
at = 0x11040
"""
    hooks_toml = """[[hook]]
at = 0x11000
call = "VoidBump"

[[hook]]
at = 0x11005
call = "VoidBump"
after = true

[[hook]]
at = 0x11008
call = "VoidCallGuest"

[[hook]]
at = 0x11045
call = "VoidReentrant"

[[hook]]
at = 0x1100D
call = "BoolGate"
on_true = 0x11015
on_false = 0x11010

[[hook]]
at = 0x11016
call = "BoolRet"
on_true = "ret"
"""
    if extra_hook:
        hooks_toml += """
[[hook]]
at = 0x1100F
call = "VoidExtra"
"""
    (cfg_dir / 'game.toml').write_text(game_toml)
    (cfg_dir / 'hooks.toml').write_text(hooks_toml)


HOST_CPP = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <string>
#include <vector>

#include "app/portable_guest_abi.h"
#include "cpu/x86_ops.h"
#include "insn_hooks.inc"

extern "C" void sub_00011000(X86Context& __restrict ctx, uint8_t* base);
extern "C" void sub_00011040(X86Context& __restrict ctx, uint8_t* base);

#ifdef PORTABLE_HOST
std::function<void()> ResolveGuestFunctions(void* module);
const PortableGuestServices& GuestHostServices();
#endif

static uint32_t g_bump_calls = 0;
static uint32_t g_reentrant_calls = 0;
static bool g_gate_ret = false;
static bool g_ret_hook_ret = false;
static std::string g_trace;

void x86_icall(X86Context&, uint8_t*, uint32_t) { std::abort(); }
void x86_resume(X86Context&, uint8_t*, const X86Resume&) { std::abort(); }
void x86_kernel(X86Context&, uint8_t*, uint32_t) { std::abort(); }
[[noreturn]] void x86_trap(X86Context&, uint32_t va, const char* what) {
    std::fprintf(stderr, "trap at %08X: %s\n", va, what);
    std::abort();
}
void x86_priv(X86Context&, uint32_t, const char*) { std::abort(); }
void x86_debug_service(X86Context&) {}
uint32_t x86_trace(X86Context&, uint32_t, uint32_t) { return 0; }
uint64_t x86_rdtsc() { return 0; }
void x86_cpuid(X86Context&) {}
namespace apu {
uint32_t SampleTime() { return 0; }
uint32_t ReadMmio8(uint8_t*, uint32_t) { return 0; }
uint32_t ReadMmio16(uint8_t*, uint32_t) { return 0; }
uint32_t ReadMmio32(uint8_t*, uint32_t) { return 0; }
}

void VoidBump(X86Context& ctx, uint8_t* base) {
    ++g_bump_calls;
    ctx.eax += 5;
    uint32_t v = 0;
    std::memcpy(&v, base + 0x13000, 4);
    v += 10 + g_bump_calls;
    std::memcpy(base + 0x13000, &v, 4);
    g_trace += (g_bump_calls == 1 ? "B1;" : "B2;");
}

void VoidReentrant(X86Context& ctx, uint8_t* base) {
    ++g_reentrant_calls;
    ctx.edi = 0xCAFEBABEu;
    uint32_t v = 0x12345678u;
    std::memcpy(base + 0x13004, &v, 4);
    g_trace += "R;";
}

void VoidCallGuest(X86Context& ctx, uint8_t* base) {
    g_trace += "C>{";
    const uint32_t saved_esp = ctx.esp;
    X86_PUSH32(0xDEADBEEFu);
    sub_00011040(ctx, base);
    ctx.esp = saved_esp;
    g_trace += "};";
}

bool BoolGate(X86Context& ctx, uint8_t*) {
    ctx.ebx = g_gate_ret ? 0x9999u : 0x8888u;
    g_trace += g_gate_ret ? "GT;" : "GF;";
    return g_gate_ret;
}

bool BoolRet(X86Context& ctx, uint8_t*) {
    g_trace += g_ret_hook_ret ? "RT;" : "RF;";
    return g_ret_hook_ret;
}

static std::string RunScenario(std::vector<uint8_t>& mem, bool gate, bool ret_early) {
    std::memset(mem.data(), 0, mem.size());
    g_bump_calls = 0;
    g_reentrant_calls = 0;
    g_gate_ret = gate;
    g_ret_hook_ret = ret_early;
    g_trace.clear();

    uint8_t* base = mem.data();
    X86Context ctx{};
    ctx.esp = 0x14000;
    X86_PUSH32(0xFEEDFACEu);
    sub_00011000(ctx, base);

    uint32_t m0 = 0, m4 = 0;
    std::memcpy(&m0, mem.data() + 0x13000, 4);
    std::memcpy(&m4, mem.data() + 0x13004, 4);
    char out[512];
    std::snprintf(out, sizeof(out),
                  "eax=%u ebx=%X ecx=%u edx=%X esi=%X edi=%X esp=%X m0=%u m4=%X bumps=%u reen=%u trace=%s",
                  ctx.eax, ctx.ebx, ctx.ecx, ctx.edx, ctx.esi, ctx.edi, ctx.esp, m0, m4,
                  g_bump_calls, g_reentrant_calls, g_trace.c_str());
    return out;
}

int main(int argc, char** argv) {
#ifdef PORTABLE_HOST
    assert(argc == 2 || argc == 5);
    void* mod = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!mod) {
        std::fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }
    auto* bind = reinterpret_cast<PortableGuestBind*>(dlsym(mod, "XbeBindGuest"));
    assert(bind);
    PortableGuestImage img{};
    const auto& good = GuestHostServices();

    if (argc == 5) {
        auto stale = good;
        stale.insn_hook_hash = std::strtoull(argv[2], nullptr, 0);
        stale.insn_void_hook_count = uint32_t(std::strtoul(argv[3], nullptr, 0));
        stale.insn_bool_hook_count = uint32_t(std::strtoul(argv[4], nullptr, 0));
        assert(!bind(kPortableGuestAbi, &stale, &img));
        return 0;
    }

    // Negative binding checks before guest execution.
    assert(!bind(3, &good, &img));
    auto bad = good;
    bad.insn_hook_hash ^= 0xFFu;
    assert(!bind(kPortableGuestAbi, &bad, &img));
    bad = good;
    bad.insn_void_hook_count -= 1;
    assert(!bind(kPortableGuestAbi, &bad, &img));
    bad = good;
    bad.insn_bool_hook_count -= 1;
    assert(!bind(kPortableGuestAbi, &bad, &img));
    std::vector<X86InsnHookVoid> broken_void(good.insn_void_hooks, good.insn_void_hooks + good.insn_void_hook_count);
    broken_void[0] = nullptr;
    bad = good;
    bad.insn_void_hooks = broken_void.data();
    assert(!bind(kPortableGuestAbi, &bad, &img));
    std::vector<X86InsnHookBool> broken_bool(good.insn_bool_hooks, good.insn_bool_hooks + good.insn_bool_hook_count);
    broken_bool[0] = nullptr;
    bad = good;
    bad.insn_bool_hooks = broken_bool.data();
    assert(!bind(kPortableGuestAbi, &bad, &img));

    assert(bind(kPortableGuestAbi, &good, &img));
    auto publish = ResolveGuestFunctions(mod);
    assert(publish);
    publish();
#else
    (void)argc;
    (void)argv;
#endif
    std::vector<uint8_t> mem(0x20000, 0);
    std::printf("F_F %s\n", RunScenario(mem, false, false).c_str());
    std::printf("T_T %s\n", RunScenario(mem, true, true).c_str());
    std::printf("T_F %s\n", RunScenario(mem, true, false).c_str());
    return 0;
}
"""


def main():
    recomp, cxx, lld, sdk_dir, scratch = map(Path, sys.argv[1:6])
    with tempfile.TemporaryDirectory(dir=scratch) as td:
        root = Path(td)
        xbe = root / 'default.xbe'
        cfg_dir = root / 'config'
        gen = root / 'gen'
        meta = root / 'meta'
        build = root / 'build'
        userdata = root / 'userdata'
        (userdata / 'hdd').mkdir(parents=True)
        save_file = userdata / 'hdd' / 'save.bin'
        save_file.write_bytes(b'KEEP_MY_SAVE_DATA')

        build_synthetic_hook_xbe(xbe)
        write_configs(cfg_dir, extra_hook=False)

        # 1. Generate metadata & recompile guest code.
        run([str(recomp), str(cfg_dir / 'game.toml'), '--xdk', str(sdk_dir.parent / 'xdk'),
             '--image-symbols-only', str(meta)])
        run([str(recomp), str(cfg_dir / 'game.toml'), str(xbe), str(gen),
             '--xdk', str(sdk_dir.parent / 'xdk')])

        inc = (meta / 'insn_hooks.inc').read_text()
        assert 'XBE_INSN_HOOK_VOID(VoidBump)' in inc
        assert 'XBE_INSN_HOOK_VOID(VoidCallGuest)' in inc
        assert 'XBE_INSN_HOOK_VOID(VoidReentrant)' in inc
        assert 'XBE_INSN_HOOK_BOOL(BoolGate)' in inc
        assert 'XBE_INSN_HOOK_BOOL(BoolRet)' in inc
        assert 'XBE_INSN_HOOK_HASH' in inc

        build.mkdir()
        host_src = root / 'host.cpp'
        host_src.write_text(HOST_CPP)

        # 2. Build & run static binary.
        static_exe = build / 'static_host'
        run([str(cxx), '-std=c++20', '-O2', '-fexceptions', '-fno-strict-aliasing',
             '-I', str(sdk_dir / 'runtime'), '-I', str(meta), '-I', str(gen),
             str(host_src), str(gen / 'x86_func_mapping.cpp'), str(gen / 'x86_recomp.0.cpp'),
             '-o', str(static_exe)])
        static_out = run([str(static_exe)], capture_output=True).stdout.strip()

        # 3. Compile portable guest.so with portable_guest_module.cc and insn_hooks.inc.
        guest_so = build / 'guest.so'
        guest_objs = []
        for src in [gen / 'x86_func_mapping.cpp', gen / 'x86_recomp.0.cpp',
                    sdk_dir / 'runtime' / 'app' / 'portable_guest_module.cc']:
            obj = build / (src.stem + '.guest.o')
            run([str(cxx), '--target=x86_64-linux-gnu', '-std=c++20', '-O2', '-fPIC',
                 '-fexceptions', '-fno-strict-aliasing', '-nostdinc', '-nostdinc++', '-w',
                 '-I', str(sdk_dir / 'runtime'), '-I', str(meta), '-I', str(gen),
                 '-isystem', str(sdk_dir.parent / 'runtime' / 'cpu' / 'freestanding'),
                 '-c', str(src), '-o', str(obj)])
            guest_objs.append(str(obj))
        run([str(lld), '-shared', '--eh-frame-hdr', '-z', 'now', '-o', str(guest_so), *guest_objs])

        # 4. Generate portable host bridge with GuestBridge.cmake (Linux) and check Windows output too.
        host_obj = build / 'host.o'
        run([str(cxx), '-std=c++20', '-O2', '-DPORTABLE_HOST=1', '-fexceptions', '-fno-strict-aliasing',
             '-I', str(sdk_dir / 'runtime'), '-I', str(meta), '-I', str(gen),
             '-c', str(host_src), '-o', str(host_obj)])
        obj_list = build / 'objects.txt'
        obj_list.write_text(str(host_obj) + '\n')
        bridge_cpp = build / 'bridge_linux.cpp'
        run(['cmake', '-DNM=nm', f'-DOBJECT_LIST={obj_list}', f'-DOUTPUT={bridge_cpp}',
             '-P', str(sdk_dir / 'cmake' / 'GuestBridge.cmake')])

        win_bridge_cpp = build / 'bridge_win.cpp'
        win_support = build / 'win_support'
        run(['cmake', '-DNM=nm', f'-DOBJECT_LIST={obj_list}', f'-DOUTPUT={win_bridge_cpp}',
             '-DWINDOWS_GUEST=ON', f'-DSUPPORT={win_support}',
             '-P', str(sdk_dir / 'cmake' / 'GuestBridge.cmake')])
        win_text = win_bridge_cpp.read_text()
        assert 'insn_void_hooks' in win_text and 'insn_bool_hooks' in win_text and 'XBE_INSN_HOOK_HASH' in win_text

        portable_exe = build / 'portable_host'
        run([str(cxx), '-std=c++20', '-O2', '-rdynamic', '-fexceptions', '-fno-strict-aliasing',
             '-I', str(sdk_dir / 'runtime'), '-I', str(meta),
             str(host_obj), str(bridge_cpp), '-ldl', '-o', str(portable_exe)])
        portable_out = run([str(portable_exe), str(guest_so)], capture_output=True).stdout.strip()

        # 5. Assert exact static == portable equivalence and expected semantics.
        assert static_out == portable_out, f'Mismatch:\nSTATIC:\n{static_out}\nPORTABLE:\n{portable_out}'
        assert 'F_F eax=16 ebx=8888 ecx=2 edx=3333 esi=55AA edi=CAFEBABE esp=14000 m0=23 m4=12345678 bumps=2 reen=1 trace=B1;B2;C>{R;};GF;RF;' in static_out, static_out
        assert 'T_T eax=16 ebx=9999 ecx=2 edx=0 esi=55AA edi=CAFEBABE esp=14000 m0=23 m4=12345678 bumps=2 reen=1 trace=B1;B2;C>{R;};GT;RT;' in static_out, static_out
        assert 'T_F eax=16 ebx=9999 ecx=2 edx=3333 esi=55AA edi=CAFEBABE esp=14000 m0=23 m4=12345678 bumps=2 reen=1 trace=B1;B2;C>{R;};GT;RF;' in static_out, static_out

        # 6. Verify included TOML hook change invalidates cache inputs and preserves userdata.
        before_hash = sha256_tree(cfg_dir)
        before_inc = inc
        write_configs(cfg_dir, extra_hook=True)
        run([str(recomp), str(cfg_dir / 'game.toml'), '--xdk', str(sdk_dir.parent / 'xdk'),
             '--image-symbols-only', str(meta)])
        after_inc = (meta / 'insn_hooks.inc').read_text()
        after_hash = sha256_tree(cfg_dir)
        assert after_hash != before_hash
        assert after_inc != before_inc and 'XBE_INSN_HOOK_VOID(VoidExtra)' in after_inc
        assert save_file.read_bytes() == b'KEEP_MY_SAVE_DATA'

        # 7. Verify mismatched guest.so (old hooks) is rejected when bound against updated host hooks.
        new_hash_line = next(line for line in after_inc.splitlines() if 'XBE_INSN_HOOK_HASH 0x' in line)
        old_hash_line = next(line for line in before_inc.splitlines() if 'XBE_INSN_HOOK_HASH 0x' in line)
        assert new_hash_line != old_hash_line
        new_hash_val = new_hash_line.split()[-1].removesuffix('ULL')
        run([str(portable_exe), str(guest_so), new_hash_val, '4', '2'])

        print('PASS: portable_insn_hooks (static==portable, void/bool, reentrancy, bad bind rejection, cache invalidation, win bridge)')


if __name__ == '__main__':
    main()
