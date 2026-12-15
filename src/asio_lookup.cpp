#include "asio_lookup.h"

#include <cstring>

int asio_lookup(HKEY clsids, const char *clsid, char *name, DWORD size) {
    size_t len = clsid ? std::strlen(clsid) : 0;
    if (len == 0 || len >= 256 || len + 1 > size) return asio_unsure;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = static_cast<unsigned char>(clsid[i]);
        if (c <= 0x20 || c >= 0x7F || c == '\\') return asio_unsure;
    }
    HKEY key = nullptr;
    LONG e = RegOpenKeyExA(clsids, clsid, 0, KEY_READ, &key);
    if (e == ERROR_FILE_NOT_FOUND) return asio_missing;
    if (e != ERROR_SUCCESS) return asio_unsure;
    RegCloseKey(key);
    std::memcpy(name, clsid, len + 1);
    return asio_found;
}
