#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <cstring>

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
    if (game.rdata) {
        const char *aka_prefix = "AkaNameFontUtility::PreloadAllCharacters";
        Pattern aka_str;
        for (const char *c = aka_prefix; *c; c++) {
            aka_str.bytes.push_back(static_cast<uint8_t>(*c));
            aka_str.mask.push_back(true);
        }
        auto aka_hits = find_all(game.rdata, game.rdata_size, aka_str);
        if (aka_hits.size() == 1 && (aka_hits[0] == game.rdata || aka_hits[0][-1] == 0)) {
            auto arefs = find_rip_refs(game, aka_hits[0]);
            const uint8_t *fn = nullptr;
            size_t flen = 0;
            if (arefs.size() == 1 && function_of(arefs[0], fn, flen)) {
                Pattern call_pat;
                parse_pattern("E8 ?? ?? ?? ?? 4D 8B 0F 4D 85 C9 74", call_pat);
                if (auto at = find_unique(fn, flen, call_pat)) {
                    uint8_t nops[5] = {0x90, 0x90, 0x90, 0x90, 0x90};
                    if (patch_bytes("akaname font preload", at, nops, sizeof(nops)))
                        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "skip akaname font preload: on");
                }
            }
        }
        auto acm = find_cstring(game, "AppealCardMessage Font TextureUsage = %2.2f%%, CharacterMemoryUsage = %2.2f%%");
        auto acm_refs = acm ? find_rip_refs(game, acm) : std::vector<const uint8_t *>{};
        Pattern jle_pat;
        parse_pattern("44 8B EF 39 78 40 0F 8E ?? ?? ?? ??", jle_pat);
        std::vector<const uint8_t *> seen_fns;
        int acm_patched = 0;
        for (auto ref : acm_refs) {
            const uint8_t *acm_fn = nullptr;
            size_t acm_len = 0;
            if (!function_of(ref, acm_fn, acm_len)) continue;
            bool dup = false;
            for (auto sfn : seen_fns) dup |= (sfn == acm_fn);
            if (dup) continue;
            seen_fns.push_back(acm_fn);
            if (auto at = find_unique(acm_fn, acm_len, jle_pat)) {
                int32_t rel = 0;
                std::memcpy(&rel, at + 8, 4);
                int32_t jmp_rel = rel + 1;
                uint8_t jmp[6] = {0xE9, 0, 0, 0, 0, 0x90};
                std::memcpy(jmp + 1, &jmp_rel, 4);
                if (patch_bytes("appeal card font preload", at + 6, jmp, sizeof(jmp))) acm_patched++;
            }
        }
        if (acm_patched > 0) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "skip appeal card font preload: on (%d)", acm_patched);
    }
    return hook("camera", getter, reinterpret_cast<void *>(get_int_hook), reinterpret_cast<void **>(&get_int_orig));
}

Fix fix_camera() { return {"skip camera wait when no camera", apply}; }
