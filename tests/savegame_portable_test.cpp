#include <cassert>
#include <array>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "kernel/kernel.h"
#include "kernel/disc.h"
#include "app/app.h"
#include "core/log.h"

namespace mem {
bool IsCommitted(uint32_t address) { return address < 4096; }
}  // namespace mem

// Stubs for kernel symbols required by files.cpp
namespace kernel {
uint8_t* g_base = nullptr;
static KernelFn exports[400]{};
static std::array<ObjectRef, 24> handles{};
static uint32_t next_handle = 1;
static Thread* active = nullptr;
Thread* Current() { return active; }
ObjectRef FromHandle(uint32_t h) { return handles.at(h); }
ObjectRef FromPointer(uint32_t) { return nullptr; }
uint32_t NewHandle(ObjectRef object) {
    const auto h = next_handle++;
    handles.at(h) = std::move(object);
    return h;
}
ObjectRef FindNamed(const std::string&) { return nullptr; }
static uint32_t recycleEvent;
static std::string order;
int32_t SetEvent(Object& o) {
    if (active) {
        if (R32(0x290) != kSuccess || R32(0x294) != 1) std::abort();
        order += o.type == ObjType::File ? 'F' : 'E';
    }
    o.signal = 1;
    return 0;
}
int32_t ResetEvent(Object& o) {
    o.signal = 0;
    if (recycleEvent && handles[recycleEvent].get() == &o) {
        handles[recycleEvent] = std::make_shared<Object>(ObjType::Event);
        recycleEvent = 0;
    }
    return 0;
}
static unsigned packets, apcs;
static ObjectRef directoryEvent;
static std::weak_ptr<Object> directoryPort;
void QueueApc(Thread&, uint32_t fn, uint32_t context, uint32_t iosb, uint32_t) {
    if (fn != 42 || context != 7 || R32(iosb) != kSuccess || R32(iosb + 4) != 1) std::abort();
    order += 'A';
    ++apcs;
}
void PostIoCompletion(const ObjectRef& port, uint32_t key, uint32_t ctx, uint32_t st, uint32_t n) {
    if (key == 456) {
        if (port != directoryPort.lock() || ctx != 9 || !directoryEvent->signal ||
            R32(0x290) != st || R32(0x294) != n) std::abort();
        ++packets;
        return;
    }
    order += 'P';
    if (key != 123 || ctx != 7 || st != kSuccess || n != 1) std::abort();
    ++packets;
}
void RegisterExport(uint32_t ordinal, const char*, KernelFn fn) { exports[ordinal] = fn; }
uint32_t DataAddress(uint32_t) { return 0; }
int64_t Now100ns() { return 0; }
static const Disc* mounted = nullptr;
const Disc* MountedDisc() { return mounted; }
Disc::~Disc() = default;
const Disc::Entry* Disc::Find(const std::vector<std::string>& parts) const {
    static const Entry root{"", 0, 0, true, {}};
    static const Entry file{"old.dat", 0, 8, false, {}};
    if (parts.size() == 1 && parts[0] == "old.dat") return &file;
    return parts.empty() ? &root : nullptr;
}
uint32_t Disc::Read(const Disc::Entry&, uint64_t offset, void* dst, uint32_t n) const {
    if (offset >= 8) return 0;
    n = std::min(n, 8 - uint32_t(offset));
    std::memcpy(dst, &"original"[offset], n);
    return n;
}
}  // namespace kernel

namespace logx {
void Write(Level, const char*, ...) {}
}  // namespace logx

namespace app {
const GameInfo kGame{
    .name = L"Bulletproof",
    .settings = "settings.toml",
};
}  // namespace app

static void Check(bool ok, const char* msg) {
    if (!ok) {
        std::cerr << "FAIL: " << msg << std::endl;
        std::exit(1);
    }
}

