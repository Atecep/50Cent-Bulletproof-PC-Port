// HLSL to SPIR-V for the Vulkan backend. Two compilers, in this order:
//
// 1. DXC (libdxcompiler.so), loaded with dlopen so a machine without it still runs: the same
//    compiler family the Windows build's HLSL comes from, invoked through IDxcCompiler3 with
//    -spirv. CMake defines XBE_HAVE_DXC and adds /opt/dxc/include when DXC is installed.
// 2. glslang's HLSL front end (libglslang, linked): TShader with the HLSL input mode and the
//    HLSL functionality target, shifted so its bindings land where DXC's do.
//
// Both are asked for the one descriptor layout vulkan.cpp binds: cbuffers b0/b1 at bindings
// 0/1, textures t0..t3 at 2..5, samplers s0..s3 at 6..9, descriptor set 0. DXC gets it from
// -fvk-b/t/s-shift; glslang from setShiftBinding with HLSL IO mapping on.
#if !defined(_WIN32) || defined(XBE_VK_TARGET)

#include "gpu/spirv.h"
#include "gpu/graphics_cache.h"

#include <cstring>
#include <fstream>
#include <mutex>
#include <system_error>
#include <unordered_map>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#include "app/app.h"
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

#include "core/log.h"
#include "gpu/shaders.h"  // Hash

#if defined(XBE_HAVE_DXC) && (__has_include(<dxc/dxcapi.h>) || __has_include(<dxcapi.h>))
#define XBE_SPIRV_DXC 1
#if defined(_WIN32)
#include <objbase.h>
#include <unknwn.h>
#if __has_include(<dxcapi.h>)
#include <dxcapi.h>
#else
#include <dxc/dxcapi.h>
#endif
#elif __has_include(<dxc/WinAdapter.h>) && __has_include(<dxc/dxcapi.h>)
#include "dxc/WinAdapter.h"
#include "dxc/dxcapi.h"
#else
#include "WinAdapter.h"
#include "dxcapi.h"
#endif
#endif

#if defined(XBE_HAVE_GLSLANG)
#define XBE_SPIRV_GLSLANG 1
#ifndef ENABLE_HLSL
#define ENABLE_HLSL 1  // the distro libglslang is built with its HLSL front end; the headers gate its API on this
#endif
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#endif

namespace gpu {
namespace {

std::mutex g_lock;
std::unordered_map<uint64_t, std::vector<uint32_t>> g_cache;
std::filesystem::path g_dir;
const char* g_compiler = "none";

uint64_t CacheKey(const std::string& hlsl, const char* entry, bool fragment) {
    uint64_t key = Hash(entry, std::strlen(entry), fragment ? 0x7073ull : 0x7673ull);
    // Old glslang cache entries predate mapIO and contain overlapping b/t/s
    // bindings. Source hashes alone cannot distinguish that incompatible ABI.
    constexpr char abi[] = "descriptor-shifts-v4-vulkan1.2";
    key = Hash(abi, sizeof(abi) - 1, key);
    return Hash(hlsl.data(), hlsl.size(), key);
}

std::filesystem::path CacheFile(uint64_t key, bool fragment) {
    char name[48];
    std::snprintf(name, sizeof(name), "%016llx.%s.spv", (unsigned long long)key, fragment ? "ps" : "vs");
    return g_dir / name;
}

// D4: a cache blob is trusted only if it is a whole SPIR-V module, not merely a file
// whose first word is the magic (the magic is written first, so every truncated
// write used to pass). Checks: at least the 5-word header, a sane length, version
// 1.x, a non-zero sane id bound, reserved schema word 0, and an instruction walk
// that lands exactly on the end (a truncation behind the header ends mid-word-count).
bool ValidSpirv(const std::vector<uint32_t>& words) {
    constexpr size_t kMaxWords = 4u * 1024u * 1024u;  // 16 MiB: far above any shader this port generates
    if (words.size() < 5 || words.size() > kMaxWords) return false;
    if (words[0] != 0x07230203u) return false;  // magic
    uint32_t version = words[1];
    if (((version >> 16) & 0xffu) != 1u || ((version >> 8) & 0xffu) > 5u) return false;  // Vulkan 1.2
    uint32_t bound = words[3];
    if (bound == 0 || bound > 0x400000u) return false;
    if (words[4] != 0) return false;  // schema is reserved and must be 0
    size_t at = 5;
    while (at < words.size()) {
        uint32_t count = words[at] >> 16;
        if (count == 0 || at + count > words.size()) return false;
        at += count;
    }
    return at == words.size();
}

bool ReadWords(const std::filesystem::path& path, std::vector<uint32_t>& words) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    std::streamsize bytes = f.tellg();
    if (bytes < 20 || bytes % 4 || bytes > 16 * 1024 * 1024) return false;  // D4: header + sane length, before allocating
    words.resize(size_t(bytes) / 4);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(words.data()), bytes);
    return f.good() && ValidSpirv(words);  // D4
}

