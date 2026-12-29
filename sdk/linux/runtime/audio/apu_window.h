#pragma once
#include <cstdint>

namespace apu {

// Recompiled titles read Xbox hardware registers as ordinary 32-bit memory accesses, while the SDK maps the
// whole guest address space inaccessible. Without a backing for those windows every register read faults.
// The two windows a title touches match the regions the reference emulators define for DirectSound LLE
// (Cxbx-Reloaded claims 0xFE800000-0xFE87FFFF and 0xFEC00000-0xFEC00FFF; xemu sizes the APU MMIO region
// 0x80000 at the same base). They are committed as zeroed guest RAM, so unimplemented registers read idle
// zero and absorb guest stores; addresses outside them stay protected.

constexpr uint32_t kWindowBase = 0xFE800000, kWindowSize = 0x80000;             // APU/VP/GP/EP register space
constexpr uint32_t kDsoundWindowBase = 0xFEC00000, kDsoundWindowSize = 0x1000;  // DirectSound mailbox page

// Reads inside [kInterceptBase, kInterceptEnd) route through ReadMmio32()/ReadMmio8()/ReadMmio16(), which
// serve the registers below by value and read everything else from the committed window. Every access width
// is intercepted, because a narrow load would otherwise bypass the register rules; the gap between the two
// windows stays inside the range on purpose: those addresses fault in the RAM path exactly as before.
constexpr uint32_t kInterceptBase = kWindowBase, kInterceptEnd = kDsoundWindowBase + kDsoundWindowSize;

constexpr uint32_t kIntStatus = 0xFE801000;   // NV_PAPU_ISTS: GINT/FET/FEV interrupt status
constexpr uint32_t kPioFree = 0xFE820010;     // NV1BA0_PIO_FREE: VP FIFO free space, in dwords
constexpr uint32_t kDsoundDone = 0xFEC00130;  // DirectSound command completion mailbox

// No APU/VP activity is emulated, so no interrupt source is pending and status reads zero. A title's
// clear-all store (0xFFFFFFFF) must not resurrect pending status through the backing RAM.
constexpr uint32_t kIntStatusValue = 0;

// Every VP FIFO push in the audited title gates on free space, worst case 255 voices x 10 dwords x 4 =
// 10200 units. Reporting a FIFO that always has 0x4000 units of room satisfies all observed gates; a
// smaller static value (xemu returns 0x80 and simulates no queue) would deadlock bigger voice batches.
// The host mixer is the real audio engine, so guest-side FIFO pressure does not exist.
constexpr uint32_t kPioFreeValue = 0x4000;

// Bit 8 of the DirectSound mailbox is the completion flag titles poll after issuing a command; asserting it
// permanently makes every observed completion wait succeed at once. The one status service the title runs
// masks with 0x51, so a bit-8-only value requests no service.
constexpr uint32_t kDsoundDoneValue = 0x100;

// Commits both hardware windows with zeroed reset state. Call after mem::Init().
bool InitWindow();

// Serves one 32-bit read inside the intercept range. Registers without an emulation read the committed
// window RAM (idle zero, or whatever the guest stored).
uint32_t ReadMmio32(uint8_t* base, uint32_t address);

// Same intercept range for 8- and 16-bit reads. Inside the DirectSound mailbox page every status read is
// idle zero except the completion flag: the page is a command/status device, guest stores are absorbed, and
// the audited pollers only wait on the completion flag and on status bits that clear. kIntStatus and
// kPioFree answer their value at any width. Everything else reads the committed window RAM truncated to the
// access width, which keeps guest stores observable. The sample counter is deliberately not served at
// narrow widths: delta arithmetic on the timestamp needs the 32-bit path and no narrow counter read is known.
uint32_t ReadMmio8(uint8_t* base, uint32_t address);
uint32_t ReadMmio16(uint8_t* base, uint32_t address);

}  // namespace apu
