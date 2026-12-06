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
#include "../src/instance_lock.h"
#include "../src/launch_args.h"
#include "../src/s3p.h"
#include "../src/splash_layout.h"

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

static void test_utility_launch() {
    const wchar_t *normal[] = {L"spicefast.exe", L"-w", L"-ea"};
    check(!is_utility_launch(3, normal, 1), "normal game flags are not utility launches");
    const wchar_t *avs_cfg[] = {L"spicefast.exe", L"-v", L"prop/avs-config.xml"};
    check(!is_utility_launch(3, avs_cfg, 1), "-v AVS config path is a normal game launch");
    const wchar_t *heap[] = {L"spicefast.exe", L"-h", L"1073741824"};
    check(!is_utility_launch(3, heap, 1), "-h heap size is a normal game launch");
    const wchar_t *ignored_flags[] = {L"spicefast.exe", L"-help", L"--help", L"-version", L"--version", L"-?"};
    check(!is_utility_launch(6, ignored_flags, 1), "unsupported help and version flags stay on the normal launch path");
    const wchar_t *bare[] = {L"spicefast.exe", L"cfg"};
    check(!is_utility_launch(2, bare, 1), "bare cfg without a leading dash is not a utility launch");
    const wchar_t *cfg[] = {L"spicefast.exe", L"-cfg"};
    check(is_utility_launch(2, cfg, 1), "-cfg is a utility launch");
    const wchar_t *cfg_double[] = {L"spicefast.exe", L"--cfg"};
    check(is_utility_launch(2, cfg_double, 1), "--cfg is a utility launch");
    const wchar_t *cfg_upper[] = {L"spicefast.exe", L"spice64.exe", L"--CFG"};
    check(is_utility_launch(3, cfg_upper, 2), "--CFG is matched case-insensitively");
    const wchar_t *ignored[] = {L"-cfg", L"-w"};
    check(!is_utility_launch(2, ignored, 1), "arguments before first are ignored");
    check(!is_utility_cmdline(L"\"C:\\Games\\My Game\\spice64.exe\" -w -v prop/avs-config.xml -h 536870912 -k spicefast.dll"),
          "normal command line with -v and -h is not a utility launch");
    check(is_utility_cmdline(L"\"C:\\Games\\My Game\\spice64.exe\" -cfg -k spicefast.dll"), "command line with -cfg is detected as utility");
    check(is_utility_cmdline(L"\"C:\\Games\\My Game\\spice64.exe\" --cfg -k spicefast.dll"), "command line with --cfg is detected as utility");
    check(!is_utility_cmdline(L"\"C:\\Games\\-cfg\\spice64.exe\" -w"), "executable path containing -cfg is ignored");
}

static void test_instance_lock_name() {
    auto a = instance_lock_name(L"C:\\Games\\Vortex\\spice64.exe");
    auto b = instance_lock_name(L"c:\\games\\vortex\\spice64.exe");
    auto c = instance_lock_name(L"C:/Games/Vortex/./spice64.exe");
    auto d = instance_lock_name(L"C:\\Games\\Other\\spice64.exe");
    check(a.rfind(L"Local\\spicefast-run-", 0) == 0, "instance lock uses a Local named object");
    check(a == b, "instance lock ignores path case");
    check(a == c, "instance lock normalizes slashes and dot segments");
    check(a != d, "different game folders get separate locks");
}

static void test_instance_lock() {
    wchar_t name[96];
    swprintf(name, 96, L"Local\\spicefast-test-%lu-%llu", GetCurrentProcessId(), static_cast<unsigned long long>(GetTickCount64()));

    InstanceLock first;
    check(first.acquire(name) && !first.already_running(), "first launch owns the lock");
    first.publish_pid(42424);

    {
        InstanceLock second;
        check(second.acquire(name) && second.already_running(), "second launch sees the game is already starting or running");
        check(second.existing_pid(100) == 42424, "second launch reads the running game PID");
    }

    wchar_t cmd[] = L"cmd.exe /c exit 0";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    bool spawned = CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0;
    check(spawned, "test helper process spawned");
    if (spawned) {
        first.publish_pid(pi.dwProcessId);
        check(first.share_with(pi.hProcess), "lock handle duplicates into the child process");
        first.release();

        {
            InstanceLock while_alive;
            check(while_alive.acquire(name) && while_alive.already_running(), "lock stays held after launcher exits while child lives");
            check(while_alive.existing_pid(100) == pi.dwProcessId, "waiting launch still sees the child PID");
        }

        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        InstanceLock after_exit;
        check(after_exit.acquire(name) && !after_exit.already_running(), "lock clears automatically when the child exits or is killed");
    }

    wchar_t fail_name[96];
    swprintf(fail_name, 96, L"Local\\spicefast-fail-%lu-%llu", GetCurrentProcessId(), static_cast<unsigned long long>(GetTickCount64()));
    InstanceLock broken;
    check(broken.acquire(fail_name) && !broken.already_running(), "failed launch initially holds the lock");
    broken.mark_failed();
    InstanceLock observer;
    check(observer.acquire(fail_name) && observer.already_running(), "concurrent launch sees the mapping");
    check(observer.existing_pid(2000) == 0, "a marked-failed launch returns 0 without waiting");
}

