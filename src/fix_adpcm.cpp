#include <windows.h>
#include <mmreg.h>
#include <msacm.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "adpcm.h"
#include "fixes.h"
#include "spicesdk.h"

using OpenFn = MMRESULT(WINAPI *)(LPHACMSTREAM, HACMDRIVER, LPWAVEFORMATEX, LPWAVEFORMATEX, LPWAVEFILTER, DWORD_PTR, DWORD_PTR, DWORD);
using SizeFn = MMRESULT(WINAPI *)(HACMSTREAM, DWORD, LPDWORD, DWORD);
using PrepFn = MMRESULT(WINAPI *)(HACMSTREAM, LPACMSTREAMHEADER, DWORD);
using ConvFn = MMRESULT(WINAPI *)(HACMSTREAM, LPACMSTREAMHEADER, DWORD);
using UnprepFn = MMRESULT(WINAPI *)(HACMSTREAM, LPACMSTREAMHEADER, DWORD);
using CloseFn = MMRESULT(WINAPI *)(HACMSTREAM, DWORD);
using SuggestFn = MMRESULT(WINAPI *)(HACMDRIVER, LPWAVEFORMATEX, LPWAVEFORMATEX, DWORD, DWORD);

static OpenFn open_orig;
static SizeFn size_orig;
static PrepFn prep_orig;
static ConvFn conv_orig;
static UnprepFn unprep_orig;
static CloseFn close_orig;
static SuggestFn suggest_orig;

struct FastStream {
    AdpcmFormat fmt;
    std::vector<uint8_t> src_wfx;
    WAVEFORMATEX dst_wfx{};
    DWORD open_flags = 0;
    HACMSTREAM real = nullptr;
};

static std::mutex lock;
static std::unordered_map<HACMSTREAM, std::unique_ptr<FastStream>> streams;
static bool verify = false;
static std::atomic<long> opened{0}, converted{0}, fallback{0}, verified{0}, differed{0};
static std::atomic<long long> bytes_out{0}, decode_ticks{0};

static FastStream *lookup(HACMSTREAM has) {
    std::lock_guard<std::mutex> g(lock);
    auto it = streams.find(has);
    return it == streams.end() ? nullptr : it->second.get();
}

static HACMSTREAM ensure_real(FastStream *fs) {
    if (fs->real) return fs->real;
    HACMSTREAM s = nullptr;
    if (open_orig(&s, nullptr, reinterpret_cast<LPWAVEFORMATEX>(fs->src_wfx.data()), &fs->dst_wfx, nullptr, 0, 0, fs->open_flags) == 0)
        fs->real = s;
    return fs->real;
}

static MMRESULT WINAPI suggest_hook(HACMDRIVER had, LPWAVEFORMATEX src, LPWAVEFORMATEX dst, DWORD cb_dst, DWORD flags) {
    AdpcmFormat fmt{};
    const DWORD known = ACM_FORMATSUGGESTF_WFORMATTAG | ACM_FORMATSUGGESTF_NCHANNELS | ACM_FORMATSUGGESTF_NSAMPLESPERSEC | ACM_FORMATSUGGESTF_WBITSPERSAMPLE;
    if (!had && dst && cb_dst >= sizeof(WAVEFORMATEX) && (flags & ~known) == 0 && adpcm_parse_format(src, fmt)) {
        bool ok = (!(flags & ACM_FORMATSUGGESTF_WFORMATTAG) || dst->wFormatTag == WAVE_FORMAT_PCM) &&
                  (!(flags & ACM_FORMATSUGGESTF_NCHANNELS) || dst->nChannels == fmt.channels) &&
                  (!(flags & ACM_FORMATSUGGESTF_NSAMPLESPERSEC) || dst->nSamplesPerSec == fmt.sample_rate) &&
                  (!(flags & ACM_FORMATSUGGESTF_WBITSPERSAMPLE) || dst->wBitsPerSample == 16);
        if (ok) {
            WAVEFORMATEX out{};
            out.wFormatTag = WAVE_FORMAT_PCM;
            out.nChannels = fmt.channels;
            out.nSamplesPerSec = fmt.sample_rate;
            out.wBitsPerSample = 16;
            out.nBlockAlign = uint16_t(fmt.channels * 2);
            out.nAvgBytesPerSec = fmt.sample_rate * out.nBlockAlign;
            out.cbSize = 0;
            if (verify) {
                WAVEFORMATEX ref = *dst;
                MMRESULT mr = suggest_orig(had, src, &ref, sizeof(ref), flags);
                if (mr != 0 || std::memcmp(&ref, &out, sizeof(WAVEFORMATEX)) != 0) {
                    differed++;
                    fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "adpcm suggest verify differed (mr=%u)", mr);
                } else {
                    verified++;
                }
            }
            *dst = out;
            return 0;
        }
    }
    return suggest_orig(had, src, dst, cb_dst, flags);
}