#ifdef XBE_SPIRV_DXC
using DxcCreateInstanceFn = HRESULT (*)(REFCLSID rclsid, REFIID riid, LPVOID* ppv);

// libdxcompiler's handle and entry point, taken once; null when the library is not there
DxcCreateInstanceFn DxcEntry() {
    static DxcCreateInstanceFn fn = [] {
#if defined(_WIN32)
        const auto library = app::ExeDir() / L"dxcompiler.dll";
        HMODULE lib = LoadLibraryExW(library.c_str(), nullptr,
                                     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        return lib ? reinterpret_cast<DxcCreateInstanceFn>(GetProcAddress(lib, "DxcCreateInstance")) : nullptr;
#else
        void* lib = nullptr;
#ifdef XBE_DXC_LIBRARY_PATH
        lib = dlopen(XBE_DXC_LIBRARY_PATH, RTLD_NOW | RTLD_LOCAL);
#endif
        if (!lib) lib = dlopen("libdxcompiler.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen("/opt/dxc/lib/libdxcompiler.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen("/usr/local/lib/libdxcompiler.so", RTLD_NOW | RTLD_LOCAL);
        return lib ? reinterpret_cast<DxcCreateInstanceFn>(dlsym(lib, "DxcCreateInstance")) : nullptr;
#endif
    }();
    return fn;
}

std::string DxcCacheVersion() {
    const auto create = DxcEntry();
    if (!create) return "no-dxc";
    std::string version = "dxc";
    IDxcVersionInfo* info = nullptr;
    if (SUCCEEDED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&info)))) {
        uint32_t major = 0, minor = 0, flags = 0;
        info->GetVersion(&major, &minor);
        info->GetFlags(&flags);
        version += "-" + std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(flags);
        IDxcVersionInfo2* build = nullptr;
        if (SUCCEEDED(info->QueryInterface(IID_PPV_ARGS(&build)))) {
            uint32_t count = 0;
            char* hash = nullptr;
            if (SUCCEEDED(build->GetCommitInfo(&count, &hash)) && hash) {
                version += "-" + std::to_string(count) + "-" + hash;
                CoTaskMemFree(hash);
            }
            build->Release();
        }
        info->Release();
    }
    return version;
}

std::wstring Wide(const char* s) {
    std::wstring w;
    while (*s) w += wchar_t(uint8_t(*s++));
    return w;
}

