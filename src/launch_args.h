#pragma once

#include <string>

bool is_utility_cmdline(const wchar_t *cmdline);
std::wstring instance_lock_name(const std::wstring &spice_path);