static MMRESULT WINAPI open_hook(LPHACMSTREAM phas, HACMDRIVER had, LPWAVEFORMATEX src, LPWAVEFORMATEX dst, LPWAVEFILTER fltr, DWORD_PTR cb, DWORD_PTR inst, DWORD flags) {
    AdpcmFormat fmt{};
    if (!had && !fltr && cb == 0 && (flags & ~(ACM_STREAMOPENF_NONREALTIME | ACM_STREAMOPENF_QUERY)) == 0 &&
        adpcm_parse_format(src, fmt) && adpcm_pcm_compatible(fmt, dst)) {
        if (flags & ACM_STREAMOPENF_QUERY) return 0;
        if (!phas) return MMSYSERR_INVALPARAM;
        auto fs = std::make_unique<FastStream>();
        fs->fmt = std::move(fmt);
        size_t src_sz = sizeof(WAVEFORMATEX) + src->cbSize;
        fs->src_wfx.assign(reinterpret_cast<const uint8_t *>(src), reinterpret_cast<const uint8_t *>(src) + src_sz);
        fs->dst_wfx = *dst;
        fs->open_flags = flags;
        if (verify) ensure_real(fs.get());
        HACMSTREAM handle = reinterpret_cast<HACMSTREAM>(fs.get());
        {
            std::lock_guard<std::mutex> g(lock);
            streams.emplace(handle, std::move(fs));
        }
        *phas = handle;
        opened++;
        return 0;
    }
    return open_orig(phas, had, src, dst, fltr, cb, inst, flags);
}

static MMRESULT WINAPI size_hook(HACMSTREAM has, DWORD cb_in, LPDWORD pdw_out, DWORD flags) {
    FastStream *fs = lookup(has);
    if (!fs) return size_orig(has, cb_in, pdw_out, flags);
    if (!pdw_out || cb_in == 0) {
        if (pdw_out) *pdw_out = 0;
        return MMSYSERR_INVALPARAM;
    }
    DWORD kind = flags & ACM_STREAMSIZEF_QUERYMASK;
    uint32_t out = 0;
    MMRESULT mr = 0;
    if (kind == ACM_STREAMSIZEF_SOURCE) {
        out = adpcm_dst_size(fs->fmt, cb_in);
        mr = out ? 0 : ACMERR_NOTPOSSIBLE;
    } else if (kind == ACM_STREAMSIZEF_DESTINATION) {
        out = adpcm_src_size(fs->fmt, cb_in);
        mr = out ? 0 : ACMERR_NOTPOSSIBLE;
    } else {
        HACMSTREAM r = ensure_real(fs);
        return r ? size_orig(r, cb_in, pdw_out, flags) : ACMERR_NOTPOSSIBLE;
    }
    if (verify && fs->real) {
        DWORD ref = 0;
        MMRESULT rmr = size_orig(fs->real, cb_in, &ref, flags);
        if (rmr != mr || ref != out) {
            differed++;
            fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "adpcm size verify differed: in=%lu flags=%lu mr=%u/%u out=%u/%lu", cb_in, flags, mr, rmr, out, ref);
        } else {
            verified++;
        }
    }
    *pdw_out = out;
    return mr;
}

static MMRESULT WINAPI prep_hook(HACMSTREAM has, LPACMSTREAMHEADER hdr, DWORD flags) {
    FastStream *fs = lookup(has);
    if (!fs) return prep_orig(has, hdr, flags);
    if (!hdr) return MMSYSERR_INVALPARAM;
    hdr->fdwStatus |= ACMSTREAMHEADER_STATUSF_PREPARED;
    hdr->fdwStatus &= ~ACMSTREAMHEADER_STATUSF_INQUEUE;
    return 0;
}

