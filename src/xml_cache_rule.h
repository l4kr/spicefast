#pragma once

#include <cstdint>
#include <cstring>

inline bool big_xml_dir(const char *path) {
    if (*path == '/') path++;
    return std::strncmp(path, "data/others/", 12) == 0 || std::strncmp(path, "data/product/xml/", 17) == 0;
}

inline uint32_t big_xml_min_size(const char *path) {
    if (*path == '/') path++;
    return std::strncmp(path, "data/product/xml/", 17) == 0 ? 512u << 10 : 1u << 20;
}
