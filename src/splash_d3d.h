#pragma once

#include <windows.h>

#include <cstdint>
#include <vector>

struct IDirect3DDevice9;
struct IDirect3DDevice9Ex;
struct IDirect3DSwapChain9;

struct PresentObserver {
    void (*on_device)(IDirect3DDevice9 *dev) = nullptr;
    void (*on_present)(IDirect3DDevice9 *dev, IDirect3DSwapChain9 *chain, double enter_s, double exit_s, HRESULT hr) = nullptr;
};

void splash_d3d_arm();
void splash_d3d_warm_driver();
bool splash_d3d_finish_warm_up(DWORD limit_ms);
void splash_d3d_throttle_present(bool on);
bool splash_d3d_warm_holding();
void splash_d3d_shrink_large(bool on);
void splash_d3d_set_observer(const PresentObserver &observer);
void splash_d3d_set_observing(bool on);
bool splash_d3d_attach(IDirect3DDevice9Ex *device, bool multithreaded);
int splash_d3d_heads(SIZE *sizes, int max);
bool splash_d3d_covering(int head);
void splash_d3d_frame(int head, const std::vector<uint32_t> &frame, int w, int h);
void splash_d3d_show(double progress, uint8_t alpha, const wchar_t *text);
void splash_d3d_close();
int splash_d3d_self_presents();
