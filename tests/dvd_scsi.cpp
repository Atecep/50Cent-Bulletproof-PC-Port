#include "kernel/dvd_scsi.h"
#include <iostream>

int main() {
    using kernel::dvd::Execute;
    const std::array<uint8_t, 10> all{0x5a, 0, 0x3f, 0, 0, 0, 0, 0, 20, 0};
    const auto full = Execute(all, 1);
    auto shortAllocation = all;
    shortAllocation[8] = 4;
    const auto truncated = Execute(shortAllocation, 1);
    auto privatePage = all;
    privatePage[2] = 0x3e;
    const auto rejected = Execute(privatePage, 1);
    const auto invalidLength = Execute(std::span(all).first(6), 1);
    const std::array<uint8_t, 6> six{0x1a, 0, 1, 0, 16, 0};
    const auto shortHeader = Execute(six, 1);
    const auto wrongDirection = Execute(six, 0);
    if (full.asc || full.size != 20 || full.data[1] != 18 || full.data[3] != 0x80 ||
        full.data[7] != 0 || full.data[8] != 1 || full.data[9] != 10 ||
        truncated.asc || truncated.size != 4 || truncated.data[1] != 18 ||
        rejected.asc != 0x24 || rejected.size != 0 || invalidLength.asc != 0x24 ||
        shortHeader.asc || shortHeader.size != 16 || shortHeader.data[0] != 15 ||
        shortHeader.data[2] != 0x80 || shortHeader.data[4] != 1 || wrongDirection.asc != 0x24) {
        std::cerr << "Unexpected virtual DVD MODE SENSE result\n";
        return 1;
    }
}
