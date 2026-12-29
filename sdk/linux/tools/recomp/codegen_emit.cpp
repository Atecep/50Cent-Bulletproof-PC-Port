#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "codegen.h"

namespace fs = std::filesystem;

static std::string F(const char* f, ...) __attribute__((format(printf, 1, 2)));
static std::string F(const char* f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return buf;
}

// rewriting identical files would force a full rebuild of the generated code
static void WriteIfChanged(const fs::path& p, const std::string& text) {
    std::ifstream in(p, std::ios::binary);
    if (in) {
        std::string old((std::istreambuf_iterator<char>(in)), {});
        if (old == text) return;
    }
    std::ofstream out(p, std::ios::binary);
    out << text;
    out.close();
    if (!out) throw std::runtime_error("cannot write generated file " + p.string());
}

std::string CodeGen::EmitFunction(uint32_t entry, const std::vector<uint32_t>& body) {
    entry_ = entry;
    pending_.valid = false;
    bool seh = false;
    body_set_.clear();
    body_set_.insert(body.begin(), body.end());
    labels_.clear();
    // branch targets need labels, collect them before emitting so the peephole never spans one
    std::set<uint32_t> targets;
    for (uint32_t va : body) {
        const Insn* in = an_.InsnAt(va);
        if (!in) continue;
        if (in->flow == Flow::Jcc || in->flow == Flow::Jmp) targets.insert(in->target);
        if (in->flow == Flow::JmpIndirect) {
            auto jt = an_.jump_tables.find(va);
            if (jt != an_.jump_tables.end()) for (uint32_t t : jt->second.targets) if (t) targets.insert(t);
        }
    }
    for (size_t i = 0; i < body.size(); i++) {
        const Insn* in = an_.InsnAt(body[i]);
        if (!in) continue;
        uint32_t next = body[i] + in->len;
        bool falls = in->flow == Flow::Normal || in->flow == Flow::Call || in->flow == Flow::CallIndirect || in->flow == Flow::Jcc;
        if (falls && (i + 1 >= body.size() || body[i + 1] != next)) targets.insert(next);
    }
    if (!an_.cfg.hooks.empty()) {
        ret_bytes_ = RetBytes(body);
        for (uint32_t va : body)
            for (auto [it, e] = an_.cfg.hooks.equal_range(va); it != e; ++it)
                for (auto* x : {&it->second.on_true, &it->second.on_false})
                    if (x->set && !x->ret) targets.insert(x->to);
    }
    body_.clear();
    if (body.empty()) Line(F("\tx86_trap(ctx, 0x%X, \"function was not decoded\");", entry));
    for (size_t i = 0; i < body.size(); i++) {
        uint32_t va = body[i];
        if ((targets.count(va) && va != entry) || (va == entry && body.front() != entry)) {
            Line(F("loc_%08X:", va));
            pending_.valid = false;
        }
        if (an_.cfg.checkpoints.count(va))
            Line(F("\tX86_SAVE_FLAGS(); guest_diag::Checkpoint(ctx, 0x%Xu);", va));
        if (!an_.cfg.hooks.empty()) EmitHooks(va, false);
        const Insn* info = an_.InsnAt(va);
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!info || info->flow == Flow::Invalid || !an_.Decode(va, in, ops)) {
            Line(F("\tx86_trap(ctx, 0x%X, \"undecodable instruction\");", va));
            pending_.valid = false;
            continue;
        }
        // A write to fs:[0] installs an SEH frame. Reuse this decode to
        // identify functions which may resume a CRT catch continuation.
        if (in.mnemonic == ZYDIS_MNEMONIC_MOV && ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            ops[0].mem.segment == ZYDIS_REGISTER_FS && ops[0].mem.base == ZYDIS_REGISTER_NONE &&
            ops[0].mem.index == ZYDIS_REGISTER_NONE && ops[0].mem.disp.value == 0)
            seh = true;
        Line("\t// " + F("%08X ", va) + Text(va, in, ops));
        uint32_t next_body = i + 1 < body.size() ? body[i + 1] : 0;
        EmitInsn(va, in, ops, next_body);
        if (!an_.cfg.hooks.empty()) EmitHooks(va, true);
        bool falls = info->flow == Flow::Normal || info->flow == Flow::Call || info->flow == Flow::CallIndirect ||
                     info->flow == Flow::Jcc;
        uint32_t next = va + info->len;
        if (falls && next_body != next) {
            if (an_.InsnAt(next) || an_.functions.count(next))
                Line("\t" + Target(next));
            else
                Line(F("\tx86_trap(ctx, 0x%X, \"fell off decoded code\");", next));
        }
    }
    std::string out;
    out += F("X86_FUNC(__imp__%s) {\n", FuncName(entry).c_str());
    if (seh) out += "\tconst uint32_t x86_frame = ctx.esp;\n\ttry {\n";
    out += "\tX86_LOAD_FLAGS();\n\tuint32_t ca = 0, cb = 0;\n\t(void)ca; (void)cb;\n";
    // code below the entry (a shared tail reached by a jump) is emitted first, so enter by label
    bool entry_first = !body.empty() && body.front() == entry;
    if (!entry_first) out += F("\tgoto loc_%08X;\n", entry);
    if (labels_.count(entry) && entry_first) out += F("loc_%08X:;\n", entry);
    out += body_;
    if (seh) out += "\t} catch (const X86Resume& r) {\n\t\tif (r.esp >= x86_frame) throw;\n\t\tx86_resume(ctx, base, r);\n\t}\n";
    out += "}\n";
    out += F("#ifndef XBE_GUEST_HOOK_%s\n", FuncName(entry).c_str());
    if (an_.cfg.trace.count(entry))
        out += F("X86_TRACED_FUNC(%s, __imp__%s, 0x%XU)\n\n", FuncName(entry).c_str(), FuncName(entry).c_str(), entry);
    else  // weak, so a host function of the same name replaces it
        out += F("X86_WEAK_FUNC(%s, __imp__%s)\n\n", FuncName(entry).c_str(), FuncName(entry).c_str());
    out += "#endif\n";
    return out;
}