static bool same(const RECT &a, const RECT &b) { return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom; }

static bool empty(const RECT &r) { return r.right <= r.left || r.bottom <= r.top; }

static void test_game_windows() {
    RECT portrait{100, 0, 1180, 1920}, landscape{0, 0, 1920, 1080}, small_land{0, 0, 1280, 720}, tiny{0, 0, 300, 200};
    GameWindows one_land = classify_game_windows({landscape});
    check(same(one_land.main, landscape) && empty(one_land.sub), "a single landscape game window gets the loading screen with art");
    GameWindows one_port = classify_game_windows({portrait});
    check(same(one_port.main, portrait) && empty(one_port.sub), "a single portrait game window gets the loading screen with art");
    GameWindows both = classify_game_windows({landscape, portrait});
    check(same(both.main, portrait) && same(both.sub, landscape) && both.main_index == 1 && both.sub_index == 0,
          "with a portrait and a landscape window the portrait one is the main screen");
    RECT small_port{0, 0, 720, 1280};
    GameWindows smaller_main = classify_game_windows({landscape, small_port});
    check(smaller_main.main_index == 1 && smaller_main.sub_index == 0,
          "a smaller portrait main window still beats a larger landscape subscreen");
    HWND iconic_main = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 100, 100, 500, 900, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (iconic_main) {
        ShowWindow(iconic_main, SW_SHOWMINNOACTIVE);
        RECT normal_rect{};
        bool got = IsIconic(iconic_main) && window_normal_or_current_rect(iconic_main, normal_rect);
        GameWindows with_iconic = classify_game_windows({landscape, normal_rect});
        check(got && with_iconic.main_index == 1 && with_iconic.sub_index == 0,
              "a minimized portrait main window still beats a visible landscape subscreen");
        DestroyWindow(iconic_main);
    } else {
        check(false, "minimized window test could create a window");
    }
    GameWindows with_tiny = classify_game_windows({tiny, landscape});
    check(same(with_tiny.main, landscape) && empty(with_tiny.sub) && with_tiny.main_index == 1 && with_tiny.sub_index == -1,
          "tiny windows are never covered");
    GameWindows two_land = classify_game_windows({small_land, landscape});
    check(same(two_land.main, landscape) && same(two_land.sub, small_land) && two_land.main_index == 1 && two_land.sub_index == 0,
          "with two landscape windows the larger one is the main screen");
    GameWindows none = classify_game_windows({});
    check(empty(none.main) && empty(none.sub) && none.main_index == -1 && none.sub_index == -1,
          "before the game opens a window nothing is classified");
}

static void test_exclusive_fullscreen() {
    RECT monitor{0, 0, 2560, 1440}, window{100, 100, 1180, 1300};
    check(!exclusive_fullscreen(monitor, monitor, false), "borderless fullscreen keeps the loading screen");
    check(exclusive_fullscreen(monitor, monitor, true), "exclusive fullscreen hides the loading screen over the game");
    check(!exclusive_fullscreen(window, monitor, true), "a window that does not fill the monitor keeps the loading screen");
    RECT oversize{-8, -8, 2568, 1448};
    check(exclusive_fullscreen(oversize, monitor, true), "a fullscreen window with hidden borders still counts as filling the monitor");
}

