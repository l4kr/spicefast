#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "kbin.h"

struct IfsArchive {
    std::vector<uint8_t> bytes;
    size_t blob = 0;
    KNode manifest, list;
    bool compressed = false;
};

bool ifs_open(const std::wstring &path, IfsArchive &ifs);
bool ifs_get(const IfsArchive &ifs, const std::string &image, std::vector<uint8_t> &bgra, int &width, int &height);
bool ifs_image(const std::wstring &path, const std::string &image, std::vector<uint8_t> &bgra, int &width, int &height);