int CodeGen::RetBytes(const std::vector<uint32_t>& body) const {
    int n = -1;
    for (uint32_t va : body) {
        const Insn* i = an_.InsnAt(va);
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!i || i->flow != Flow::Ret) continue;
        if (!an_.Decode(va, in, ops)) return -1;
        int k = in.operand_count_visible && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? int(ops[0].imm.value.u) : 0;
        if (n >= 0 && n != k) return -1;
        n = k;
    }
    return n;
}

bool CodeGen::ReadsFlags(uint32_t va, bool ret_reads) const {
    constexpr uint32_t kFlags = ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_OF | ZYDIS_CPUFLAG_PF;
    std::vector<std::pair<uint32_t, uint32_t>> todo{{va, kFlags}};  // where, and the flags not set yet
    std::set<std::pair<uint32_t, uint32_t>> seen;
    while (!todo.empty()) {
        auto [at, left] = todo.back();
        todo.pop_back();
        const Insn* i = an_.InsnAt(at);
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!i || !seen.insert({at, left}).second || !an_.Decode(at, in, ops)) continue;
        if (i->flow == Flow::Ret && ret_reads) return true;
        if (const ZydisAccessedFlags* f = in.cpu_flags) {
            if (f->tested & left) return true;
            left &= ~(f->modified | f->set_0 | f->set_1 | f->undefined);
            if (!left) continue;
        }
        if (i->flow == Flow::Normal || i->flow == Flow::Jcc) todo.push_back({at + i->len, left});
        if (i->flow == Flow::Jcc || i->flow == Flow::Jmp || i->flow == Flow::Call) todo.push_back({i->target, left});
        if (auto jt = an_.jump_tables.find(at); jt != an_.jump_tables.end())
            for (uint32_t t : jt->second.targets) todo.push_back({t, left});
    }
    return false;
}

// the C runtime's acos and asin test their argument in one function and branch on it in the next
void CodeGen::FindFlagResults(const std::vector<uint32_t>& funcs,
                              const std::map<uint32_t, std::vector<uint32_t>>& bodies) {
    std::vector<uint32_t> todo;
    auto add = [&](uint32_t f) {
        if (an_.functions.count(f) && flag_results_.insert(f).second) todo.push_back(f);
    };
    auto scan = [&](uint32_t f, bool result) {
        auto bit = bodies.find(f);
        if (bit == bodies.end()) return;
        for (uint32_t va : bit->second) {
            const Insn* i = an_.InsnAt(va);
            if (!i) continue;
            uint32_t next = va + i->len;
            if (i->flow == Flow::Call && ReadsFlags(next, result)) add(i->target);
            if (!result) continue;
            if (i->flow == Flow::Jmp || i->flow == Flow::Jcc) add(i->target);
            if (i->flow == Flow::Normal || i->flow == Flow::Call || i->flow == Flow::Jcc) add(next);
            if (auto jt = an_.jump_tables.find(va); jt != an_.jump_tables.end())
                for (uint32_t t : jt->second.targets) add(t);
        }
    };
    for (uint32_t f : funcs) scan(f, false);
    while (!todo.empty()) {
        uint32_t f = todo.back();
        todo.pop_back();
        scan(f, true);
    }
}

