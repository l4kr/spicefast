#pragma once
#include <cstdint>
#include <string>
#include <vector>

bool ifs_image(const std::wstring &path, const std::string &image, std::vector<uint8_t> &bgra, int &width, int &height);
