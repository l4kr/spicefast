#pragma once
#include <windows.h>
#include <iphlpapi.h>

DWORD ip_parse(const char *text);
bool ip_table_has(const MIB_IPADDRTABLE *table, DWORD addr);
DWORD ip_table_single(PMIB_IPADDRTABLE out, PULONG size, DWORD addr, DWORD mask, DWORD index);