static bool IsValidIdentifier(const std::string& name) {
    if (name.empty() || std::isdigit(static_cast<unsigned char>(name[0]))) return false;
    for (char c : name)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
    return true;
}

bool CollectInstructionHooks(const Config& cfg, std::map<std::string, bool>& out, bool log_errors) {
    out.clear();
    bool ok = true;
    for (const auto& [va, h] : cfg.hooks) {
        if (!IsValidIdentifier(h.call)) {
            if (log_errors) std::fprintf(stderr, "[[hook]] %s at %08X: call is not an identifier\n", h.call.c_str(), h.at);
            ok = false;
            continue;
        }
        if (auto [it, fresh] = out.emplace(h.call, h.Returns()); !fresh && it->second != h.Returns()) {
            if (log_errors)
                std::fprintf(stderr, "[[hook]] %s at %08X: call used both with and without on_true/on_false\n",
                             h.call.c_str(), h.at);
            ok = false;
        }
    }
    return ok;
}

static uint64_t InstructionHookHash(const std::map<std::string, bool>& hooks) {
    if (hooks.empty()) return 0;
    uint64_t hash = 0xcbf29ce484222325ull;  // FNV-1a 64-bit
    auto feed = [&](char c) {
        hash ^= uint64_t(static_cast<unsigned char>(c));
        hash *= 0x100000001b3ull;
    };
    for (const auto& [name, returns_bool] : hooks) {
        for (char c : name) feed(c);
        feed(':');
        feed(returns_bool ? 'B' : 'V');
        feed('\n');
    }
    return hash;
}

bool WriteInstructionHooks(const Config& cfg, const fs::path& out) {
    std::map<std::string, bool> hooks;
    if (!CollectInstructionHooks(cfg, hooks, true)) return false;
    const uint64_t hash = InstructionHookHash(hooks);
    std::string text = "// Generated by xbe_recomp from [[hook]] entries. Do not edit.\n";
    text += "#ifndef XBE_INSN_HOOK_HASH\n";
    text += F("#define XBE_INSN_HOOK_HASH 0x%016llxULL\n", (unsigned long long)hash);
    text += "#endif\n";
    text += "#ifndef XBE_INSN_HOOK_VOID\n#define XBE_INSN_HOOK_VOID(name)\n#endif\n";
    text += "#ifndef XBE_INSN_HOOK_BOOL\n#define XBE_INSN_HOOK_BOOL(name)\n#endif\n";
    for (const auto& [name, returns_bool] : hooks)
        text += F("%s(%s)\n", returns_bool ? "XBE_INSN_HOOK_BOOL" : "XBE_INSN_HOOK_VOID", name.c_str());
    WriteIfChanged(out / "insn_hooks.inc", text);
    return true;
}

bool CodeGen::CheckHooks(const std::map<uint32_t, std::vector<uint32_t>>& bodies) const {
    bool ok = true;
    auto fail = [&](const Hook& h, uint32_t f, const char* why) {
        std::fprintf(stderr, "[[hook]] %s at %08X%s: %s\n", h.call.c_str(), h.at, f ? F(" in %s", FuncName(f).c_str()).c_str() : "",
                     why);
        ok = false;
    };
    std::set<uint32_t> placed;
    for (const auto& [f, body] : bodies) {
        std::set<uint32_t> in(body.begin(), body.end());
        for (uint32_t va : body)
            for (auto [it, e] = an_.cfg.hooks.equal_range(va); it != e; ++it) {
                const Hook& h = it->second;
                Flow flow = an_.InsnAt(va)->flow;
                placed.insert(va);
                if (h.after && flow != Flow::Normal && flow != Flow::Call && flow != Flow::CallIndirect)
                    fail(h, f, "after = true on a control transfer");
                for (auto* x : {&h.on_true, &h.on_false}) {
                    if (x->ret && RetBytes(body) < 0)
                        fail(h, f, "\"ret\" needs a function with one ret form, name an address instead");
                    if (x->set && !x->ret && !in.count(x->to)) fail(h, f, "jump target is not an instruction of the function");
                }
            }
    }
    for (auto& [va, h] : an_.cfg.hooks)
        if (!placed.count(va)) fail(h, 0, "not an instruction in a recompiled function");
    std::map<std::string, bool> kind;
    ok &= CollectInstructionHooks(an_.cfg, kind, true);
    return ok;
}

