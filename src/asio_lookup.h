#pragma once
#include <windows.h>

enum { asio_found = 0, asio_missing = 1, asio_unsure = 2 };

int asio_lookup(HKEY clsids, const char *clsid, char *name, DWORD size);
