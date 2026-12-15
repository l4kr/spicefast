#include "ip_table.h"

bool ip_table_has(const MIB_IPADDRTABLE *table, DWORD addr) {
    for (DWORD i = 0; i < table->dwNumEntries; i++) {
        if (table->table[i].dwAddr == addr) return true;
    }
    return false;
}

DWORD ip_table_single(PMIB_IPADDRTABLE out, PULONG size, DWORD addr, DWORD mask, DWORD index) {
    if (!size) return ERROR_INVALID_PARAMETER;
    const ULONG need = sizeof(DWORD) + sizeof(MIB_IPADDRROW);
    if (!out || *size < need) {
        *size = need;
        return ERROR_INSUFFICIENT_BUFFER;
    }
    out->dwNumEntries = 1;
    MIB_IPADDRROW &row = out->table[0];
    row = {};
    row.dwAddr = addr;
    row.dwMask = mask;
    row.dwIndex = index;
    row.dwBCastAddr = 1;
    row.dwReasmSize = 65535;
    row.wType = MIB_IPADDR_PRIMARY;
    *size = need;
    return NO_ERROR;
}

DWORD ip_parse(const char *text) {
    DWORD out = 0;
    int part = 0;
    const char *c = text;
    for (; part < 4; part++) {
        if (*c < '0' || *c > '9') return 0;
        unsigned v = 0;
        int digits = 0;
        while (*c >= '0' && *c <= '9') {
            v = v * 10 + unsigned(*c++ - '0');
            if (++digits > 3 || v > 255) return 0;
        }
        out |= DWORD(v) << (8 * part);
        if (part < 3) {
            if (*c != '.') return 0;
            c++;
        }
    }
    return *c == 0 ? out : 0;
}