// the hook sees guest flags in ctx and may change them, so they are stored before and reloaded after
void CodeGen::EmitHooks(uint32_t va, bool after) {
    for (auto [it, e] = an_.cfg.hooks.equal_range(va); it != e; ++it) {
        const Hook& h = it->second;
        if (h.after != after) continue;
        auto leave = [&](const Hook::Exit& x) {
            if (x.ret) return F("ctx.esp += %d; return;", 4 + ret_bytes_);  // return address plus the ret n bytes
            return (x.to <= va ? std::string("X86_BARRIER(); ") : std::string()) + Target(x.to);
        };
        Line("\tX86_SAVE_FLAGS();");
        if (!h.Returns()) {
            Line(F("\t%s(ctx, base); %s", h.call.c_str(), kReloadFlags));
        } else {
            std::string s = F("\t{ bool hook = %s(ctx, base); %s", h.call.c_str(), kReloadFlags);
            if (h.on_true.set) s += " if (hook) { " + leave(h.on_true) + " }";
            if (h.on_false.set) s += (h.on_true.set ? " else { " : " if (!hook) { ") + leave(h.on_false) + " }";
            Line(s + " }");
        }
        pending_.valid = false;
    }
}

std::vector<uint32_t> WriteImageSymbols(const Config& cfg, const fs::path& out) {
    // symbols the host binds to by name; one missing from this image gets a placeholder address whose
    // recompiled body traps, so the host override still links
    std::string syms = "#pragma once\n";
    syms += F("#define IMAGE_XBE \"%s\"\n", fs::path(cfg.xbe_path).filename().string().c_str());
    std::vector<uint32_t> absent;
    for (auto& [name, va] : cfg.symbols) {
        uint32_t a = va ? va : 0xFFFF0000u + uint32_t(absent.size());
        if (!va) absent.push_back(a);
        syms += F("#define SYM_%s %08X\n#define HAS_%s %d\n", name.c_str(), a, name.c_str(), va ? 1 : 0);
    }
    for (auto& [name, va] : cfg.data) syms += F("#define SYM_%s %08X\n#define HAS_%s %d\n", name.c_str(), va, name.c_str(), va ? 1 : 0);
    for (auto& [name, v] : cfg.layout) syms += F("#define XDK_%s 0x%X\n", name.c_str(), v);
    // argument maps, one X(name, location...) row each; xdk/hle.h makes the table
    if (!cfg.abi.empty()) {
        syms += "#define IMAGE_ABI(X)";
        for (auto& [name, locs] : cfg.abi) {
            syms += " \\\n\tX(" + name;
            for (auto& l : locs) syms += ", " + l;
            syms += ")";
        }
        syms += "\n";
    }
    WriteIfChanged(out / "image_symbols.h", syms);

    return absent;
}