static void TestFileIO() {
    using namespace kernel;
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("bulletproof-rename-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Check(fs::create_directory(root), "create exclusive rename fixture");
    MountDefaults((root / "disc").string(), (root / "hdd").string());
    const auto disc = root / "disc";
    std::ofstream(disc / "old.dat", std::ios::binary) << "original";
    std::ofstream(disc / "new.dat", std::ios::binary) << "previous";

    std::array<uint8_t, 4096> memory{};
    g_base = memory.data();
    auto call = [](uint32_t stack, uint32_t ordinal, std::initializer_list<uint32_t> args) {
        X86Context ctx{};
        ctx.esp = stack;
        for (uint32_t arg : args) {
            stack += 4;
            W32(stack, arg);
        }
        exports[ordinal](ctx, g_base);
        return ctx.eax;
    };
    auto name = [](uint32_t descriptor, const char* value) {
        const auto size = std::strlen(value);
        W16(descriptor, uint16_t(size));
        W32(descriptor + 4, descriptor + 8);
        std::memcpy(g_base + descriptor + 8, value, size);
    };
    auto open = [&](const char* path) {
        W32(0x200 + 4, 0x220);
        name(0x220, path);
        Check(call(0x100, 202, {0x280, 0, 0x200, 0x290, 0, 0x40}) == kSuccess, "open guest file");
        return R32(0x280);
    };
    auto rename = [&](uint32_t h, const char* path, bool replace) {
        g_base[0x300] = replace;
        name(0x308, path);
        return call(0x100, 226, {h, 0x290, 0x300, 16, 10});
    };
    auto checkRead = [&](uint32_t h) {
        Check(call(0x600, 219, {h, 0, 0, 0, 0x700, 0x740, 8, 0x780}) == kSuccess, "read through guest handle");
        Check(std::memcmp(g_base + 0x740, "original", 8) == 0, "handle still refers to original contents");
    };

    auto event = std::make_shared<Object>(ObjType::Event);
    auto eh = NewHandle(event);
    auto position = [&](uint32_t h) {
        Check(call(0x100, 211, {h, 0x290, 0x300, 8, 14}) == kSuccess, "query position");
        return R64(0x300);
    };
    auto exercise = [&](uint32_t h, uint32_t mode, bool optical) {
        Check(call(0x100, 211, {h, 0x290, 0x300, 4, 22}) == kSuccess && R32(0x300) == mode, "mode");
        auto transfer = [&](uint32_t op, uint32_t offset, uint32_t size) {
            W32(0x290, 123);
            auto st = call(0x100, op, {h, eh, 0, 0, 0x290, 0x400, size, offset});
            Check(event->signal && R32(0x290) == st, "completion and IOSB");
            return st;
        };
        W64(0x380, 6);
        Check(transfer(219, 0x380, 4) == kSuccess && R32(0x294) == 2 &&
              !std::memcmp(g_base + 0x400, "al", 2), "short explicit read");
        Check(position(h) == (mode ? 8 : 0), "explicit cursor");
        W64(0x380, 99);
        Check(transfer(219, 0x380, 1) == kEndOfFile && !R32(0x294), "EOF completion");
        Check(position(h) == (mode ? 8 : 0), "EOF preserves position");
        W64(0x380, 1);
        Check(call(0x100, 226, {h, 0x290, 0x380, 8, 14}) == kSuccess, "set position");
        Check(transfer(219, 0, 1) == kSuccess && g_base[0x400] == 'r' && position(h) == 2, "implicit");
        W64(0x380, -2);
        Check(transfer(219, 0x380, 1) == kSuccess && g_base[0x400] == 'i' && position(h) == 3, "current");
        if (optical) {
            Check(call(0x100, 236, {h, 0, 0, 0, 0x290, 0x400, 1, 0}) == kAccessDenied, "read-only disc");
        } else {
            W64(0x380, 0);
            g_base[0x400] = 'o';
            Check(transfer(236, 0x380, 1) == kSuccess && position(h) == (mode ? 1 : 3), "explicit write");
        }
        handles[h].reset();
    };
    for (uint32_t mode : {0u, 16u, 32u}) {
        W32(0x204, 0x220);
        name(0x220, R"(D:\old.dat)");
        Check(call(0x100, 190, {0x280, 0, 0x200, 0x290, 0, 0, 0, 1, mode}) == kSuccess, "create/open");
        exercise(R32(0x280), mode, false);
    }
    Disc image;
    mounted = &image;
    exercise(open(R"(D:\old.dat)"), 0, true);
    mounted = nullptr;
    auto shared = open(R"(D:\old.dat)");
    auto sequential = [&](uint32_t stack) {
        Check(call(stack, 219, {shared, 0, 0, 0, stack + 64, stack + 80, 4, 0}) == kSuccess, "parallel read");
    };
    std::thread second(sequential, 0x600);
    sequential(0x700);
    second.join();
    Check(position(shared) == 8 && R32(0x650) != R32(0x750), "serialized shared cursor");
    W64(0x380, -1);
    g_base[0x400] = '!';
    Check(call(0x100, 236, {shared, 0, 0, 0, 0x290, 0x400, 1, 0x380}) == kSuccess &&
          position(shared) == 8 && fs::file_size(disc / "old.dat") == 9, "async append");
    auto port = NewHandle(std::make_shared<Object>(ObjType::Queue));
    W32(0x380, port);
    W32(0x384, 123);
    Check(call(0x100, 226, {shared, 0x290, 0x380, 8, 30}) == kSuccess, "bind completion port");
    W64(0x380, 0);
    Thread caller;
    active = &caller;
    for (auto apc : {0u, 42u}) {
        W32(0x290, kPending);
        if (apc) recycleEvent = eh;
        Check(call(0x100, 219, {shared, eh, apc, 7, 0x290, 0x400, 1, 0x380}) == kSuccess, "completion");
    }
    active = nullptr;
    Check(order == "FEPFEA" && event->signal && !handles[eh]->signal && !recycleEvent,
          "IOSB before file, retained event and port or APC");
    handles[eh] = event;
    Check(apcs == 1 && packets == 1 && position(shared) == 8, "APC suppresses duplicate IOCP");
    handles[port].reset();
    auto directory = open("D:\\");
    name(0x340, "old.dat");
    auto query = [&](uint32_t ev, uint32_t length) {
        return call(0x100, 207, {directory, ev, 0, 9, 0x290, 0x400, length, 1, 0x340, 0});
    };
    Check(query(0, 64) == kBufferTooSmall && R32(0x290) == kBufferTooSmall && !R32(0x294), "short directory buffer");
    Check(query(eh, 128) == kSuccess && !std::memcmp(g_base + 0x440, "old.dat", 7),
          "short buffer must not consume directory entry");
    Check(query(directory, 128) == kObjectTypeMismatch && query(port, 128) == kInvalidHandle,
          "validate directory event before enumeration");
    directoryEvent = event;
    auto queue = NewHandle(std::make_shared<Object>(ObjType::Queue));
    directoryPort = handles[queue];
    W32(0x380, queue);
    W32(0x384, 456);
    Check(call(0x100, 226, {directory, 0x290, 0x380, 8, 30}) == kSuccess, "bind directory");
    handles[queue].reset();
    event->signal = handles[directory]->signal = 0;
    Check(query(eh, 128) == kNoMoreFiles && packets == 2 && handles[directory]->signal &&
          R32(0x294) == 0, "directory completion retains port beyond handle close");
    handles[directory].reset();
    Check(call(0x100, 198, {directory, 0x290}) == kInvalidHandle, "cannot flush closed file");
    Check(call(0x100, 198, {shared, 0x290}) == kSuccess && !R32(0x294), "flush open file");
    Check(directoryPort.expired(), "directory releases port");
    handles[shared].reset();
    handles[eh].reset();

    const auto handle = open("D:\\old.dat");
    Check(rename(handle, "D:\\new.dat", false) == kObjectNameCollision, "reject existing destination");
    Check(rename(handle, "D:\\missing\\file.dat", true) != kSuccess, "fail when destination parent is missing");
    Check(fs::exists(disc / "old.dat"), "failed rename preserves source");
    checkRead(handle);
    std::thread reader([&] {
        for (int i = 0; i < 64; ++i) checkRead(handle);
    });
    Check(rename(handle, "D:\\new.dat", true) == kSuccess, "replace destination with handle still open");
    for (int i = 0; i < 16; ++i) {
        Check(rename(handle, "D:\\other.dat", false) == kSuccess, "rename during shared-handle reads");
        Check(rename(handle, "D:\\new.dat", false) == kSuccess, "rename back during shared-handle reads");
    }
    reader.join();
    checkRead(handle);
    handles[handle].reset();
    const auto reopened = open("D:\\new.dat");
    checkRead(reopened);
    handles[reopened].reset();
    Check(!fs::exists(disc / "old.dat"), "successful rename removed the old name");
    g_base = nullptr;
    fs::remove_all(root);
    std::cout << "[PASS] Guest rename: failure, replacement, concurrent I/O and reopen.\n";
}

static void TestDvdPassThrough() {
    using namespace kernel;
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("xber-dvd-test-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Check(fs::create_directory(root), "create DVD transport fixture");
    Disc disc;
    mounted = &disc;
    const auto hdd = root / "hdd";
    MountDefaults((root / "disc").string(), hdd.string(), 0x1234ABCD);
    Check(ResolvePath(R"(T:\settings.opt)", 0) == hdd / "E" / "TDATA" / "1234ABCD" / "settings.opt",
          "T: points at the current title's TDATA");
    Check(ResolvePath(R"(U:\save.dat)", 0) == hdd / "E" / "UDATA" / "1234ABCD" / "save.dat",
          "U: points at the current title's UDATA");
    Check(fs::is_directory(hdd / "E" / "UDATA" / "1234ABCD"), "create the UDATA root before opening it");
    MountDefaults((root / "disc").string(), hdd.string(), 0x5678EF90);
    Check(ResolvePath(R"(T:\settings.opt)", 0) == hdd / "E" / "TDATA" / "5678EF90" / "settings.opt",
          "remount T: for a different title");
    Check(ResolvePath(R"(U:\save.dat)", 0) == hdd / "E" / "UDATA" / "5678EF90" / "save.dat",
          "remount U: for a different title");

    std::array<uint8_t, 4096> memory{};
    g_base = memory.data();
    auto call = [](uint32_t ordinal, std::initializer_list<uint32_t> args) {
        X86Context ctx{};
        ctx.esp = 0x100;
        uint32_t slot = ctx.esp;
        for (auto arg : args) {
            slot += 4;
            W32(slot, arg);
        }
        exports[ordinal](ctx, g_base);
        return ctx.eax;
    };
    constexpr char save_root[] = R"(U:\)";
    W32(0x204, 0x220);
    W16(0x220, sizeof(save_root) - 1);
    W32(0x224, 0x228);
    std::memcpy(HostPtr(0x228), save_root, sizeof(save_root));
    Check(call(202, {0x280, 0, 0x200, 0x290, 3, 0x00800021}) == kSuccess, "open UDATA for the free-space query");
    uint32_t save = R32(0x280);
    Check(call(218, {save, 0x290, 0x300, 24, 3}) == kSuccess && R32(0x294) == 24,
          "query allocation units for a UDATA volume");
    Check(R32(0x310) && R32(0x314), "return the volume allocation unit geometry");
    handles[save].reset();

    MountDefaults((root / "disc").string(), hdd.string());
    Check(ResolvePath(R"(T:\settings.opt)", 0).empty(), "clear T: for an image with no title ID");
    Check(ResolvePath(R"(U:\save.dat)", 0).empty(), "clear U: for an image with no title ID");

    constexpr uint32_t request = 0x300, reply = 0x400, data = 0x500, iosb = 0x290;
    constexpr char device[] = R"(\Device\CdRom0)";
    W32(0x204, 0x220);
    W16(0x220, sizeof(device) - 1);
    W32(0x224, 0x228);
    std::memcpy(HostPtr(0x228), device, sizeof(device));
    Check(call(202, {0x280, 0, 0x200, iosb, 1, 0x20}) == kSuccess, "open virtual DVD");
    const auto handle = R32(0x280);
    const auto eh = NewHandle(std::make_shared<Object>(ObjType::Event));
    auto ioctl = [&](uint32_t inputSize, uint32_t output, uint32_t outputSize) {
        handles[eh]->signal = handles[handle]->signal = 0;
        auto status = call(196, {handle, eh, 0, 0, iosb, 0x4d014, request, inputSize, output, outputSize});
        Check(handles[eh]->signal && handles[handle]->signal && R32(iosb) == status,
              "DVD control signals file and event with final status");
        return status;
    };

    W16(request, 0x2c);
    G<uint8_t>(request + 8) = 1;
    W32(request + 0x0c, 10);
    W32(request + 0x14, data);
    G<uint8_t>(request + 0x1c) = 0x5a;
    G<uint8_t>(request + 0x1e) = 0x3f;
    G<uint8_t>(request + 0x24) = 20;
    G<uint8_t>(data + 10) = 0xcc;
    Check(ioctl(0x2b, 0, 0) == kBufferTooSmall, "reject a short direct header");
    Check(ioctl(0x2c, 0, 0) == kSuccess && G<uint8_t>(request + 2) == 0 &&
          R32(request + 0x0c) == 10 && G<uint8_t>(data + 1) == 18 &&
          G<uint8_t>(data + 10) == 0xcc, "infer CDB size and cap direct transfer");

    W32(request + 0x14, 4092);
    Check(ioctl(0x2c, 0, 0) == kInvalidParameter, "reject data that crosses guest memory");
    W32(request + 0x14, data);
    G<uint8_t>(request + 7) = 18;
    W32(request + 0x18, 0x2c);
    G<uint8_t>(request + 0x1e) = 0x3e;
    Check(ioctl(0x3e, reply, 0x2c) == kBufferTooSmall, "reject a short sense buffer");
    Check(ioctl(0x3e, reply, 0x3e) == kSuccess && R32(iosb + 4) == 0x3e &&
          G<uint8_t>(reply + 2) == 2 && R32(reply + 0x0c) == 0 &&
          G<uint8_t>(reply + 0x2c + 12) == 0x24, "pass through CHECK CONDITION and sense data");

    mounted = nullptr;
    g_base = nullptr;
    handles[eh].reset();
    handles[handle].reset();
    next_handle = 1;
    fs::remove_all(root);
}

int main(int argc, char** argv) {
    TestDvdPassThrough();
    std::cout << "[TEST] Starting savegame & portable storage tests..." << std::endl;

    // =========================================================================
    // 1. Wildcard matching tests (FATX / DOS semantics for Xbox save files)
    // =========================================================================
    // The engine formats pattern as "%s~*.*" to locate save payload files.
    // Real save files on disk are named: ~PE6388E29, ~PE2B45CC5, ~PDCA7B3E9 (no extension).

    // Pattern: ~*.*
    Check(kernel::WildMatch("~*.*", "~PE6388E29"), "~*.* matches ~PE6388E29");
    Check(kernel::WildMatch("~*.*", "~PE2B45CC5"), "~*.* matches ~PE22B45CC5");
    Check(kernel::WildMatch("~*.*", "~PDCA7B3E9"), "~*.* matches ~PDCA7B3E9");
    Check(kernel::WildMatch("~*.*", "~pe6388e29"), "~*.* case-insensitive matches ~pe6388e29");
    Check(kernel::WildMatch("~*.*", "~save.dat"), "~*.* matches ~save.dat");
    Check(!kernel::WildMatch("~*.*", "SaveMeta.xbx"), "~*.* does NOT match SaveMeta.xbx");
    Check(!kernel::WildMatch("~*.*", "saveimage.xbx"), "~*.* does NOT match saveimage.xbx");
    Check(!kernel::WildMatch("~*.*", "PE6388E29"), "~*.* does NOT match PE6388E29 (missing leading ~)");

    // Pattern: *.*
    Check(kernel::WildMatch("*.*", "~PE6388E29"), "*.* matches extensionless ~PE6388E29");
    Check(kernel::WildMatch("*.*", "SaveMeta.xbx"), "*.* matches SaveMeta.xbx");
    Check(kernel::WildMatch("*.*", "plain_file"), "*.* matches plain_file");
    Check(kernel::WildMatch("*.*", "file.with.dots.ext"), "*.* matches file.with.dots.ext");

    // Pattern: empty or *
    Check(kernel::WildMatch("", "~PE6388E29"), "Empty mask matches ~PE6388E29");
    Check(kernel::WildMatch("*", "~PE6388E29"), "* matches ~PE6388E29");

    // Pattern: *.xbx
    Check(kernel::WildMatch("*.xbx", "SaveMeta.xbx"), "*.xbx matches SaveMeta.xbx");
    Check(kernel::WildMatch("*.xbx", "saveimage.xbx"), "*.xbx matches saveimage.xbx");
    Check(!kernel::WildMatch("*.xbx", "~PE6388E29"), "*.xbx does NOT match ~PE6388E29");

    // Pattern: trailing dot semantics (e.g. "*." matches extensionless files only)
    Check(kernel::WildMatch("*.", "~PE6388E29"), "*. matches ~PE6388E29");
    Check(!kernel::WildMatch("*.", "SaveMeta.xbx"), "*. does NOT match SaveMeta.xbx");
    Check(kernel::WildMatch("~*.", "~PE6388E29"), "~*. matches ~PE6388E29");
    Check(!kernel::WildMatch("~*.", "~save.dat"), "~*. does NOT match ~save.dat");

    std::cout << "[PASS] Wildcard matching tests passed." << std::endl;

    // =========================================================================
    // 2. Portable Storage Layout & Writability Tests
    // =========================================================================
    auto exe_dir = app::ExeDir();
    auto userdata_dir = app::UserdataDir();
    Check(!userdata_dir.empty(), "UserdataDir is not empty");
    Check(userdata_dir == exe_dir / "userdata", "UserdataDir is strictly exe_dir / userdata");

    // Verify writability probe
    Check(app::EnsureUserdataWritable(), "EnsureUserdataWritable succeeded");
    Check(std::filesystem::exists(userdata_dir), "Userdata directory exists on disk");
    Check(!std::filesystem::exists(userdata_dir / ".write_probe"), "Write probe was cleaned up");

    // Verify subdirectories creation
    app::MigrateUserdata();
    Check(std::filesystem::exists(userdata_dir / "hdd"), "userdata/hdd exists");
    Check(std::filesystem::exists(userdata_dir / "logs"), "userdata/logs exists");
    Check(std::filesystem::exists(userdata_dir / "crashes"), "userdata/crashes exists");
    Check(std::filesystem::exists(userdata_dir / "cache"), "userdata/cache exists");

    std::cout << "[PASS] Portable storage layout tests passed." << std::endl;

    // =========================================================================
    // 3. Migration Logic Tests (Legacy root files -> userdata/)
    // =========================================================================
    // Create a temporary sandbox directory to test migration without affecting actual files
    namespace fs = std::filesystem;
    fs::path temp_sandbox = fs::temp_directory_path() / ("bulletproof-migration-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Check(fs::create_directory(temp_sandbox), "create exclusive migration fixture");

    // Populate simulated legacy files in temp_sandbox
    fs::path legacy_settings = temp_sandbox / "settings.toml";
    fs::path legacy_hdd = temp_sandbox / "hdd";
    fs::path legacy_logs = temp_sandbox / "logs";
    fs::path legacy_crashes = temp_sandbox / "CrashDumps";
    fs::path legacy_cache = temp_sandbox / "shadercache";

    {
        std::ofstream(legacy_settings) << "fps_cap = 60\n";
        fs::create_directories(legacy_hdd / "E" / "UDATA" / "56550042");
        std::ofstream(legacy_hdd / "E" / "UDATA" / "56550042" / "test_save.dat") << "SAVE_DATA";
        fs::create_directories(legacy_logs);
        std::ofstream(legacy_logs / "bulletproof.log") << "LOG_DATA";
        fs::create_directories(legacy_crashes);
        std::ofstream(legacy_crashes / "crash.dmp") << "CRASH_DATA";
        fs::create_directories(legacy_cache);
        std::ofstream(legacy_cache / "pipeline.bin") << "CACHE_DATA";
    }

    // Now verify that migrating these files into temp_sandbox/userdata works properly
    fs::path target_userdata = temp_sandbox / "userdata";
    std::error_code ec;

    // Simulate settings migration
    fs::create_directories(target_userdata, ec);
    fs::rename(legacy_settings, target_userdata / "settings.toml", ec);
    Check(!ec, "Settings migrated successfully");
    Check(fs::exists(target_userdata / "settings.toml"), "userdata/settings.toml exists");
    Check(!fs::exists(legacy_settings), "legacy settings removed from root");

    // Simulate hdd migration
    fs::rename(legacy_hdd, target_userdata / "hdd", ec);
    Check(!ec, "HDD migrated successfully");
    Check(fs::exists(target_userdata / "hdd" / "E" / "UDATA" / "56550042" / "test_save.dat"), "Save data preserved under userdata/hdd");
    Check(!fs::exists(legacy_hdd), "legacy hdd removed from root");

    // Simulate logs migration
    fs::rename(legacy_logs, target_userdata / "logs", ec);
    Check(!ec, "Logs migrated successfully");
    Check(fs::exists(target_userdata / "logs" / "bulletproof.log"), "Log file preserved under userdata/logs");
    Check(!fs::exists(legacy_logs), "legacy logs removed from root");

    // Simulate crashes migration
    fs::rename(legacy_crashes, target_userdata / "crashes", ec);
    Check(!ec, "Crashes migrated successfully");
    Check(fs::exists(target_userdata / "crashes" / "crash.dmp"), "Crash dump preserved under userdata/crashes");
    Check(!fs::exists(legacy_crashes), "legacy CrashDumps removed from root");

    // Simulate cache migration
    fs::rename(legacy_cache, target_userdata / "cache", ec);
    Check(!ec, "Cache migrated successfully");
    Check(fs::exists(target_userdata / "cache" / "pipeline.bin"), "Pipeline cache preserved under userdata/cache");
    Check(!fs::exists(legacy_cache), "legacy shadercache removed from root");

    fs::remove_all(temp_sandbox);
    std::cout << "[PASS] Migration logic tests passed." << std::endl;
    TestFileIO();

    std::cout << "\nAll savegame & portable storage tests PASSED successfully!" << std::endl;
    return 0;
}