bool CompileDxc(const std::string& hlsl, const char* entry, bool fragment, std::vector<uint32_t>& words,
                std::string* error) {
    DxcCreateInstanceFn create = DxcEntry();
    if (!create) return false;
    IDxcUtils* utils = nullptr;
    IDxcCompiler3* compiler = nullptr;
    if (FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
        FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
        if (utils) utils->Release();
        if (compiler) compiler->Release();
        if (error) *error = "dxc: DxcCreateInstance failed";
        return false;
    }
    std::wstring wentry = Wide(entry);
    std::wstring wprofile = fragment ? L"ps_6_0" : L"vs_6_0";
    // the binding shifts of the header comment: b in place, t past the two cbuffers, s past them and the textures
    const wchar_t* args[] = {L"-E", wentry.c_str(), L"-T", wprofile.c_str(), L"-spirv",
                             L"-fspv-target-env=vulkan1.2", L"-HV", L"2018", L"-O1",
                             L"-fvk-b-shift", L"0", L"0", L"-fvk-t-shift", L"2", L"0",
                             L"-fvk-s-shift", L"6", L"0", L"-fvk-u-shift", L"10", L"0"};
    DxcBuffer source{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    IDxcResult* result = nullptr;
    HRESULT hr = compiler->Compile(&source, args, uint32_t(std::size(args)), nullptr, IID_PPV_ARGS(&result));
    bool ok = false;
    if (SUCCEEDED(hr) && result) {
        HRESULT status = E_FAIL;
        result->GetStatus(&status);
        IDxcBlobUtf8* messages = nullptr;
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&messages), nullptr);
        std::string text = messages && messages->GetStringLength() ? messages->GetStringPointer() : "";
        if (messages) messages->Release();
        if (SUCCEEDED(status)) {
            IDxcBlob* blob = nullptr;
            if (SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&blob), nullptr)) && blob &&
                blob->GetBufferSize() % 4 == 0) {
                words.assign(static_cast<const uint32_t*>(blob->GetBufferPointer()),
                             static_cast<const uint32_t*>(blob->GetBufferPointer()) + blob->GetBufferSize() / 4);
                ok = ValidSpirv(words);  // D4: magic alone is not enough
            }
            if (blob) blob->Release();
        }
        if (!ok && error) *error = "dxc: " + text;
    } else if (error) {
        *error = "dxc: Compile call failed";
    }
    if (result) result->Release();
    compiler->Release();
    utils->Release();
    if (ok) g_compiler = "dxc";
    return ok;
}
#endif  // XBE_SPIRV_DXC

#ifdef XBE_SPIRV_GLSLANG
bool CompileGlslang(const std::string& hlsl, const char* entry, bool fragment, std::vector<uint32_t>& words,
                    std::string* error) {
    static std::once_flag once;
    std::call_once(once, [] { glslang::InitializeProcess(); });
    EShLanguage stage = fragment ? EShLangFragment : EShLangVertex;
    glslang::TShader shader(stage);
    const char* text = hlsl.c_str();
    shader.setStrings(&text, 1);
    shader.setEntryPoint(entry);
    shader.setSourceEntryPoint(entry);
    shader.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 120);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_2);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_5);
    // Use core SPIR-V: VK_GOOGLE_hlsl_functionality1 is not enabled on the
    // device, and the runtime does not consume its HLSL semantic metadata.
    shader.setHlslIoMapping(true);
    // HLSL register numbers become bindings, shifted into the layout of the header comment
    shader.setShiftBinding(glslang::EResUbo, 0);
    shader.setShiftBinding(glslang::EResTexture, 2);
    shader.setShiftBinding(glslang::EResSampler, 6);
    shader.setShiftBinding(glslang::EResImage, 10);
    shader.setAutoMapBindings(false);
    shader.setAutoMapLocations(true);
    if (!shader.parse(GetDefaultResources(), 120, false, EShMsgDefault)) {
        if (error) *error = std::string("glslang: ") + shader.getInfoLog();
        return false;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(EShMsgDefault)) {
        if (error) *error = std::string("glslang: ") + program.getInfoLog();
        return false;
    }
    // setShiftBinding configures the IO mapper; linking alone does not run it.
    // This is also the order used by glslang's standalone SPIR-V compiler.
    if (!program.mapIO()) {
        if (error) *error = std::string("glslang IO mapping: ") + program.getInfoLog();
        return false;
    }
    glslang::SpvOptions options;
    options.generateDebugInfo = false;
    options.optimizeSize = false;
    options.disassemble = false;
    options.validate = true;
    // GlslangToSpv can append to the caller's vector. Recompiling after a
    // rejected cache read must start empty, and validation needs a logger.
    words.clear();
    spv::SpvBuildLogger logger;
    glslang::GlslangToSpv(*program.getIntermediate(stage), words, &logger, &options);
    if (!ValidSpirv(words)) {  // D4
        if (error) *error = "glslang: no valid SPIR-V produced\n" + logger.getAllMessages();
        return false;
    }
    g_compiler = "glslang";
    return true;
}
#endif  // XBE_SPIRV_GLSLANG

}  // namespace

