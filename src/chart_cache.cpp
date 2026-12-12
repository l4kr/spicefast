#include "chart_cache.h"

#include <windows.h>

#include <cstring>

namespace {

const uint32_t kMagic = 0x43544843;
const uint32_t kVersion = 1;

struct Header {
    uint32_t magic, version;
    uint64_t build;
    uint32_t entry, count;
};

uint64_t mix(uint64_t h, const void *data, size_t n) {
    auto p = static_cast<const uint8_t *>(data);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

const uint64_t kSeed = 0xCBF29CE484222325ull;

}

uint64_t chart_key(uint64_t build, const uint8_t *song, size_t song_len, const ChartStat *stats, size_t n) {
    uint64_t h = mix(kSeed, &build, sizeof(build));
    h = mix(h, &song_len, sizeof(song_len));
    h = mix(h, song, song_len);
    for (size_t i = 0; i < n; i++) {
        h = mix(h, &stats[i].rc, sizeof(stats[i].rc));
        h = mix(h, &stats[i].size, sizeof(stats[i].size));
        h = mix(h, &stats[i].mtime, sizeof(stats[i].mtime));
    }
    return h;
}

ChartCache::ChartCache(size_t entry_size, size_t cap) : entry_(entry_size), cap_(cap) {}

size_t ChartCache::load(const std::string &file, uint64_t build) {
    Header h{};
    if (file.size() < sizeof(h) + 8) return 0;
    std::memcpy(&h, file.data(), sizeof(h));
    if (h.magic != kMagic || h.version != kVersion || h.build != build || h.entry != entry_ || h.count > cap_) return 0;
    size_t body = size_t(h.count) * (8 + entry_);
    if (file.size() != sizeof(h) + body + 8) return 0;
    uint64_t sum;
    std::memcpy(&sum, file.data() + sizeof(h) + body, 8);
    if (mix(kSeed, file.data(), sizeof(h) + body) != sum) return 0;
    const char *p = file.data() + sizeof(h);
    for (uint32_t i = 0; i < h.count; i++, p += 8 + entry_) {
        uint64_t key;
        std::memcpy(&key, p, 8);
        entries_[key].assign(p + 8, p + 8 + entry_);
    }
    loaded_ = entries_.size();
    return loaded_;
}

const uint8_t *ChartCache::find(uint64_t key) {
    auto it = entries_.find(key);
    if (it == entries_.end()) return nullptr;
    used_.insert(key);
    return it->second.data();
}

void ChartCache::put(uint64_t key, const uint8_t *data) {
    if (entries_.size() >= cap_ && !entries_.count(key)) return;
    entries_[key].assign(data, data + entry_);
    used_.insert(key);
    added_ = true;
}

bool ChartCache::dirty() const { return added_ || used_.size() != loaded_; }

size_t ChartCache::size() const { return entries_.size(); }

std::string ChartCache::save(uint64_t build) const {
    Header h{kMagic, kVersion, build, uint32_t(entry_), uint32_t(used_.size())};
    std::string out(reinterpret_cast<const char *>(&h), sizeof(h));
    out.reserve(sizeof(h) + used_.size() * (8 + entry_) + 8);
    for (uint64_t key : used_) {
        out.append(reinterpret_cast<const char *>(&key), 8);
        auto &data = entries_.at(key);
        out.append(reinterpret_cast<const char *>(data.data()), data.size());
    }
    uint64_t sum = mix(kSeed, out.data(), out.size());
    out.append(reinterpret_cast<const char *>(&sum), 8);
    return out;
}

namespace {

std::wstring upper(std::wstring s) {
    for (auto &c : s) c = wchar_t(towupper(c));
    return s;
}

struct NtName {
    USHORT Length, MaximumLength;
    PWSTR Buffer;
};

struct NtAttributes {
    ULONG Length;
    HANDLE RootDirectory;
    NtName *ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor, SecurityQualityOfService;
};

struct NtOpenInfo {
    LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime, AllocationSize, EndOfFile;
    ULONG FileAttributes;
};

using QueryFull = LONG(WINAPI *)(NtAttributes *, NtOpenInfo *);

uint64_t current(const std::wstring &path) {
    static auto query = reinterpret_cast<QueryFull>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryFullAttributesFile"));
    if (!query) return 0;
    std::wstring full = L"\\??\\" + path;
    if (full.size() * sizeof(wchar_t) >= 0xfffe) return 0;
    NtName name{USHORT(full.size() * sizeof(wchar_t)), USHORT(full.size() * sizeof(wchar_t)), full.data()};
    NtAttributes attrs{sizeof(NtAttributes), nullptr, &name, 0x40, nullptr, nullptr};
    NtOpenInfo info{};
    if (query(&attrs, &info) < 0) return 0;
    return uint64_t(info.ChangeTime.QuadPart) | 1;
}

}

std::unordered_set<std::wstring> *ChangeIndex::list(const std::wstring &sub) {
    auto key = upper(sub);
    auto it = folders_.find(key);
    if (it != folders_.end()) return it->second.get();
    auto &slot = folders_[key];
    HANDLE dir = CreateFileW((dir_ + sub).c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (dir == INVALID_HANDLE_VALUE) return nullptr;
    auto names = std::make_unique<std::unordered_set<std::wstring>>();
    std::vector<uint8_t> buf(256 * 1024);
    bool ok = true;
    for (auto cls = FileFullDirectoryRestartInfo;; cls = FileFullDirectoryInfo) {
        if (!GetFileInformationByHandleEx(dir, cls, buf.data(), DWORD(buf.size()))) {
            ok = GetLastError() == ERROR_NO_MORE_FILES;
            break;
        }
        for (size_t at = 0;;) {
            auto e = reinterpret_cast<const FILE_FULL_DIR_INFO *>(buf.data() + at);
            std::wstring name(e->FileName, e->FileNameLength / sizeof(wchar_t));
            if (name != L"." && name != L"..") names->insert(upper(name));
            if (!e->NextEntryOffset) break;
            at += e->NextEntryOffset;
        }
    }
    CloseHandle(dir);
    if (!ok) return nullptr;
    slot = std::move(names);
    return slot.get();
}

std::vector<int> sound_ids(const std::vector<std::wstring> &names) {
    std::set<int> ids;
    for (auto &n : names) {
        if (n.size() < 5) continue;
        bool digits = true;
        int id = 0;
        for (int i = 0; i < 5 && digits; i++) {
            digits = n[i] >= L'0' && n[i] <= L'9';
            id = id * 10 + (n[i] - L'0');
        }
        if (digits && (n.size() == 5 || n[5] == L'.' || n[5] == L'-')) ids.insert(id);
    }
    return std::vector<int>(ids.begin(), ids.end());
}

std::vector<std::wstring> ChangeIndex::names() {
    auto top = list(L"");
    return top ? std::vector<std::wstring>(top->begin(), top->end()) : std::vector<std::wstring>();
}

bool ChangeIndex::load(const std::wstring &dir) {
    dir_ = dir;
    folders_.clear();
    return list(L"") != nullptr;
}

uint64_t ChangeIndex::change(const std::wstring &name) {
    auto cut = name.rfind(L'\\');
    std::wstring sub = cut == std::wstring::npos ? L"" : name.substr(0, cut);
    std::wstring leaf = cut == std::wstring::npos ? name : name.substr(cut + 1);
    if (!sub.empty()) {
        auto top = list(L"");
        if (!top || !top->count(upper(sub))) return 0;
    }
    auto files = list(sub);
    if (!files) return 0;
    if (!files->count(upper(leaf))) return 0;
    return current(dir_ + name);
}
