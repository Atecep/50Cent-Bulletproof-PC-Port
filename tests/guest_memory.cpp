#include "kernel/memory.h"

#include <cstdlib>
#include <iostream>

static void Check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

int main() {
    Check(mem::Init(), "could not initialise guest memory");
    uint32_t invalid = 0, huge = UINT32_MAX;
    Check(mem::AllocateVirtual(invalid, huge, mem::kMemReserve, 4) != 0, "oversized reserve");
    Check(!mem::AllocContiguous(huge, 0, huge, 0), "physical size overflow");
    Check(!mem::AllocSystem(huge, 16), "system size overflow");
    uint32_t address = 0, size = mem::kPage;
    Check(mem::AllocateVirtual(address, size, mem::kMemReserve, 4) == 0, "reserve");
    mem::RegionInfo region{};
    Check(mem::QueryVirtual(address, region) && region.state == mem::kMemReserve, "reserved region");

    uint32_t duplicate = address, duplicate_size = size;
    Check(mem::AllocateVirtual(duplicate, duplicate_size, mem::kMemReserve, 4) == 0xC0000018,
          "overlapping reserve");
    size = mem::kPage;
    Check(mem::AllocateVirtual(address, size, mem::kMemCommit, 4) == 0, "commit");
    Check(mem::QueryVirtual(address, region) && region.state == mem::kMemCommit, "committed region");
    mem::Base()[address] = 0x5a;
    uint32_t too_large = 0x11000;
    Check(mem::FreeVirtual(address, too_large, mem::kMemDecommit) != 0 && mem::Base()[address] == 0x5a,
          "decommit cannot cross the reservation");
    Check(mem::FreeVirtual(address, size, mem::kMemDecommit) == 0 && !mem::IsCommitted(address),
          "decommit");
    Check(mem::AllocateVirtual(address, size, mem::kMemCommit, 4) == 0 && mem::Base()[address] == 0,
          "recommit with zeroed contents");
    Check(mem::FreeVirtual(address, size, mem::kMemRelease) == 0, "release");
    Check(mem::FreeVirtual(address, size, mem::kMemRelease) == 0xC000009F, "double release");

    Check(mem::kKernelDataSize == 0x00010000u, "kernel data reservation must be 64 KB");
    uint32_t physical_view = mem::AllocContiguous(mem::kPage, 0, 0xffffffffu, 0x4000);
    Check(physical_view != 0 && physical_view % 0x4000 == 0, "aligned contiguous allocation");
    uint32_t physical = mem::PhysicalFromVirtual(physical_view);
    Check(physical >= mem::kKernelDataSize, "contiguous allocation stays above kernel data");
    mem::Base()[physical_view] = 0xa5;
    Check(mem::Base()[mem::kWriteCombineBase + physical] == 0xa5, "physical alias");
    mem::FreeContiguous(physical_view);
    Check(mem::AllocationSize(physical_view) == 0, "released contiguous allocation");
}