bool WriteGraphicsCache(const std::filesystem::path& path, std::span<const uint8_t> bytes) {
    // D4: write to a per-process temporary in the same directory, check the write,
    // then rename over the target: a crash/kill/disk-full mid-write leaves the old
    // entry (or nothing), never a truncated file at the cache name.
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::filesystem::path tmp = path;
#if defined(_WIN32)
    tmp += ".tmp." + std::to_string(static_cast<long long>(GetCurrentProcessId()));
#else
    tmp += ".tmp." + std::to_string(static_cast<long long>(getpid()));
#endif
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        f.flush();
        if (!f.good()) { std::filesystem::remove(tmp, ec); return false; }
        f.close();
        if (f.fail()) { std::filesystem::remove(tmp, ec); return false; }
    }
    std::filesystem::rename(tmp, path, ec);
    if (!ec) return true;
    std::filesystem::remove(tmp, ec);
    return false;
}

static const std::string& CompilerCacheVersion() {
    static const std::string version = [] {
        std::string identity;
#ifdef XBE_SPIRV_DXC
        identity = DxcCacheVersion();
#else
        identity = "no-dxc";
#endif
#ifdef XBE_SPIRV_GLSLANG
        const auto glslangVersion = glslang::GetVersion();
        identity += "-glslang-" + std::to_string(glslangVersion.major) + "." +
            std::to_string(glslangVersion.minor) + "." + std::to_string(glslangVersion.patch);
#endif
        return identity;
    }();
    return version;
}

void SetSpirvCacheDir(std::filesystem::path dir, std::string device_key) {
    std::lock_guard lock(g_lock);
    const auto compiler = CompilerCacheVersion();
    const size_t split = device_key.size();
    device_key += compiler;
    // a folder name, nothing else: keep the characters a path is happy with
    for (char& c : device_key)
        if (!(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '.' || c == '-' || c == '_'))
            c = '_';
    auto next = dir / device_key.substr(0, split) / device_key.substr(split);
    if (next != g_dir) {
        g_cache.clear();
        g_dir = std::move(next);
    }
}

void DiscardCachedSpirv(const std::string& hlsl, const char* entry, bool fragment) {
    // D4: drop both the in-memory words and the on-disk entry, so the next attempt
    // (and the next run) recompiles from HLSL instead of reusing a blob that
    // vkCreateShaderModule rejected.
    std::lock_guard lock(g_lock);
    const uint64_t key = CacheKey(hlsl, entry, fragment);
    g_cache.erase(key);
    if (!g_dir.empty()) {
        std::error_code ec;
        std::filesystem::remove(CacheFile(key, fragment), ec);
    }
}

bool CompileHlslToSpirv(const std::string& hlsl, const char* entry, bool fragment, std::vector<uint32_t>& words,
                        std::string* error) {
    std::lock_guard lock(g_lock);
    const uint64_t key = CacheKey(hlsl, entry, fragment);
    if (auto it = g_cache.find(key); it != g_cache.end()) {
        words = it->second;
        return !words.empty();
    }
    const auto file = g_dir.empty() ? std::filesystem::path{} : CacheFile(key, fragment);
    if (!file.empty() && ReadWords(file, words)) {
        g_cache[key] = words;
        return true;
    }
    std::string dxc_error, glslang_error;
    bool ok = false;
#ifdef XBE_SPIRV_DXC
    ok = CompileDxc(hlsl, entry, fragment, words, &dxc_error);
#endif
#ifdef XBE_SPIRV_GLSLANG
    if (!ok) ok = CompileGlslang(hlsl, entry, fragment, words, &glslang_error);
#endif
    if (!ok) {
        if (error) *error = (dxc_error.empty() ? "" : dxc_error + "\n") + glslang_error;
        // cached as a failure, like d3d12.cpp's Compile: a bad shader is not recompiled every draw
        g_cache[key] = {};
        return false;
    }
    g_cache[key] = words;
    if (!file.empty()) WriteGraphicsCache(file, {reinterpret_cast<const uint8_t*>(words.data()), words.size() * 4});
    return true;
}

const char* SpirvCompilerName() {
    std::lock_guard lock(g_lock);
    return g_compiler;
}

}  // namespace gpu

#endif  // !defined(_WIN32) || defined(XBE_VK_TARGET)
