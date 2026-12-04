#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "../src/boot_timing.h"
#include "../src/cache_prune.h"
#include "../src/eventlog_cache.h"
#include "../src/launch_args.h"
#include "../src/s3p.h"

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

struct FakeLog {
    std::vector<std::vector<uint8_t>> records;
    size_t next = 0;
    int calls = 0;
};
static FakeLog fake;

static std::vector<uint8_t> make_record(DWORD number, DWORD length) {
    std::vector<uint8_t> r(length, static_cast<uint8_t>(number));
    auto rec = reinterpret_cast<EVENTLOGRECORD *>(r.data());
    rec->Length = length;
    rec->Reserved = 0x654c664c;
    rec->RecordNumber = number;
    return r;
}

static BOOL WINAPI fake_read(HANDLE, DWORD, DWORD, LPVOID buf, DWORD n, DWORD *got, DWORD *need) {
    fake.calls++;
    if (fake.next >= fake.records.size()) {
        *got = 0;
        SetLastError(ERROR_HANDLE_EOF);
        return FALSE;
    }
    DWORD total = 0;
    while (fake.next < fake.records.size() && total + fake.records[fake.next].size() <= n) {
        std::memcpy(static_cast<uint8_t *>(buf) + total, fake.records[fake.next].data(), fake.records[fake.next].size());
        total += static_cast<DWORD>(fake.records[fake.next].size());
        fake.next++;
    }
    if (!total) {
        *got = 0;
        *need = static_cast<DWORD>(fake.records[fake.next].size());
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    *got = total;
    return TRUE;
}

static void game_style_scan(EventLogCache &cache, HANDLE h, std::vector<DWORD> &seen) {
    for (;;) {
        std::vector<uint8_t> buf(1);
        DWORD got = 0, need = 0;
        BOOL ok = cache.read(fake_read, h, EVENTLOG_SEQUENTIAL_READ | EVENTLOG_BACKWARDS_READ, 0, buf.data(), 1, &got, &need);
        if (!ok && GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
        buf.resize(need);
        ok = cache.read(fake_read, h, EVENTLOG_SEQUENTIAL_READ | EVENTLOG_BACKWARDS_READ, 0, buf.data(), need, &got, &need);
        if (!ok) break;
        check(got == buf.size(), "a buffer sized for one record gets exactly that record");
        seen.push_back(reinterpret_cast<EVENTLOGRECORD *>(buf.data())->RecordNumber);
    }
}

static void test_eventlog() {
    fake = {};
    for (DWORD i = 0; i < 5000; i++) fake.records.push_back(make_record(5000 - i, 64 + (i * 37) % 900));
    EventLogCache cache;
    std::vector<DWORD> seen;
    game_style_scan(cache, reinterpret_cast<HANDLE>(1), seen);
    check(seen.size() == 5000, "every record is delivered once");
    bool ordered = true;
    for (size_t i = 0; i < seen.size(); i++) ordered &= seen[i] == 5000 - i;
    check(ordered, "records arrive in the log's order");
    check(fake.calls < 50, "the scan needs only a few real reads");
    check(GetLastError() == ERROR_HANDLE_EOF, "the end of the log reports ERROR_HANDLE_EOF");

    static std::vector<uint8_t> snapshot;
    fake = {};
    for (DWORD i = 0; i < 3000; i++) fake.records.push_back(make_record(3000 - i, 64 + (i * 53) % 700));
    snapshot.clear();
    for (auto &r : fake.records) snapshot.insert(snapshot.end(), r.begin(), r.end());
    EventLogCache snap;
    snap.set_snapshot([](HANDLE, DWORD flags) -> const std::vector<uint8_t> * {
        return flags == (EVENTLOG_SEQUENTIAL_READ | EVENTLOG_BACKWARDS_READ) ? &snapshot : nullptr;
    });
    std::vector<DWORD> from_snap;
    game_style_scan(snap, reinterpret_cast<HANDLE>(4), from_snap);
    bool snap_ordered = from_snap.size() == 3000;
    for (size_t i = 0; snap_ordered && i < from_snap.size(); i++) snap_ordered = from_snap[i] == 3000 - i;
    check(snap_ordered, "a matching snapshot delivers every record in order");
    check(fake.calls == 0, "a matching snapshot needs no real reads");
    check(GetLastError() == ERROR_HANDLE_EOF, "the end of a snapshot reports ERROR_HANDLE_EOF");
    EventLogCache nosnap;
    nosnap.set_snapshot([](HANDLE, DWORD) -> const std::vector<uint8_t> * { return nullptr; });
    std::vector<DWORD> live;
    game_style_scan(nosnap, reinterpret_cast<HANDLE>(5), live);
    check(live.size() == 3000 && fake.calls > 0, "without a snapshot the real log is read");

    fake = {};
    for (DWORD i = 0; i < 4; i++) fake.records.push_back(make_record(i + 1, 100));
    EventLogCache multi;
    std::vector<uint8_t> big(1000);
    DWORD got = 0, need = 0;
    check(multi.read(fake_read, reinterpret_cast<HANDLE>(2), EVENTLOG_SEQUENTIAL_READ | EVENTLOG_FORWARDS_READ, 0,
                     big.data(), 250, &got, &need) && got == 200, "a larger buffer gets as many whole records as fit");

    fake = {};
    fake.records.push_back(make_record(7, 100));
    EventLogCache seek;
    check(seek.read(fake_read, reinterpret_cast<HANDLE>(3), EVENTLOG_SEEK_READ | EVENTLOG_FORWARDS_READ, 7,
                    big.data(), 1000, &got, &need) && fake.calls == 1, "seek reads go straight to the real log");
}

static std::vector<uint8_t> make_bank(const std::vector<std::vector<uint8_t>> &sounds) {
    std::vector<uint8_t> b(8 + sounds.size() * 8 + 4, 0);
    std::memcpy(b.data(), "S3P0", 4);
    uint32_t n = static_cast<uint32_t>(sounds.size());
    std::memcpy(b.data() + 4, &n, 4);
    for (size_t i = 0; i < sounds.size(); i++) {
        uint32_t off = static_cast<uint32_t>(b.size()), size = static_cast<uint32_t>(sounds[i].size());
        std::memcpy(b.data() + 8 + i * 8, &off, 4);
        std::memcpy(b.data() + 12 + i * 8, &size, 4);
        std::vector<uint8_t> e(0x20, 0);
        std::memcpy(e.data(), "S3V0", 4);
        uint32_t hdr = 0x20;
        std::memcpy(e.data() + 4, &hdr, 4);
        std::memcpy(e.data() + 8, &size, 4);
        b.insert(b.end(), e.begin(), e.end());
        b.insert(b.end(), sounds[i].begin(), sounds[i].end());
    }
    return b;
}

static void test_s3p() {
    auto bank = make_bank({std::vector<uint8_t>(10, 1), std::vector<uint8_t>(300, 2), std::vector<uint8_t>(5, 3)});
    auto e = s3p_entries(bank.data(), bank.size());
    check(e.size() == 3, "all sounds in a bank are found");
    check(e.size() == 3 && e[1].second == 300 && e[1].first[0] == 2, "each sound points at its own data");
    check(s3p_entries(bank.data(), bank.size() - 1).size() == 2, "a sound that runs past the end is left to the game");
    bank[0] = 'X';
    check(s3p_entries(bank.data(), bank.size()).empty(), "a file that isn't a bank is left alone");
    check(s3p_entries(bank.data(), 6).empty(), "a truncated header is left alone");
}

static void touch(const std::wstring &path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
}

static bool exists(const std::wstring &path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

static void test_prune() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"spicefast-prune-test\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    for (auto n : {L"a.mfc", L"b.mfc", L"c.mfc", L"notes.txt"}) touch(dir + n);
    std::set<std::wstring> keep = {L"a.mfc", L"c.mfc"};
    size_t removed = prune_dir(dir, L".mfc", keep);
    check(removed == 1, "only the sound the boot did not use is removed");
    check(exists(dir + L"a.mfc") && exists(dir + L"c.mfc"), "sounds the boot used stay cached");
    check(!exists(dir + L"b.mfc"), "a sound the boot did not use is deleted");
    check(exists(dir + L"notes.txt"), "files of other kinds are left alone");
    check(prune_dir(dir + L"missing\\", L".mfc", keep) == 0, "a missing folder is not an error");
    for (auto n : {L"a.mfc", L"c.mfc", L"notes.txt"}) DeleteFileW((dir + n).c_str());
    RemoveDirectoryW(dir.c_str());
}

static void test_hook_arg() {
    check(hook_arg(L"C:\\Games\\vortex\\spicefast.dll", L"C:\\Games\\vortex") == L"spicefast.dll", "next to spice the hook is named without a path");
    check(hook_arg(L"C:\\Games\\Vortex\\spicefast.dll", L"c:\\games\\vortex") == L"spicefast.dll", "folder case does not matter");
    check(hook_arg(L"C:\\Games\\My Game\\spicefast.dll", L"C:\\Games\\My Game") == L"spicefast.dll", "spaces in the game folder do not matter next to spice");
    check(hook_arg(L"C:\\tools\\fb\\spicefast.dll", L"C:\\Games\\vortex") == L"C:\\tools\\fb\\spicefast.dll", "elsewhere the full path is used");
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"fast boot test";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring dll = dir + L"\\spicefast.dll";
    touch(dll);
    std::wstring got = hook_arg(dll, L"C:\\Games\\vortex");
    check(got.empty() || got.find(L' ') == std::wstring::npos, "a path with spaces is never handed to spice");
    DeleteFileW(dll.c_str());
    RemoveDirectoryW(dir.c_str());
}

static void write_text(const std::wstring &path, const char *text) {
    FILE *f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w") == 0 && f) {
        std::fputs(text, f);
        std::fclose(f);
    }
}

static void test_boot_timing() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring file = std::wstring(tmp) + L"spicefast-timing-test.txt";
    DeleteFileW(file.c_str());
    BootTiming fresh = read_boot_timing(file);
    check(fresh.first, "with no earlier boot the loading screen says it is caching");
    check(fresh.expected == 20.0, "with no earlier boot the bar assumes 20 s");
    write_text(file, "6.35\n");
    BootTiming warm = read_boot_timing(file);
    check(!warm.first, "after a finished boot the caching note is gone");
    check(warm.expected > 6.34 && warm.expected < 6.36, "the bar paces itself on the last boot");
    write_text(file, "garbage");
    BootTiming odd = read_boot_timing(file);
    check(!odd.first && odd.expected == 20.0, "an unreadable timing keeps the default pace without the note");
    write_text(file, "900\n");
    check(read_boot_timing(file).expected == 20.0, "an implausible timing is ignored");
    DeleteFileW(file.c_str());
}

