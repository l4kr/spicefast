#include <windows.h>
#include <iphlpapi.h>
#include <vector>

#include "fixes.h"
#include "ip_table.h"
#include "spicesdk.h"

namespace {

using TableFn = DWORD(WINAPI *)(PMIB_IPADDRTABLE, PULONG, BOOL);
TableFn table_orig = nullptr;
volatile LONG reported = 0;

bool adapter_address(DWORD &addr, DWORD &mask, DWORD &index) {
    ULONG size = 0;
    if (GetAdaptersInfo(nullptr, &size) != ERROR_BUFFER_OVERFLOW || size == 0) return false;
    std::vector<unsigned char> buf(size);
    auto info = reinterpret_cast<PIP_ADAPTER_INFO>(buf.data());
    if (GetAdaptersInfo(info, &size) != ERROR_SUCCESS) return false;
    for (auto a = info; a; a = a->Next) {
        DWORD ip = ip_parse(a->IpAddressList.IpAddress.String);
        if (!ip) continue;
        addr = ip;
        mask = ip_parse(a->IpAddressList.IpMask.String);
        index = a->Index;
        return true;
    }
    return false;
}

DWORD WINAPI table_hook(PMIB_IPADDRTABLE table, PULONG size, BOOL order) {
    DWORD addr, mask, index;
    if (!adapter_address(addr, mask, index)) return table_orig(table, size, order);
    ULONG real_size = 0;
    table_orig(nullptr, &real_size, order);
    std::vector<unsigned char> real(real_size ? real_size : sizeof(MIB_IPADDRTABLE));
    real_size = static_cast<ULONG>(real.size());
    auto real_table = reinterpret_cast<PMIB_IPADDRTABLE>(real.data());
    if (table_orig(real_table, &real_size, order) == NO_ERROR && ip_table_has(real_table, addr)) {
        return table_orig(table, size, order);
    }
    if (InterlockedExchange(&reported, 1) == 0) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "address check: reporting the spoofed adapter address to the game");
    }
    return ip_table_single(table, size, addr, mask, index);
}

bool apply(const Module &game) {
    void **slot = find_iat_slot(game, "IPHLPAPI.DLL", "GetIpAddrTable");
    if (!slot) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "address check: GetIpAddrTable import not found, skipped");
        return false;
    }
    return patch_iat(slot, reinterpret_cast<void *>(&table_hook), reinterpret_cast<void **>(&table_orig));
}

}

Fix fix_gdaddr() { return {"keep the spoofed network address consistent", apply}; }
