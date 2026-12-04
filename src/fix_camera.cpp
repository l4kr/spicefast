#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>

#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using GetIntFn = int(__fastcall *)(void *config, const char *key, int fallback);
using EnumFn = HRESULT(WINAPI *)(IMFAttributes *, IMFActivate ***, UINT32 *);

static GetIntFn get_int_orig = nullptr;
static const char *disable_camera_key = nullptr;
static const char *font_preload_key = nullptr;
static void **enum_slot = nullptr;

static bool no_camera_now() {
    auto game_enum = reinterpret_cast<EnumFn>(*enum_slot);
    IMFAttributes *attr = nullptr;
    bool none = false;
    if (SUCCEEDED(MFCreateAttributes(&attr, 1)) &&
        SUCCEEDED(attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) {
        IMFActivate **devices = nullptr;
        UINT32 n = 0;
        if (SUCCEEDED(game_enum(attr, &devices, &n))) {
            none = n == 0;
            for (UINT32 i = 0; i < n; i++) devices[i]->Release();
            if (devices) CoTaskMemFree(devices);
        }
    }
    if (attr) attr->Release();
    return none;
}

static int __fastcall get_int_hook(void *config, const char *key, int fallback) {
    if (key == font_preload_key) return 0;
    int value = get_int_orig(config, key, fallback);
    if (key != disable_camera_key || value != 0) return value;
    DWORD err = GetLastError();
    bool none = no_camera_now();
    SetLastError(err);
    return none ? 1 : value;
}

static bool apply(const Module &game) {
    disable_camera_key = reinterpret_cast<const char *>(find_cstring(game, "debug_env/DISABLE_CAMERA"));
    if (!disable_camera_key) return hook("camera", nullptr, nullptr, nullptr);
    Pattern site;
    parse_pattern("E8 ?? ?? ?? ?? 45 33 C0 48 8D 15 ?? ?? ?? ?? 48 8B C8 E8", site);
    const uint8_t *getter = nullptr;
    int sites = 0;
    for (auto ref : find_rip_refs(game, reinterpret_cast<const uint8_t *>(disable_camera_key))) {
        auto start = ref - 8;
        if (!in_text(game, start, 23)) continue;
        if (find_all(start, 19, site).size() != 1) continue;
        auto target = rel32_target(start + 18, 1, 5);
        if (!in_text(game, target, 16)) return hook("camera", nullptr, nullptr, nullptr);
        if (getter && getter != target) return hook("camera", nullptr, nullptr, nullptr);
        getter = target;
        sites++;
    }
    if (sites < 2) return hook("camera", nullptr, nullptr, nullptr);
    for (auto dll : {"MF.dll", "MFReadWrite.dll", "MFPlat.DLL"}) {
        if (!enum_slot) enum_slot = find_iat_slot(game, dll, "MFEnumDeviceSources");
    }
    if (!enum_slot) return hook("camera", nullptr, nullptr, nullptr);
    auto font = find_cstring(game, "debug_env/MUSIC_FONT_PRELOAD");
    for (auto ref : find_rip_refs(game, font)) {
        if (in_text(game, ref, 15) && ref[7] == 0x48 && ref[8] == 0x8B && ref[9] == 0xC8 && ref[10] == 0xE8 &&
            rel32_target(ref + 10, 1, 5) == getter) {
            font_preload_key = reinterpret_cast<const char *>(font);
        }
    }
    if (font_preload_key) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "skip music font preload: on");
    return hook("camera", getter, reinterpret_cast<void *>(get_int_hook), reinterpret_cast<void **>(&get_int_orig));
}

Fix fix_camera() { return {"skip camera wait when no camera", apply}; }
