#include "ifs.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstring>

#include "avslz.h"
#include "kbin.h"

static uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

static bool read_all(const std::wstring &path, std::vector<uint8_t> &out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (256ll << 20);
    if (ok) {
        out.resize(size_t(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, out.data(), DWORD(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(f);
    return ok;
}

static std::string escape(const std::string &name) {
    std::string out;
    if (!name.empty() && name[0] >= '0' && name[0] <= '9') out += '_';
    for (char c : name) {
        if (c == '.') out += "_E";
        else if (c == '_') out += "__";
        else out += c;
    }
    return out;
}

static std::string md5_hex(const std::string &text) {
    uint8_t digest[16] = {};
    if (BCryptHash(BCRYPT_MD5_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char *>(text.data())), ULONG(text.size()), digest, 16) != 0)
        return {};
    static const char hex[] = "0123456789abcdef";
    std::string out;
    for (uint8_t b : digest) {
        out += hex[b >> 4];
        out += hex[b & 15];
    }
    return out;
}

static bool file_bytes(const std::vector<uint8_t> &ifs, size_t blob, const KNode &dir, const std::string &name, const uint8_t *&data,
                       size_t &size) {
    const KNode *f = dir.child(escape(name));
    if (!f) f = dir.child(escape(md5_hex(name)));
    if (!f || f->value.size() < 8) return false;
    size_t off = blob + f->u32(0);
    size = f->u32(1);
    if (off + size > ifs.size()) return false;
    data = ifs.data() + off;
    return true;
}

static bool inflate(const uint8_t *in, size_t in_size, std::vector<uint8_t> &out) {
    if (in_size < 8) return false;
    uint32_t want = be32(in), packed = be32(in + 4);
    if (8 + size_t(packed) > in_size) return false;
    out.resize(want);
    AvsLz z;
    avslz_init(z);
    z.io = {out.data(), const_cast<uint8_t *>(in + 8), want, packed};
    avslz_operate(z);
    return z.io.out_size == 0;
}

bool ifs_open(const std::wstring &path, IfsArchive &a) {
    auto &ifs = a.bytes;
    if (!read_all(path, ifs) || ifs.size() < 36 || be32(ifs.data()) != 0x6CAD8F89) return false;
    uint16_t version = uint16_t(ifs[4] << 8 | ifs[5]);
    size_t header = version > 1 ? 36 : 20;
    a.blob = be32(&ifs[16]);
    if (a.blob > ifs.size() || !kbin_parse(ifs.data() + header, a.blob - header, a.manifest)) return false;
    const KNode *tex = a.manifest.child("tex");
    const uint8_t *list_data;
    size_t list_size;
    if (!tex || !file_bytes(ifs, a.blob, *tex, "texturelist.xml", list_data, list_size) || !kbin_parse(list_data, list_size, a.list)) return false;
    a.compressed = a.list.attrs.count("compress") && a.list.attrs.at("compress") == "avslz";
    return true;
}

bool ifs_get(const IfsArchive &a, const std::string &image, std::vector<uint8_t> &bgra, int &width, int &height) {
    const auto &ifs = a.bytes;
    const KNode *tex = a.manifest.child("tex");
    if (!tex) return false;
    for (auto &texture : a.list.children) {
        if (texture.name != "texture") continue;
        auto fmt = texture.attrs.find("format");
        auto tname = texture.attrs.find("name");
        const KNode *size = texture.child("size");
        if (fmt == texture.attrs.end() || tname == texture.attrs.end() || !size || fmt->second != "argb8888rev") continue;
        for (auto &img : texture.children) {
            if (img.name != "image" || !img.attrs.count("name") || img.attrs.at("name") != image) continue;
            const KNode *rect = img.child("imgrect");
            if (!rect || rect->value.size() < 8) return false;
            int tw = size->u16(0), th = size->u16(1);
            int x1 = rect->u16(0) / 2, x2 = rect->u16(1) / 2, y1 = rect->u16(2) / 2, y2 = rect->u16(3) / 2;
            if (x2 <= x1 || y2 <= y1 || x2 > tw || y2 > th) return false;
            width = x2 - x1;
            height = y2 - y1;
            size_t want = size_t(width) * height * 4;
            const uint8_t *raw;
            size_t raw_size;
            std::vector<uint8_t> pixels;
            auto load = [&](const std::string &name) {
                if (!file_bytes(ifs, a.blob, *tex, name, raw, raw_size)) return false;
                if (a.compressed) return inflate(raw, raw_size, pixels);
                pixels.assign(raw, raw + raw_size);
                return true;
            };
            if (load(image) && pixels.size() == want) {
                bgra = std::move(pixels);
                return true;
            }
            if (!load(tname->second) || pixels.size() < size_t(tw) * th * 4) return false;
            bgra.resize(want);
            for (int y = 0; y < height; y++)
                std::memcpy(&bgra[size_t(y) * width * 4], &pixels[(size_t(y + y1) * tw + x1) * 4], size_t(width) * 4);
            return true;
        }
    }
    return false;
}

bool ifs_image(const std::wstring &path, const std::string &image, std::vector<uint8_t> &bgra, int &width, int &height) {
    IfsArchive a;
    return ifs_open(path, a) && ifs_get(a, image, bgra, width, height);
}