static MMRESULT WINAPI conv_hook(HACMSTREAM has, LPACMSTREAMHEADER hdr, DWORD flags) {
    FastStream *fs = lookup(has);
    if (!fs) return conv_orig(has, hdr, flags);
    if (!hdr || !hdr->pbSrc || !hdr->pbDst) return MMSYSERR_INVALPARAM;
    const DWORD ok_flags = ACM_STREAMCONVERTF_BLOCKALIGN | ACM_STREAMCONVERTF_START | ACM_STREAMCONVERTF_END;
    bool aligned = (flags & ACM_STREAMCONVERTF_BLOCKALIGN) != 0 || (hdr->cbSrcLength % fs->fmt.block_align) == 0;
    if ((flags & ~ok_flags) == 0 && aligned) {
        uint32_t su = 0, du = 0;
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        bool ok = adpcm_decode(fs->fmt, hdr->pbSrc, hdr->cbSrcLength, hdr->pbDst, hdr->cbDstLength, su, du);
        QueryPerformanceCounter(&t1);
        if (ok) {
            decode_ticks.fetch_add(t1.QuadPart - t0.QuadPart, std::memory_order_relaxed);
            hdr->cbSrcLengthUsed = su;
            hdr->cbDstLengthUsed = du;
            converted++;
            bytes_out += du;
            if (verify && fs->real) {
                std::vector<uint8_t> ref_buf(hdr->cbDstLength, 0);
                ACMSTREAMHEADER rh{};
                rh.cbStruct = sizeof(rh);
                rh.pbSrc = hdr->pbSrc;
                rh.cbSrcLength = hdr->cbSrcLength;
                rh.pbDst = ref_buf.data();
                rh.cbDstLength = hdr->cbDstLength;
                MMRESULT r1 = prep_orig(fs->real, &rh, 0);
                MMRESULT r2 = r1 == 0 ? conv_orig(fs->real, &rh, flags) : r1;
                if (r1 == 0) unprep_orig(fs->real, &rh, 0);
                bool same = r2 == 0 && rh.cbSrcLengthUsed == su && rh.cbDstLengthUsed == du &&
                            (du == 0 || std::memcmp(ref_buf.data(), hdr->pbDst, du) == 0);
                (same ? verified : differed)++;
                if (!same)
                    fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "adpcm convert verify differed: mr=%u su=%u/%lu du=%u/%lu", r2, su, rh.cbSrcLengthUsed, du, rh.cbDstLengthUsed);
            }
            return 0;
        }
    }
    fallback++;
    HACMSTREAM r = ensure_real(fs);
    if (!r) return ACMERR_NOTPOSSIBLE;
    ACMSTREAMHEADER rh{};
    rh.cbStruct = sizeof(rh);
    rh.pbSrc = hdr->pbSrc;
    rh.cbSrcLength = hdr->cbSrcLength;
    rh.pbDst = hdr->pbDst;
    rh.cbDstLength = hdr->cbDstLength;
    MMRESULT mr = prep_orig(r, &rh, 0);
    if (mr == 0) {
        mr = conv_orig(r, &rh, flags);
        unprep_orig(r, &rh, 0);
    }
    hdr->cbSrcLengthUsed = rh.cbSrcLengthUsed;
    hdr->cbDstLengthUsed = rh.cbDstLengthUsed;
    return mr;
}

static MMRESULT WINAPI unprep_hook(HACMSTREAM has, LPACMSTREAMHEADER hdr, DWORD flags) {
    FastStream *fs = lookup(has);
    if (!fs) return unprep_orig(has, hdr, flags);
    if (!hdr) return MMSYSERR_INVALPARAM;
    hdr->fdwStatus &= ~ACMSTREAMHEADER_STATUSF_PREPARED;
    return 0;
}

static MMRESULT WINAPI close_hook(HACMSTREAM has, DWORD flags) {
    std::unique_ptr<FastStream> fs;
    {
        std::lock_guard<std::mutex> g(lock);
        auto it = streams.find(has);
        if (it != streams.end()) {
            fs = std::move(it->second);
            streams.erase(it);
        }
    }
    if (!fs) return close_orig(has, flags);
    if (fs->real) close_orig(fs->real, flags);
    return 0;
}

void adpcm_report() {
    if (opened.load() == 0) return;
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    double ms = f.QuadPart ? double(decode_ticks.load()) * 1000.0 / f.QuadPart : 0.0;
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "adpcm: %ld streams, %ld decoded (%.1f MB in %.1f ms), %ld fallback, %ld verified, %ld differed",
           opened.load(), converted.load(), bytes_out.load() / 1048576.0, ms, fallback.load(), verified.load(), differed.load());
}

static bool apply(const Module &game) {
    void **s_open = find_iat_slot(game, "MSACM32.dll", "acmStreamOpen");
    void **s_size = find_iat_slot(game, "MSACM32.dll", "acmStreamSize");
    void **s_prep = find_iat_slot(game, "MSACM32.dll", "acmStreamPrepareHeader");
    void **s_conv = find_iat_slot(game, "MSACM32.dll", "acmStreamConvert");
    void **s_unprep = find_iat_slot(game, "MSACM32.dll", "acmStreamUnprepareHeader");
    void **s_close = find_iat_slot(game, "MSACM32.dll", "acmStreamClose");
    void **s_suggest = find_iat_slot(game, "MSACM32.dll", "acmFormatSuggest");
    if (!s_open || !s_size || !s_prep || !s_conv || !s_unprep || !s_close) return hook("adpcm decoder", nullptr, nullptr, nullptr);
    verify = GetFileAttributesW((cache_dir() + L"verify-adpcm").c_str()) != INVALID_FILE_ATTRIBUTES;
    return patch_iat(s_size, reinterpret_cast<void *>(size_hook), reinterpret_cast<void **>(&size_orig)) &&
           patch_iat(s_prep, reinterpret_cast<void *>(prep_hook), reinterpret_cast<void **>(&prep_orig)) &&
           patch_iat(s_conv, reinterpret_cast<void *>(conv_hook), reinterpret_cast<void **>(&conv_orig)) &&
           patch_iat(s_unprep, reinterpret_cast<void *>(unprep_hook), reinterpret_cast<void **>(&unprep_orig)) &&
           patch_iat(s_close, reinterpret_cast<void *>(close_hook), reinterpret_cast<void **>(&close_orig)) &&
           (!s_suggest || patch_iat(s_suggest, reinterpret_cast<void *>(suggest_hook), reinterpret_cast<void **>(&suggest_orig))) &&
           patch_iat(s_open, reinterpret_cast<void *>(open_hook), reinterpret_cast<void **>(&open_orig));
}

Fix fix_adpcm() { return {"decode ADPCM audio directly", apply}; }