static void test_splash_rect() {
    RECT work{0, 0, 1920, 1040};
    RECT first = first_splash_rect(work);
    long fw = first.right - first.left, fh = first.bottom - first.top;
    check(fh > fw && std::abs(double(fw) / fh - 9.0 / 16.0) < 0.01, "the first launch shows a portrait loading screen");
    check(first.left >= work.left && first.right <= work.right && first.top >= work.top && first.bottom <= work.bottom, "the first launch loading screen fits the screen");
    check(std::abs((first.left + first.right) / 2 - 960) <= 1 && std::abs((first.top + first.bottom) / 2 - 520) <= 1, "the first launch loading screen is centered");
    check(fh >= 1040 * 7 / 10, "the first launch loading screen is large enough to notice");
    RECT second_work{1920, 0, 3840, 1040};
    RECT moved = first_splash_rect(second_work);
    check(moved.left >= 1920 && moved.right <= 3840, "the first launch loading screen follows the primary work area");
    RECT narrow{0, 0, 400, 1000};
    RECT fit = first_splash_rect(narrow);
    check(fit.left >= 0 && fit.right <= 400 && fit.bottom - fit.top > fit.right - fit.left, "a narrow screen still fits a portrait loading screen");

    std::vector<RECT> monitors = {{0, 0, 1920, 1080}, {1920, 0, 3000, 1920}};
    RECT saved{2000, 0, 3000, 1800};
    check(same(choose_splash_rect(true, saved, monitors, work), saved), "the loading screen opens where the game window was last time");
    RECT gone{5000, 0, 6080, 1920};
    check(same(choose_splash_rect(true, gone, monitors, work), first), "a remembered spot on a missing monitor falls back to the centered loading screen");
    check(same(choose_splash_rect(false, saved, monitors, work), first), "without a remembered spot the loading screen is centered");
    RECT little{0, 0, 200, 200};
    check(same(choose_splash_rect(true, little, monitors, work), first), "a remembered spot too small to show is ignored");
}

static void test_window_rect_file() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring file = std::wstring(tmp) + L"spicefast-window-test.txt";
    DeleteFileW(file.c_str());
    RECT r{};
    check(!load_window_rect(file, r), "with no earlier boot there is no remembered spot");
    RECT game{-1080, 120, 0, 2040};
    check(save_window_rect(file, game), "the game window spot is remembered");
    check(load_window_rect(file, r) && same(r, game), "the remembered spot reads back exactly, even left of the primary monitor");
    write_text(file, "garbage");
    check(!load_window_rect(file, r), "an unreadable remembered spot is ignored");
    write_text(file, "0 0 100 100\n");
    check(!load_window_rect(file, r), "a remembered spot too small to show is ignored");
    DeleteFileW(file.c_str());
}

static void test_fit_art() {
    ArtBox exact = fit_art(1080, 1920, 1080, 1920);
    check(exact.x == 0 && exact.y == 0 && exact.w == 1080 && exact.h == 1920 && !exact.backdrop, "a 9:16 window shows the art edge to edge");
    ArtBox half = fit_art(540, 960, 1080, 1920);
    check(half.x == 0 && half.y == 0 && half.w == 540 && half.h == 960 && !half.backdrop, "a smaller 9:16 window scales the art down evenly");
    ArtBox close = fit_art(1000, 1920, 1080, 1920);
    check(!close.backdrop && close.w >= 1000 && close.h >= 1920 && std::abs(double(close.w) / close.h - 1080.0 / 1920.0) < 0.01,
          "a nearly 9:16 window fills with undistorted art");
    check(close.x <= 0 && close.x + close.w >= 1000 && std::abs(close.x + close.w / 2 - 500) <= 1, "a nearly 9:16 window crops the art evenly on both sides");
    ArtBox wide = fit_art(1920, 1080, 1080, 1920);
    check(wide.backdrop && wide.h == 1080 && wide.y == 0 && std::abs(wide.w - 608) <= 1 && std::abs(wide.x - 656) <= 1,
          "a landscape window shows the portrait art whole and centered over a backdrop");
    RECT vis = visible_art(1920, 1080, wide);
    check(vis.left == wide.x && vis.right == wide.x + wide.w && vis.top == 0 && vis.bottom == 1080, "the visible art in a landscape window is the centered column");
    RECT vis_close = visible_art(1000, 1920, close);
    check(vis_close.left == 0 && vis_close.right == 1000 && vis_close.top == 0 && vis_close.bottom == 1920, "cropped art is visible across the whole window");
    ArtBox tall = fit_art(1080, 2400, 1080, 1920);
    check(tall.backdrop && tall.w == 1080 && tall.h == 1920 && tall.y == 240, "a very tall window shows the art whole and centered");
}

int main() {
    test_eventlog();
    test_s3p();
    test_prune();
    test_hook_arg();
    test_boot_timing();
    test_bar_pace();
    test_utility_launch();
    test_instance_lock_name();
    test_instance_lock();
    test_game_windows();
    test_exclusive_fullscreen();
    test_splash_rect();
    test_window_rect_file();
    test_fit_art();
    if (failures == 0) std::printf("units: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
