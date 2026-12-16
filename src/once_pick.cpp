#include "once_pick.h"

#include <cstring>

void write_once_pick(uint8_t *stub, const void *first, const void *later, const void *resume) {
    const size_t flag_at = 56;
    uint8_t code[50] = {
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0x80, 0x3D, 0, 0, 0, 0, 0x00,
        0x74, 0x11,
        0xC6, 0x05, 0, 0, 0, 0, 0x00,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0x25, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0,
    };
    int32_t test_disp = int32_t(flag_at - 17), clear_disp = int32_t(flag_at - 26);
    std::memcpy(code + 2, &later, 8);
    std::memcpy(code + 12, &test_disp, 4);
    std::memcpy(code + 21, &clear_disp, 4);
    std::memcpy(code + 28, &first, 8);
    std::memcpy(code + 42, &resume, 8);
    std::memcpy(stub, code, sizeof(code));
    std::memset(stub + sizeof(code), 0xCC, flag_at - sizeof(code));
    stub[flag_at] = 1;
}
