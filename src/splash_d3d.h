#pragma once

#include <windows.h>

#include <cstdint>
#include <vector>

struct IDirect3DDevice9Ex;

void splash_d3d_arm();
bool splash_d3d_attach(IDirect3DDevice9Ex *device, bool multithreaded);
int splash_d3d_heads(SIZE *sizes, int max);
bool splash_d3d_covering(int head);
void splash_d3d_frame(int head, const std::vector<uint32_t> &frame, int w, int h);
void splash_d3d_show(double progress, uint8_t alpha, const wchar_t *text);
void splash_d3d_close();
int splash_d3d_self_presents();