static void test_bar_pace() {
    BarPace warm(5.0);
    check(warm.at(0) == 0.0, "the bar starts empty");
    check(warm.at(5.0) > 0.949 && warm.at(5.0) < 0.951, "the bar reaches 95% at the expected time");
    check(warm.at(30.0) <= 0.95, "the bar never passes 95% before the game is ready");
    check(warm.give_up() == 15.0, "a warm boot gives up on the loading screen after 15 s");

    BarPace pace(5.0);
    double before = pace.at(2.0);
    pace.caching(2.0);
    check(std::abs(pace.at(2.0) - before) < 1e-9, "the bar does not jump when caching starts");
    double last = 0;
    bool forward = true;
    for (double t = 0; t < 40; t += 0.1) {
        double p = pace.at(t >= 2.0 ? t : 2.0);
        forward = forward && p + 1e-9 >= last;
        last = p;
    }
    check(forward, "the bar never moves backwards while caching");
    check(pace.at(10.0) < 0.8, "while caching the bar slows down instead of stalling at 95%");
    check(pace.at(20.0) > 0.949, "a caching boot fills the bar by the first-launch time");
    check(pace.give_up() >= 60.0, "a caching boot keeps the loading screen up as long as a first launch");

    double mid = pace.at(6.0);
    pace.caching(6.0);
    check(std::abs(pace.at(6.0) - mid) < 1e-9 && std::abs(pace.at(20.0) - 0.95) < 1e-6, "more caching in the same boot changes nothing");

    BarPace first(20.0);
    double p3 = first.at(3.0);
    first.caching(3.0);
    check(std::abs(first.at(3.0) - p3) < 1e-9 && std::abs(first.at(12.0) - BarPace(20.0).at(12.0)) < 1e-9, "a first launch is already paced for caching");

    check(keep_boot_time(true, true), "the first launch records its time");
    check(keep_boot_time(false, false), "a normal boot records its time");
    check(!keep_boot_time(false, true), "a boot that cached keeps the earlier time so the next boot is paced right");
}

int main() {
    test_eventlog();
    test_s3p();
    test_prune();
    test_hook_arg();
    test_boot_timing();
    test_bar_pace();
    if (failures == 0) std::printf("units: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
