#pragma once

#include <cstdint>

struct PPCContext;

namespace wrathfall::xenon {
void InvokeGuest(PPCContext& ctx, uint8_t* base, uint32_t address);
uint64_t ReadGuestTimeBase();
uint32_t ReadDeviceRegister(uint32_t address);
void WriteDeviceRegister(uint32_t address, uint32_t value);

inline bool IsDeviceRegister(uint32_t address) {
    const auto bank = address & 0xFFFF0000u;
    return bank == 0x7FC80000u || bank == 0x7FEA0000u;
}

inline uint32_t ReadGuestWord(uint8_t* base, uint32_t address) {
    if (IsDeviceRegister(address)) return ReadDeviceRegister(address);
    return __builtin_bswap32(*reinterpret_cast<volatile uint32_t*>(base + address));
}

inline void WriteGuestWord(uint8_t* base, uint32_t address, uint32_t value) {
    if (IsDeviceRegister(address)) {
        WriteDeviceRegister(address, value);
    } else {
        *reinterpret_cast<volatile uint32_t*>(base + address) = __builtin_bswap32(value);
    }
}
}

#define PPC_CALL_INDIRECT_FUNC(address) ::wrathfall::xenon::InvokeGuest(ctx, base, (address))
#define PPC_READ_TIME_BASE() ::wrathfall::xenon::ReadGuestTimeBase()

#undef PPC_LOAD_U32
#undef PPC_STORE_U32
#define PPC_LOAD_U32(address) ::wrathfall::xenon::ReadGuestWord(base, (address))
#define PPC_STORE_U32(address, value) ::wrathfall::xenon::WriteGuestWord(base, (address), (value))