bool CodeGen::Run() {
    std::vector<uint32_t> funcs(an_.functions.begin(), an_.functions.end());
    std::sort(funcs.begin(), funcs.end());
    // Bodies depend on the final entry points and overrides. Keep them
    // local to this emission and release each one after its last use.
    std::map<uint32_t, std::vector<uint32_t>> bodies;
    for (auto f : funcs) bodies.emplace(f, an_.Body(f));
    if (!an_.cfg.hooks.empty() && !CheckHooks(bodies)) return false;
    FindFlagResults(funcs, bodies);

    const auto absent = WriteImageSymbols(an_.cfg, out_);
    if (!WriteInstructionHooks(an_.cfg, out_)) return false;

    // shared declarations
    std::string shared = "#pragma once\n#include \"cpu/x86_ops.h\"\n\n";
    if (an_.cfg.icall_feedback || !an_.cfg.checkpoints.empty())
        shared += "#include \"cpu/x86_diagnostics.h\"\n";
    for (uint32_t f : funcs) shared += F("X86_EXTERN_FUNC(%s);\n", FuncName(f).c_str());
    for (uint32_t f : absent) shared += F("X86_EXTERN_FUNC(%s);\n", FuncName(f).c_str());
    std::map<std::string, bool> hooks;
    for (auto& [va, h] : an_.cfg.hooks) hooks.emplace(h.call, h.Returns());
    for (auto& [name, returns] : hooks) shared += F("%s %s(X86Context& ctx, uint8_t* base);\n", returns ? "bool" : "void", name.c_str());
    WriteIfChanged(out_ / "x86_recomp_shared.h", shared);

    // partition by instruction count so the files compile in similar time
    size_t total = 0;
    std::vector<size_t> weight(funcs.size());
    auto missing = an_.cfg.checkpoints;
    for (size_t i = 0; i < funcs.size(); i++) {
        const auto& body = bodies.at(funcs[i]);
        if (!missing.empty())
            for (auto va : body) missing.erase(va);
        weight[i] = body.size() + 8;
        total += weight[i];
    }
    if (!missing.empty()) {
        for (auto va : missing) std::fprintf(stderr, "checkpoint %08X: no generated instruction\n", va);
        return false;
    }
    uint32_t parts = std::max<uint32_t>(1, an_.cfg.partitions);
    size_t per = total / parts + 1;
    size_t fi = 0;
    for (uint32_t p = 0; p < parts; p++) {
        std::string text = "#include \"x86_recomp_shared.h\"\n\n";
        size_t acc = 0;
        while (fi < funcs.size() && (acc < per || p == parts - 1)) {
            auto body = bodies.extract(funcs[fi]);
            text += EmitFunction(funcs[fi], body.mapped());
            acc += weight[fi];
            fi++;
        }
        WriteIfChanged(out_ / F("x86_recomp.%u.cpp", p), text);
    }

    std::string map = "#include \"x86_recomp_shared.h\"\n\n";
    uint32_t lo = 0xFFFFFFFF, hi = 0;
    for (auto& s : an_.img.sections) {
        bool code = false;
        for (auto& n : an_.cfg.code_sections) code |= s.name == n;
        for (auto& pfx : an_.cfg.code_prefixes) code |= s.name.rfind(pfx, 0) == 0;
        if (!code) continue;
        lo = std::min(lo, s.va);
        hi = std::max(hi, s.va + s.rsize);
    }
    map += F("const uint32_t X86CodeBase = 0x%Xu;\nconst uint32_t X86CodeEnd = 0x%Xu;\n", lo, hi);
    map += F("const uint32_t X86ImageBase = 0x%Xu;\nconst uint32_t X86ImageEnd = 0x%Xu;\n", an_.img.base,
             an_.img.base + an_.img.image_size);
    map += F("const uint32_t X86EntryPoint = 0x%Xu;\nconst uint32_t X86KernelThunk = 0x%Xu;\n\n", an_.img.entry,
             an_.img.kernel_thunk);
    map += "const X86FuncMapping X86FuncMappings[] = {\n";
    for (uint32_t f : funcs) map += F("\t{0x%Xu, %s},\n", f, FuncName(f).c_str());
    map += "\t{0, nullptr},\n};\n";
    map += "\nconst uint32_t X86Continuations[] = {\n";
    for (uint32_t c : an_.continuations) map += F("\t0x%Xu,\n", c);
    map += "\t0,\n};\n";
    for (uint32_t f : absent) {
        map += F("\nX86_FUNC(__imp__%s) { x86_trap(ctx, 0x%Xu, \"not in this image\"); }\n", FuncName(f).c_str(), f);
        map += F("#ifndef XBE_GUEST_HOOK_%s\n", FuncName(f).c_str());
        map += F("X86_WEAK_FUNC(%s, __imp__%s)\n", FuncName(f).c_str(), FuncName(f).c_str());
        map += "#endif\n";
    }
    WriteIfChanged(out_ / "x86_func_mapping.cpp", map);

    std::string stats = F("functions %zu\ninstructions %zu\n", funcs.size(), insn_count_);
    for (auto& [k, v] : unimpl_) stats += F("unimplemented %s %zu\n", k.c_str(), v);
    WriteIfChanged(out_ / "x86_recomp_stats.txt", stats);
    std::fprintf(stderr, "%s", stats.c_str());
    return true;
}
