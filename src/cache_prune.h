#pragma once

#include <set>
#include <string>

size_t prune_dir(const std::wstring &dir, const std::wstring &ext, const std::set<std::wstring> &keep);
