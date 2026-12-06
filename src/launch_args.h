#pragma once

#include <string>

std::wstring hook_arg(const std::wstring &dll, const std::wstring &spice_dir);
bool is_utility_launch(int argc, const wchar_t *const *argv, int first);
bool is_utility_cmdline(const wchar_t *cmdline);
std::wstring instance_lock_name(const std::wstring &spice_path);
