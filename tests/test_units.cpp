#include <windows.h>
#include <mmreg.h>
#include <msacm.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <string>
#include <vector>

#include "../src/adpcm.h"
#include "../src/atlas_pack.h"
#include "../src/boot_files.h"
#include "../src/boot_timing.h"
#include "../src/flat_cache.h"
#include "../src/read_ahead.h"
#include "../src/cache_prune.h"
#include "../src/chart_cache.h"
#include "../src/eventlog_cache.h"
#include "../src/font_memo.h"
#include "../src/font_prep.h"
#include "../src/game_id.h"
#include "../src/hang_report.h"
#include "../src/instance_lock.h"
#include "../src/launch_args.h"
#include "../src/outline_pass.h"
#include "../src/refresh_judge.h"
#include "../src/s3p.h"
#include "../src/std_relay.h"
#include "../src/splash_layout.h"
#include "../src/splash_paint.h"
#include "../src/art_place.h"
#include "../src/upload_queue.h"
#include "../src/xrpc_cache.h"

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

static void test_spice_event_log() {
    check(spice_handles_event_log(reinterpret_cast<const void *>(&test_spice_event_log)), "an event log import that points into spice means spice already skips the scan");
    const void *real = reinterpret_cast<const void *>(GetProcAddress(LoadLibraryW(L"advapi32.dll"), "ReadEventLogA"));
    check(real && !spice_handles_event_log(real), "an event log import that points into Windows gets the early read");
    check(!spice_handles_event_log(nullptr), "an unknown import target gets the early read");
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
    std::wstring timeline = std::wstring(tmp) + L"spicefast-timeline-test.txt";
    DeleteFileW(file.c_str());
    DeleteFileW(timeline.c_str());
    BootTiming fresh = read_boot_timing(timeline, file);
    check(fresh.first, "with no earlier boot the loading screen says it is caching");
    check(fresh.expected() == 20.0, "with no earlier boot the bar assumes 20 s");
    write_text(file, "6.35\n");
    BootTiming warm = read_boot_timing(timeline, file);
    check(!warm.first, "after a finished boot the caching note is gone");
    check(warm.expected() > 6.34 && warm.expected() < 6.36, "the bar paces itself on the last boot");
    write_text(file, "garbage");
    BootTiming odd = read_boot_timing(timeline, file);
    check(!odd.first && odd.expected() == 20.0, "an unreadable timing keeps the default pace without the note");
    write_text(file, "900\n");
    check(read_boot_timing(timeline, file).expected() == 20.0, "an implausible timing is ignored");

    BootTiming both;
    both.warm = boot_plan(6.7, 12.0, 15.9);
    both.cold = boot_plan(6.9, 20.9, 24.7);
    save_boot_timing(timeline, both);
    BootTiming back = read_boot_timing(timeline, file);
    check(!back.first && back.warm == both.warm && back.cold == both.cold, "the boot timeline is read back as saved");
    check(std::abs(back.expected() - 15.9) < 1e-6, "the timeline replaces the old single boot time");
    write_text(timeline, "warm screen 6.7\nwarm end 15.9\ncold end 2000\nnonsense\n");
    BootTiming partial = read_boot_timing(timeline, file);
    check(partial.warm.at[int(BootStep::screen)] > 6.6 && partial.warm.at[int(BootStep::check)] < 0 && !partial.cold.known(), "a damaged timeline keeps what is plausible");
    write_text(timeline, "warm screen 0.9\nwarm check 1.7\nwarm end 2.2\n");
    BootTiming fast = read_boot_timing(timeline, file);
    check(fast.warm.known() && std::abs(fast.expected() - 2.2) < 1e-6, "sub-three-second boot times are kept");
    DeleteFileW(file.c_str());
    DeleteFileW(timeline.c_str());
}

static bool steady(BarPace &pace, double end, double screen, double check_at, double slope, double from, double tolerance) {
    bool ok = true;
    double last = 0;
    for (double t = 0; t <= end; t += 0.05) {
        if (screen >= 0 && t >= screen && t - 0.05 < screen) pace.reached(BootStep::screen, screen);
        if (check_at >= 0 && t >= check_at && t - 0.05 < check_at) pace.reached(BootStep::check, check_at);
        double p = pace.at(t);
        if (p + 1e-9 < last) ok = false;
        if (t >= from && std::abs(p - slope * t) > tolerance) ok = false;
        last = p;
    }
    return ok;
}

static void test_bar_pace() {
    BarPace warm(5.0);
    check(warm.at(0) == 0.0, "the bar starts empty");
    check(warm.at(5.0) > 0.949 && warm.at(5.0) < 0.951, "the bar reaches 95% at the expected time");
    check(warm.at(30.0) <= 0.99, "the bar never passes 99% before the game is ready");
    check(warm.give_up() == 15.0, "a warm boot gives up on the loading screen after 15 s");
    check(warm.at(6.0) > warm.at(5.0) && warm.at(8.0) > warm.at(6.0) + 0.005, "the bar never stands still when the boot runs long");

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

    BootTiming timing;
    timing.first = false;
    timing.warm = boot_plan(6.7, 12.0, 15.9);
    timing.cold = boot_plan(6.9, 20.9, 24.7);
    BarPace same(timing);
    check(steady(same, 15.9, 6.7, 12.0, 0.95 / 15.9, 0.0, 0.002), "a boot that runs like the last one fills the bar steadily");

    BarPace late(timing);
    double at_screen = late.at(9.0);
    late.reached(BootStep::screen, 9.0);
    check(std::abs(late.at(9.0) - at_screen) < 1e-9, "a late checkpoint does not make the bar jump");
    check(late.at(17.5) < 0.95 && std::abs(late.at(18.2) - 0.95) < 1e-6, "a slower boot slows the bar at the next checkpoint instead of stalling");
    BarPace early(timing);
    early.reached(BootStep::screen, 5.0);
    check(std::abs(early.at(14.2) - 0.95) < 1e-6, "a faster boot speeds the bar up at the next checkpoint");

    BarPace cold(timing);
    double c = cold.at(3.0);
    cold.caching(3.0);
    check(std::abs(cold.at(3.0) - c) < 1e-9, "switching to the caching pace does not jump");
    cold.reached(BootStep::screen, 6.9);
    double halfway = cold.at(14.0);
    cold.reached(BootStep::check, 20.9);
    check(std::abs(cold.at(24.7) - 0.95) < 1e-6 && halfway > 0.45 && halfway < 0.6, "a caching boot paces itself on the last caching boot");
    cold.reached(BootStep::end, 24.7);
    BootTiming after = cold.record();
    check(after.warm == timing.warm, "a cold boot doesn't change the warm estimate");
    check(std::abs(after.cold.at[int(BootStep::check)] - 20.9) < 1e-6 && std::abs(after.cold.at[int(BootStep::end)] - 24.7) < 1e-6, "a cold boot updates the caching estimate");

    BarPace normal(timing);
    normal.reached(BootStep::screen, 6.0);
    normal.reached(BootStep::check, 11.0);
    normal.hold(11.0, 0.0);
    normal.hold(60.0, 1.0);
    normal.release(60.0);
    normal.reached(BootStep::end, 60.5);
    BootTiming saved = normal.record();
    check(saved.cold == timing.cold, "a warm boot keeps the caching estimate");
    check(std::abs(saved.warm.at[int(BootStep::end)] - 11.5) < 1e-6 && std::abs(saved.warm.at[int(BootStep::screen)] - 6.0) < 1e-6, "time spent measuring the monitor is left out of the saved timeline");

    BootTiming none;
    BarPace unfinished(timing);
    unfinished.reached(BootStep::screen, 6.0);
    check(unfinished.record().warm == timing.warm, "a boot that never finished saves nothing");
    BarPace fresh(none);
    double f3 = fresh.at(3.0);
    fresh.caching(3.0);
    check(std::abs(fresh.at(3.0) - f3) < 1e-9 && std::abs(fresh.at(20.0) - 0.95) < 1e-6, "a first launch is paced for caching from the start");
    fresh.reached(BootStep::end, 22.0);
    check(fresh.record().cold.known() && !fresh.record().warm.known(), "a first launch records a caching boot");

    BootTiming usual;
    usual.warm = boot_plan(6.7, 12.0, 15.9);
    usual.cold = boot_plan(6.9, 20.9, 24.7);
    BarPace known_game(none, usual);
    check(steady(known_game, 24.7, 6.9, 20.9, 0.95 / 24.7, 0.0, 0.002), "a first launch of a known game is paced like its usual first launch");
    known_game.reached(BootStep::end, 24.7);
    check(!known_game.record().warm.known(), "the usual timings are not saved as if this PC had measured them");
    BootTiming cold_only;
    cold_only.first = false;
    cold_only.cold = boot_plan(7.0, 25.0, 29.0);
    BarPace after_first(cold_only, usual);
    check(steady(after_first, 15.9, 6.7, 12.0, 0.95 / 15.9, 0.0, 0.002), "the boot after a first launch is paced like a usual warm boot");
}

static void test_utility_cmdline() {
    check(!is_utility_cmdline(L"\"C:\\Games\\My Game\\spice64.exe\" -w -v prop/avs-config.xml -h 536870912 -z spicefast.dll"),
          "normal command line with -v and -h is not a utility launch");
    check(is_utility_cmdline(L"\"C:\\Games\\My Game\\spice64.exe\" -cfg -z spicefast.dll"), "command line with -cfg is detected as utility");
    check(is_utility_cmdline(L"\"C:\\Games\\My Game\\spice64.exe\" --CFG"), "--CFG is matched case-insensitively");
    check(!is_utility_cmdline(L"spice64.exe cfg"), "bare cfg without a leading dash is not a utility launch");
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
    wchar_t cmd[] = L"cmd.exe /c exit 0";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    bool spawned = CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0;
    check(spawned, "test helper process spawned");
    if (!spawned) return;
    DWORD other = 0;
    InstanceLock running;
    check(!yield_to_running(running, name, pi.dwProcessId, other), "the first launch keeps going");

    {
        InstanceLock second;
        check(yield_to_running(second, name, GetCurrentProcessId(), other) && other == pi.dwProcessId,
              "a second launch of the same game steps aside for the one already running");
    }
    {
        InstanceLock again;
        check(!yield_to_running(again, name, pi.dwProcessId, other), "the running game never steps aside for itself");
    }

    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    {
        InstanceLock after;
        check(!yield_to_running(after, name, GetCurrentProcessId(), other), "a launch after the game was killed starts normally");
    }
    running.release();
    InstanceLock fresh;
    check(fresh.acquire(name) && !fresh.already_running(), "the lock clears when the game exits");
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

static void test_splash_above_game() {
    HWND splash = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, nullptr, nullptr);
    HWND game = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, nullptr, nullptr);
    check(splash && game && window_above(splash, game), "the loading screen starts above the game window");
    SetWindowPos(game, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    check(!window_above(splash, game), "a game window raised to always on top is seen covering the loading screen");
    SetWindowPos(splash, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    check(window_above(splash, game), "raising the loading screen again puts it back over the game window");
    check(window_above(splash, nullptr), "with no game window nothing covers the loading screen");
    DestroyWindow(game);
    DestroyWindow(splash);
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

static void test_bar_hold() {
    BarPace pace(15.0);
    double start = pace.at(10.0);
    pace.hold(10.0, 0.0);
    check(std::abs(pace.at(10.0) - start) < 1e-9, "the bar does not jump when the game starts measuring the monitor");
    pace.hold(50.0, 0.5);
    check(std::abs(pace.at(50.0) - (start + (0.95 - start) * 0.5)) < 1e-6, "while the game measures, the bar shows how far the measurement is");
    pace.hold(55.0, 0.25);
    check(pace.at(55.0) + 1e-9 >= pace.at(50.0), "the bar never moves backwards during the measurement");
    pace.hold(90.0, 1.0);
    check(pace.give_up() > 90.0 + 15.0, "the loading screen stays up through a long monitor measurement");
    pace.release(90.0);
    double held = pace.at(90.0);
    check(held > 0.949, "the bar keeps its place when the measurement ends");
    check(std::abs(pace.held_seconds() - 80.0) < 1e-9, "the time spent measuring is known");
    check(pace.at(200.0) <= 0.99, "the bar still never passes 99% before the game is ready");

    BarPace mid(15.0);
    double p = mid.at(6.0);
    mid.hold(6.0, 0.0);
    mid.hold(40.0, 0.0);
    mid.release(40.0);
    check(std::abs(mid.at(40.0) - p) < 1e-9, "a measurement that reported no progress leaves the bar where it was");
    check(mid.at(42.0) > p && std::abs(mid.at(49.0) - 0.95) < 1e-6, "after the measurement the bar finishes in the time the boot still needed");
    check(std::abs(mid.held_seconds() - 34.0) < 1e-9, "the measured time is left out of the next boot's pace");
    check(mid.give_up() >= 15.0 + 34.0, "the give-up timer still counts the time spent measuring");

    BarPace overdue(15.9);
    double before = overdue.at(16.2);
    overdue.hold(16.2, 0.0);
    bool ahead = true;
    double last = before;
    for (double f = 0.0; f <= 1.0; f += 0.1) {
        overdue.hold(16.2 + f * 40, f);
        double p = overdue.at(16.2 + f * 40);
        ahead = ahead && p + 1e-12 >= last;
        last = p;
    }
    check(before > 0.95 && ahead && last > before, "a measurement that starts after the expected end still moves the bar forward");
    overdue.release(56.2);
    double released = overdue.at(56.2);
    check(released + 1e-12 >= last && overdue.at(58.0) > released && overdue.at(1000.0) <= 0.99, "after a late measurement the bar keeps creeping instead of dropping back");
}

static void test_status_line() {
    splash_set_theme(iidx_theme());
    SplashLayout l = splash_layout(1920, 1080);
    RECT bar = splash_bar_area(1920, 1080), area = splash_status_area(1920, 1080);
    check(area.left <= bar.left && area.right >= bar.right && area.bottom >= bar.bottom, "the status area includes the bar");
    int vh = l.vis.bottom - l.vis.top;
    check(area.top <= bar.top - vh / 42, "the status area has room for a caption line above the bar");
    check(area.top > l.vis.top + vh / 2, "the caption stays near the bottom, clear of the art");
    std::vector<uint32_t> base(size_t(1920) * 1080, 0x101010), plain = base, text = base;
    splash_paint_status(plain.data(), 1920, 1080, 0.5, L"");
    splash_paint_status(text.data(), 1920, 1080, 0.5, L"Checking monitor 120.0064 Hz");
    size_t differ = 0, outside = 0;
    for (int y = 0; y < 1080; y++)
        for (int x = 0; x < 1920; x++) {
            size_t i = size_t(y) * 1920 + x;
            bool inside = x >= area.left && x < area.right && y >= area.top && y < area.bottom;
            if (text[i] != plain[i]) (inside && y < bar.top ? differ : outside)++;
            if (!inside && plain[i] != base[i]) outside++;
        }
    check(differ > 200, "the caption is drawn above the bar");
    check(outside == 0, "the status line only touches its own area");
    splash_set_theme(vortex_theme());
    RECT vbar = splash_bar_area(1920, 1080), varea = splash_status_area(1920, 1080);
    check(varea.top < vbar.top && varea.bottom >= vbar.bottom, "the Vortex loading screen gets a caption line too");
}

static Art solid_art(int w, int h, uint32_t argb, int pad) {
    Art a;
    a.w = w + 2 * pad;
    a.h = h + 2 * pad;
    a.px.assign(size_t(a.w) * a.h, 0xff00ff00u);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) a.px[size_t(y + pad) * a.w + x + pad] = argb;
    return a;
}

static void test_art_place() {
    Art canvas;
    canvas.w = 40;
    canvas.h = 30;
    canvas.px.assign(size_t(40) * 30, 0xff000000u);
    Art red = solid_art(10, 5, 0xffff0000u, 1);
    art_place(canvas, red, {1, 0, 0, 1, 7, 3}, ArtBlend::Normal, 1.0, 0, 30, 1);
    check((canvas.px[size_t(3) * 40 + 7] & 0xffffff) == 0xff0000 && (canvas.px[size_t(7) * 40 + 16] & 0xffffff) == 0xff0000, "a layer lands where the game's animation puts it");
    check((canvas.px[size_t(3) * 40 + 6] & 0xffffff) == 0 && (canvas.px[size_t(8) * 40 + 7] & 0xffffff) == 0 && (canvas.px[size_t(3) * 40 + 17] & 0xffffff) == 0,
          "the texture's padding border is never drawn");
    std::fill(canvas.px.begin(), canvas.px.end(), 0xff000000u);
    art_place(canvas, red, {0, 1, -1, 0, 20, 2}, ArtBlend::Normal, 1.0, 0, 30, 1);
    check((canvas.px[size_t(2) * 40 + 19] & 0xffffff) == 0xff0000 && (canvas.px[size_t(11) * 40 + 16] & 0xffffff) == 0xff0000 && (canvas.px[size_t(2) * 40 + 21] & 0xffffff) == 0,
          "a rotated petal is turned the way the game turns it");
    std::fill(canvas.px.begin(), canvas.px.end(), 0xff202020u);
    Art blue = solid_art(4, 4, 0xff0000c0u, 1);
    art_place(canvas, blue, {1, 0, 0, 1, 0, 0}, ArtBlend::Add, 1.0, 0, 30, 1);
    check((canvas.px[size_t(1) * 40 + 1] & 0xffffff) == 0x2020e0, "light streaks add their light onto what is under them");
    Art half = solid_art(4, 4, 0x80800000u, 1);
    std::fill(canvas.px.begin(), canvas.px.end(), 0xff000000u);
    art_place(canvas, half, {1, 0, 0, 1, 0, 0}, ArtBlend::Normal, 1.0, 0, 30, 1);
    uint32_t r = (canvas.px[size_t(1) * 40 + 1] >> 16) & 255;
    check(r >= 126 && r <= 130, "half-transparent art blends half over what is under it");
    std::fill(canvas.px.begin(), canvas.px.end(), 0xff000000u);
    Art big = solid_art(40, 30, 0xffffffffu, 1);
    art_place(canvas, big, {1, 0, 0, 1, 0, 0}, ArtBlend::Normal, 1.0, 10, 20, 1);
    check((canvas.px[size_t(9) * 40 + 5] & 0xffffff) == 0 && (canvas.px[size_t(10) * 40 + 5] & 0xffffff) == 0xffffff && (canvas.px[size_t(20) * 40 + 5] & 0xffffff) == 0,
          "a band only shows between its edges");
    art_shade(canvas, 10, 20, 0x000000, 0.6);
    uint32_t g = (canvas.px[size_t(15) * 40 + 5] >> 8) & 255;
    check(g >= 100 && g <= 104 && (canvas.px[size_t(5) * 40 + 5] & 0xffffff) == 0, "a band can be darkened like the game darkens its pattern");

    Art hue = solid_art(2, 1, 0xffff0000u, 0);
    hue.px[1] = 0x80800000u;
    Art shifted = art_hue(hue, 1.0 / 3);
    check(shifted.px[0] == 0xff00ff00u, "a hue shift turns the game's light the way the title animation does");
    uint32_t sg = (shifted.px[1] >> 8) & 255;
    check((shifted.px[1] >> 24) == 0x80 && sg >= 127 && sg <= 129 && (shifted.px[1] & 0xff00ff) == 0, "a hue shift keeps the art's transparency");
    Art grey = solid_art(1, 1, 0xff808080u, 0);
    check(art_hue(grey, 0.4).px[0] == 0xff808080u, "a hue shift leaves greys alone");
    uint32_t tinted = art_hue(grey, 0.0, 0.5).px[0];
    check(((tinted >> 16) & 255) >= 185 && ((tinted >> 8) & 255) == (tinted & 255) && (tinted & 255) <= 70, "a saturation shift tints a grey the way the title animation does");
    check(art_hue(solid_art(1, 1, 0xffff0000u, 0), 0.0, 1.0).px[0] == 0xffff0000u, "a saturation shift stops at full colour");

    Art speck;
    speck.w = speck.h = 4;
    speck.px.assign(16, 0xff000000u);
    speck.px[0] = 0xffffffffu;
    Art dot;
    dot.w = dot.h = 1;
    dot.px.assign(1, 0xff000000u);
    art_place(dot, speck, {0.25, 0, 0, 0.25, 0, 0}, ArtBlend::Normal, 1.0, 0, 1, 0);
    uint32_t avg = dot.px[0] & 255;
    check(avg >= 10 && avg <= 22, "a shrunken petal averages all of its detail instead of picking one spot");

    Art wide;
    wide.w = 4;
    wide.h = 1;
    wide.px = {0xff000000u, 0xff000000u, 0xffffffffu, 0xffffffffu};
    Art two;
    two.w = 2;
    two.h = 1;
    two.px.assign(2, 0xff000000u);
    art_place(two, wide, {0.5, 0, 0, 1, 0, 0}, ArtBlend::Normal, 1.0, 0, 1, 0);
    check((two.px[0] & 255) == 0 && (two.px[1] & 255) == 255, "halving a picture keeps each half's own colour");
    Art same;
    same.w = 4;
    same.h = 1;
    same.px.assign(4, 0xff000000u);
    art_place(same, wide, {1, 0, 0, 1, 0, 0}, ArtBlend::Normal, 1.0, 0, 1, 0);
    check(same.px == wide.px, "art drawn at its own size comes out pixel for pixel");
}

static void test_splash_theme() {
    RECT work{0, 0, 1920, 1040};
    RECT land = first_splash_rect(work, 16, 9);
    long lw = land.right - land.left, lh = land.bottom - land.top;
    check(lw > lh && std::abs(double(lw) / lh - 16.0 / 9.0) < 0.01, "a landscape game opens a landscape loading screen");
    check(land.left >= 0 && land.right <= 1920 && land.top >= 0 && land.bottom <= 1040, "the landscape loading screen fits the screen");
    check(std::abs((land.left + land.right) / 2 - 960) <= 1 && std::abs((land.top + land.bottom) / 2 - 520) <= 1, "the landscape loading screen is centered");
    std::vector<RECT> monitors = {{0, 0, 1920, 1080}};
    check(same(choose_splash_rect(false, land, monitors, work, 16, 9), land), "without a remembered spot a landscape game gets the centered landscape screen");

    splash_set_theme(iidx_theme());
    SplashLayout full = splash_layout(1920, 1080);
    check(!full.box.backdrop && full.box.x == 0 && full.box.y == 0 && full.box.w == 1920 && full.box.h == 1080, "the IIDX art fills a 1080p screen edge to edge");
    check(std::abs(full.bar_x + full.bar_w / 2 - 960) <= 1 && full.bar_w >= 1920 * 4 / 10 && full.bar_w <= 1920 * 6 / 10, "the IIDX bar is centered and half the screen wide");
    check(full.bar_y > 1080 * 85 / 100 && full.bar_y < 1080 * 95 / 100, "the IIDX bar sits near the bottom");
    SplashLayout sub = splash_layout(1280, 720);
    check(!sub.box.backdrop && sub.box.w == 1280 && sub.box.h == 720, "the IIDX art fills a 720p screen too");
    std::vector<uint32_t> px(size_t(1920) * 1080, 0);
    splash_paint_bar(px.data(), 1920, 1080, 1.0);
    uint32_t mid = px[size_t(full.bar_y + full.bar_h / 2) * 1920 + full.bar_x + full.bar_w / 2];
    check(((mid >> 16) & 255) > ((mid >> 8) & 255) && (mid & 255) > ((mid >> 8) & 255), "the IIDX bar is drawn in the game's purple and pink");
    check(iidx_theme().fade == 0.0 && vortex_theme().fade > 0.5, "the IIDX art keeps the title's own colors to the bottom edge, the Vortex art still fades under its bar");

    splash_set_theme(vortex_theme());
    SplashLayout portrait = splash_layout(1920, 1080);
    check(portrait.box.backdrop, "the Vortex art still shows whole over a backdrop on a landscape screen");
    std::fill(px.begin(), px.end(), 0u);
    splash_paint_bar(px.data(), 1920, 1080, 1.0);
    uint32_t green = px[size_t(portrait.bar_y + portrait.bar_h / 2) * 1920 + portrait.bar_x + portrait.bar_w / 2];
    check(((green >> 8) & 255) > ((green >> 16) & 255), "the Vortex bar stays green");
}

static void test_game_kind() {
    check(game_kind_of(L"soundvoltex.dll") == GameKind::Vortex, "the Vortex game DLL is recognised");
    check(game_kind_of(L"bm2dx.dll") == GameKind::Iidx, "the IIDX game DLL is recognised");
    check(game_kind_of(L"BM2DX.DLL") == GameKind::Iidx, "game DLL names match regardless of case");
    check(game_kind_of(L"C:\\Games\\x\\modules\\bm2dx.dll") == GameKind::Iidx, "a full module path is matched by its file name");
    check(game_kind_of(L"gamemdx.dll") == GameKind::Unknown, "a game spicefast does not know stays unknown");
    check(game_kind_of(nullptr) == GameKind::Unknown, "no name is unknown");
    check(std::wstring(game_model(GameKind::Vortex)) == L"KFC", "Vortex caches are keyed by its model");
    check(std::wstring(game_model(GameKind::Iidx)) == L"LDJ", "IIDX caches are keyed by its model");
    std::wstring root = cache_root();
    check(!root.empty() && root.back() == L'\\', "the cache root is a folder path");
    std::wstring v = game_cache_dir(GameKind::Vortex), i = game_cache_dir(GameKind::Iidx);
    check(v.rfind(root, 0) == 0 && i.rfind(root, 0) == 0, "every game caches inside the one cache folder");
    check(v != i, "two games never share cache entries");
    check(v.back() == L'\\' && i.back() == L'\\', "game cache folders are folder paths");
    check(game_cache_dir(GameKind::Unknown) == root, "an unknown game only uses the shared folder");
    set_current_game(GameKind::Iidx);
    check(cache_dir() == i, "the running game's cache folder follows the detected game");
    set_current_game(GameKind::Unknown);

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"spicefast-gameid-" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    check(game_in_folder(dir) == GameKind::Unknown, "a folder without a game DLL is unknown");
    CreateDirectoryW((dir + L"\\modules").c_str(), nullptr);
    HANDLE f = CreateFileW((dir + L"\\modules\\bm2dx.dll").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    CloseHandle(f);
    check(game_in_folder(dir) == GameKind::Iidx, "an IIDX data folder is recognised by modules\\bm2dx.dll");
    check(game_in_folder(dir + L"\\") == GameKind::Iidx, "a trailing slash on the folder is fine");
    DeleteFileW((dir + L"\\modules\\bm2dx.dll").c_str());
    f = CreateFileW((dir + L"\\soundvoltex.dll").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    CloseHandle(f);
    check(game_in_folder(dir) == GameKind::Vortex, "a game DLL beside spice64.exe is recognised too");
    DeleteFileW((dir + L"\\soundvoltex.dll").c_str());
    RemoveDirectoryW((dir + L"\\modules").c_str());
    RemoveDirectoryW(dir.c_str());
}

static RefreshJudge::State run_frames(RefreshJudge &j, double fps, int frames, double &t, int hitch_at = -1) {
    RefreshJudge::State s = RefreshJudge::Pending;
    for (int i = 0; i < frames && s == RefreshJudge::Pending; i++) {
        t += 1.0 / fps + (i == hitch_at ? 0.05 : 0.0);
        s = j.feed(t);
    }
    return s;
}

static void test_refresh_judge() {
    double t = 0;
    RefreshJudge exact(119.982);
    check(run_frames(exact, 119.982, 1000, t) == RefreshJudge::Exact, "a game drawing at the display's rate uses the rate Windows reports");
    check(exact.frames() <= 80, "the rate is confirmed in well under a second");
    check(std::fabs(exact.measured() - 119.982) < 0.01, "the frame rate the game drew at is reported");
    t = 0;
    RefreshJudge pending(120.0);
    check(run_frames(pending, 120.0, 60, t) == RefreshJudge::Pending, "the rate is not decided before enough frames are seen");
    t = 0;
    RefreshJudge uncapped(120.0);
    check(run_frames(uncapped, 127.0, 5000, t) == RefreshJudge::Stock, "a game drawing faster than the display measures as usual");
    t = 0;
    RefreshJudge half(120.0);
    check(run_frames(half, 60.0, 5000, t) == RefreshJudge::Stock, "a game drawing at half the display rate measures as usual");
    t = 0;
    RefreshJudge hitch(120.0);
    check(run_frames(hitch, 120.0, 5000, t, 30) == RefreshJudge::Exact && hitch.frames() <= 80, "one slow frame does not delay the decision");
    t = 0;
    RefreshJudge skipping(120.0);
    RefreshJudge::State st = RefreshJudge::Pending;
    for (int i = 0; i < 5000 && st == RefreshJudge::Pending; i++) {
        t += (i % 4 == 3) ? 2.0 / 120.0 : 1.0 / 120.0;
        st = skipping.feed(t);
    }
    check(st == RefreshJudge::Stock, "a game that misses every fourth refresh measures as usual");
    {
        RefreshJudge jittery(120.0);
        uint32_t seed = 777;
        RefreshJudge::State js = RefreshJudge::Pending;
        int i = 0;
        for (; i < 5000 && js == RefreshJudge::Pending; i++) {
            seed = seed * 1664525u + 1013904223u;
            double noise = (double(seed >> 8) / double(1u << 24) - 0.5) * 2 * 0.0025;
            js = jittery.feed(i / 120.0 + noise);
        }
        check(js == RefreshJudge::Exact, "a game whose frames jitter around each refresh, as with a recorder hooked in, still uses the display's rate");
        check(i <= 600, "jittery frames are confirmed within five seconds");
    }
    t = 0;
    RefreshJudge unknown(0.0);
    check(unknown.feed(0.01) == RefreshJudge::Stock, "an unknown display rate measures as usual");
    t = 0;
    RefreshJudge done(120.0);
    run_frames(done, 120.0, 1000, t);
    check(done.feed(t + 1) == RefreshJudge::Exact, "a decision does not change afterwards");
    check(std::fabs(refresh_hz(119982, 1000) - 119.982) < 1e-9, "the display rate is the exact fraction Windows reports");
    check(refresh_hz(120, 0) == 0.0, "a rate with no denominator is unknown");
}

static double game_average(const std::vector<double> &times, int warm) {
    double sum = 0;
    int count = 0;
    for (size_t i = warm + 358; i < times.size(); i++) {
        sum += 358.0 / (times[i] - times[i - 358]);
        count++;
    }
    return count ? sum / count : 0.0;
}

static std::vector<double> frame_times(double hz, int frames, double jitter, int missed_at = -1, double stall = 0) {
    std::vector<double> out;
    uint32_t seed = 12345;
    int vsync = 0;
    for (int i = 0; i < frames; i++) {
        if (i == missed_at) vsync++;
        seed = seed * 1664525u + 1013904223u;
        double noise = (double(seed >> 8) / double(1u << 24) - 0.5) * 2 * jitter;
        out.push_back(vsync / hz + noise + (i >= missed_at && missed_at >= 0 ? stall : 0));
        vsync++;
    }
    return out;
}

static void test_cadence_fit() {
    const double hz = 120.0067;
    auto clean = frame_times(hz, 2860, 0.0004);
    CadenceFit fit;
    for (double t : clean) fit.feed(t);
    check(std::fabs(fit.hz() / hz - 1) < 3e-6, "steady frames give the display rate within a few millionths");
    check(fit.span() > 23, "the fit covers the whole steady run");

    auto missed = frame_times(hz, 2860, 0.0004, 1500);
    CadenceFit fit2;
    for (double t : missed) fit2.feed(t);
    check(std::fabs(fit2.hz() / hz - 1) < 3e-6, "a dropped frame does not change the display rate");
    check(fit2.dropped() == 1, "a dropped frame is counted");
    check(std::fabs(game_average(missed, 460) / hz - 1) > 100e-6, "a dropped frame throws off the game's own measurement");

    auto stalled = frame_times(hz, 2860, 0.0004, 600, 0.0031);
    CadenceFit fit3;
    for (double t : stalled) fit3.feed(t);
    check(fit3.span() < 20 && fit3.span() > 15, "frames off the display's beat start a new steady run");

    CadenceFit unsynced;
    uint32_t seed = 7;
    double when = 0;
    for (int i = 0; i < 3000; i++) {
        seed = seed * 1664525u + 1013904223u;
        when += 0.005 + 0.007 * double(seed >> 8) / double(1u << 24);
        unsynced.feed(when);
    }
    double got = 0;
    check(!vblank_rate(unsynced, got), "timestamps not locked to a steady beat give no rate");

    std::vector<double> real;
    double at = 0;
    for (int i = 0; i < 20; i++) real.push_back(at += 0.0055 + 0.0001 * (i % 15));
    double base = at;
    for (double t : frame_times(hz, 2400, 0.0009)) real.push_back(base + 0.009 + t);
    CadenceFit fit4;
    for (double t : real) fit4.feed(t);
    check(fit4.span() > 19, "early frames drawn before the game locks to the display do not break the fit");
    check(std::fabs(fit4.hz() / hz - 1) < 5e-6, "frames timed loosely by the game still give the display rate");

    auto late = frame_times(hz, 2860, 0.0009);
    for (size_t i = 700; i < late.size(); i += 400) late[i] += 0.0035;
    CadenceFit fit5;
    for (double t : late) fit5.feed(t);
    check(fit5.span() > 23 && fit5.dropped() == 0, "a frame that runs late without missing the display's beat does not restart the fit");

    CadenceFit vblanks;
    auto ticks = frame_times(hz, 360, 0.0001);
    for (size_t i = 0; i < ticks.size(); i++) {
        vblanks.feed(ticks[i]);
        if (i == 64 + 120) check(!vblank_rate(vblanks, got), "a second of vblanks is not enough to trust");
    }
    check(vblank_rate(vblanks, got) && std::fabs(got / hz - 1) < 5e-6, "two seconds of vblanks give the display rate within a few millionths");
    check(vblank_matches(120.0068, 120.0), "a vblank rate a few millionths from the display's nominal rate is used");
    check(!vblank_matches(60.0034, 120.0) && !vblank_matches(240.0136, 120.0), "a vblank rate at half or double the display's rate is never used");
    check(!vblank_matches(120.0068, 0.0), "a vblank rate is never used when the display's rate is unknown");
    std::vector<double> halved;
    for (int i = 0; i < 70; i++) halved.push_back(2.0 * i / hz);
    double resume = halved.back();
    for (double t : frame_times(hz, 600, 0.0001)) halved.push_back(resume + 1.0 / hz + t);
    CadenceFit recovers;
    for (double t : halved) recovers.feed(t);
    check(vblank_rate(recovers, got) && std::fabs(got / hz - 1) < 5e-6, "a fit that started while every other vblank was skipped recovers the full rate");
    CadenceFit drifting;
    auto steady = frame_times(hz, 400, 0.0001);
    for (double t : steady) drifting.feed(t);
    check(vblank_rate(drifting, got), "a steady run gives a rate");
    double tail = steady.back();
    bool withdrawn = false;
    for (int i = 1; i <= 140 && !withdrawn; i++) {
        drifting.feed(tail + (i - 0.5) / hz);
        drifting.feed(tail + i / hz);
        withdrawn = !vblank_rate(drifting, got);
    }
    check(withdrawn, "a fit that most new samples disagree with stops giving a rate while it measures again");
    auto paused = frame_times(hz, 420, 0.0001, 200);
    CadenceFit through_pause;
    for (double t : paused) through_pause.feed(t);
    check(vblank_rate(through_pause, got) && std::fabs(got / hz - 1) < 5e-6 && through_pause.dropped() == 1, "a vblank missed while the game is busy does not change the rate");
    double origin = 0, period = 0;
    check(vblanks.phase_line(origin, period) && std::fabs(1.0 / period - hz) < 0.001 && vblanks.hz_error() > 0 && vblanks.hz_error() < 0.001,
          "a steady vblank stream gives both its exact phase and a small statistical uncertainty");
    CadenceFit noisy_vb;
    for (double t : frame_times(hz, 290, 0.0015)) noisy_vb.feed(t);
    check(!vblank_rate(noisy_vb, got), "a noisy vblank stream is not trusted at two seconds before its uncertainty shrinks");
    for (double t : frame_times(hz, 1200, 0.0015)) noisy_vb.feed(t + 290.0 / hz);
    check(vblank_rate(noisy_vb, got) && std::fabs(got / hz - 1) < 1e-4, "a noisy vblank stream is trusted once enough refreshes bring its uncertainty down");
    CadenceFit monitor;
    uint32_t ms = 5;
    bool quick = false;
    for (int i = 0; i < 120 * 3; i++) {
        ms = ms * 1664525u + 1013904223u;
        monitor.feed(i / hz + (double(ms >> 8) / double(1u << 24) - 0.5) * 0.00006);
        if (i == 120 * 3 - 1) quick = vblank_rate(monitor, got) && std::fabs(got / hz - 1) < 5e-6;
    }
    check(quick, "a real monitor's steady vblanks are trusted within three seconds at its exact rate");

    {
        const double h120 = 120.0;
        CadenceFit stepped;
        uint32_t s = 17;
        bool bad_accept = false;
        bool recovered = false;
        for (int i = 0; i < 450; i++) {
            s = s * 1664525u + 1013904223u;
            double jitter = (double(s >> 8) / double(1u << 24) - 0.5) * 0.00006;
            double shift = i >= 150 ? 0.00015 : 0.0;
            stepped.feed(i / h120 + jitter + shift);
            if (vblank_rate(stepped, got)) {
                if (std::fabs(got - h120) > 0.003) bad_accept = true;
                if (i >= 400 && std::fabs(got - h120) <= 0.001) recovered = true;
            }
        }
        check(!bad_accept, "a permanent 150 us wakeup shift never commits a biased rate");
        check(recovered, "after a permanent 150 us wakeup shift the fit recovers accurately within ~2 s");
    }

    {
        const double h120 = 120.0;
        CadenceFit mid_step;
        uint32_t s = 29;
        bool bad_accept = false;
        bool recovered = false;
        for (int i = 0; i < 440; i++) {
            s = s * 1664525u + 1013904223u;
            double jitter = (double(s >> 8) / double(1u << 24) - 0.5) * 0.00006;
            double shift = i >= 144 ? 0.00015 : 0.0;
            mid_step.feed(i / h120 + jitter + shift);
            if (vblank_rate(mid_step, got)) {
                if (std::fabs(got - h120) > 0.003) bad_accept = true;
                if (i >= 400 && std::fabs(got - h120) <= 0.001) recovered = true;
            }
        }
        check(!bad_accept, "a 150 us wakeup shift right at the midpoint never commits a biased rate");
        check(recovered, "after a midpoint wakeup shift the fit recovers accurately within ~2 s");
    }

    {
        const double h120 = 120.0;
        CadenceFit startup_step;
        uint32_t s = 41;
        for (int i = 0; i < 450; i++) {
            s = s * 1664525u + 1013904223u;
            double jitter = (double(s >> 8) / double(1u << 24) - 0.5) * 0.00006;
            double shift = i >= 140 ? 0.00025 : 0.0;
            startup_step.feed(i / h120 + jitter + shift);
        }
        check(vblank_rate(startup_step, got) && std::fabs(got - h120) <= 0.001, "a pre-check startup disturbance is discarded so the clean suffix commits accurately");
        VBlankEstimate est{};
        check(vblank_estimate(startup_step, est) && std::fabs(est.hz - h120) <= 0.001 && est.span >= 2.0 && 3.0 * est.hz_error <= 0.003,
              "vblank_estimate returns rate, span, error and phase from the clean post-step suffix");
        double est_period = 1.0 / est.hz;
        double t_post = 360.0 / h120 + 0.00025;
        double phase = (t_post - est.origin) / est_period;
        double phase_err = std::fabs(phase - std::round(phase)) * est_period;
        check(phase_err < 0.00002, "vblank_estimate origin matches the post-step phase modulo one period");
        FrameRun post;
        for (int i = 360; i < 450; i++) post.feed_sync(i / h120 + 0.00025 + 0.0004, true);
        double fhz = 0, fspan = 0;
        check(post.locked_sync(est.hz, est.origin, fhz, fspan), "post-step synced frames lock cleanly onto the clean suffix phase line");
    }

    {
        const double h120 = 120.0066;
        CadenceFit small_step;
        uint32_t s = 53;
        for (int i = 0; i < 624; i++) {
            s = s * 1664525u + 1013904223u;
            double jitter = (double(s >> 8) / double(1u << 24) - 0.5) * 0.00006;
            double shift = i >= 564 ? 0.000047 : 0.0;
            small_step.feed(i / h120 + jitter + shift);
        }
        check(vblank_rate(small_step, got) && std::fabs(got - h120) <= 0.003, "a tiny 47 us real-monitor shift stays within tolerance and commits promptly");
    }

    {
        const double h120 = 120.0066;
        CadenceFit astra_47;
        uint32_t s = 117;
        bool bad_accept = false;
        bool recovered = false;
        for (int i = 0; i < 440; i++) {
            s = s * 1664525u + 1013904223u;
            double jitter = (double(s >> 8) / double(1u << 24) - 0.5) * 0.00006;
            double shift = i >= 144 ? 0.000047 : 0.0;
            astra_47.feed(i / h120 + jitter + shift);
            if (vblank_rate(astra_47, got)) {
                if (std::fabs(got - h120) > 0.003) bad_accept = true;
                if (i >= 400 && std::fabs(got - h120) <= 0.001) recovered = true;
            }
        }
        check(!bad_accept, "seed 117 +47 us shift at frame 144 never commits more than 0.003 Hz off");
        check(recovered, "seed 117 +47 us shift at frame 144 recovers accurately within ~2 s");
    }

    {
        const double h120 = 120.0;
        CadenceFit astra_two;
        uint32_t s = 17;
        bool bad_accept = false;
        bool recovered = false;
        for (int i = 0; i < 700; i++) {
            s = s * 1664525u + 1013904223u;
            double jitter = (double(s >> 8) / double(1u << 24) - 0.5) * 0.00006;
            double shift = (i >= 224 ? 0.00015 : 0.0) + (i >= 424 ? 0.00015 : 0.0);
            astra_two.feed(i / h120 + jitter + shift);
            if (vblank_rate(astra_two, got)) {
                if (std::fabs(got - h120) > 0.003) bad_accept = true;
                if (i >= 675 && std::fabs(got - h120) <= 0.001) recovered = true;
            }
        }
        check(!bad_accept, "seed 17 two +150 us shifts at frames 224 and 424 never commit more than 0.003 Hz off");
        check(recovered, "seed 17 two +150 us shifts recover accurately within ~2 s after the second shift");
        VBlankEstimate est{};
        bool ok = vblank_estimate(astra_two, est);
        double est_period = ok && est.hz > 0 ? 1.0 / est.hz : 0.0;
        double t_post = 650.0 / h120 + 0.00030;
        double phase = est_period > 0 ? (t_post - est.origin) / est_period : 0.5;
        double phase_err = est_period > 0 ? std::fabs(phase - std::round(phase)) * est_period : 1.0;
        check(ok && phase_err < 0.00002, "origin after two +150 us shifts matches the post-second-step phase modulo one period");
    }
}

static void test_commit_decision() {
    struct Probe {
        bool ok;
        int calls;
    };
    auto check_fn = [](void *ctx) -> bool {
        auto *p = static_cast<Probe *>(ctx);
        p->calls++;
        return p->ok;
    };
    Probe fail{false, 0};
    check(decide_commit(true, true, false, check_fn, &fail) == CommitAction::Wait && fail.calls == 1,
          "verify mode runs final display validation before logging would commit");
    Probe pass{true, 0};
    check(decide_commit(true, true, false, check_fn, &pass) == CommitAction::VerifyLog && pass.calls == 1,
          "verify mode logs would commit once final validation passes");
    Probe repeat{true, 0};
    check(decide_commit(true, true, true, check_fn, &repeat) == CommitAction::Wait && repeat.calls == 0,
          "verify mode skips repeated validation after already logging");
    Probe real_fail{false, 0};
    check(decide_commit(true, false, false, check_fn, &real_fail) == CommitAction::Wait && real_fail.calls == 1,
          "real mode waits when final validation fails");
    Probe real_pass{true, 0};
    check(decide_commit(true, false, false, check_fn, &real_pass) == CommitAction::Commit && real_pass.calls == 1,
          "real mode commits when final validation passes");
    Probe unlocked{true, 0};
    check(decide_commit(false, false, false, check_fn, &unlocked) == CommitAction::Wait && unlocked.calls == 0,
          "unlocked frames never run final validation");
}

static void test_font_memo() {
    FontMemo memo;
    LOGFONTA a{}, b{};
    a.lfHeight = 24;
    std::memcpy(a.lfFaceName, "Face A", 7);
    b = a;
    b.lfWeight = 700;
    int probes = 0;
    auto probe = [&](uint32_t size, uint32_t check) {
        return [&probes, size, check](FontIdentity &id) {
            probes++;
            id.size = size;
            id.check = check;
            return true;
        };
    };
    int h1 = 0, h2 = 0;
    FontIdentity id{};
    check(memo.get(&h1, a, id, probe(100, 7)) && probes == 1 && id.size == 100 && id.check == 7, "font memo probes a new font");
    id = {};
    check(memo.get(&h1, a, id, probe(999, 9)) && probes == 1 && id.size == 100 && id.check == 7, "font memo reuses the identity for the same handle and LOGFONT");
    check(memo.get(&h1, b, id, probe(200, 8)) && probes == 2 && id.size == 200 && id.check == 8, "font memo probes again when a handle is reused with another LOGFONT");
    check(memo.get(&h2, a, id, probe(300, 6)) && probes == 3 && id.size == 300 && id.check == 6, "font memo keys on the handle, not only the LOGFONT");
    auto failing = [&probes](FontIdentity &) {
        probes++;
        return false;
    };
    int h3 = 0;
    check(!memo.get(&h3, a, id, failing) && probes == 4, "font memo reports a failed probe");
    check(memo.get(&h3, a, id, probe(400, 5)) && probes == 5 && id.size == 400, "font memo does not remember failures");
    memo.clear();
    check(memo.get(&h1, a, id, probe(500, 4)) && probes == 6 && id.size == 500, "a newly added font makes every font be probed again");
}

static std::mutex opened_lock;
static std::vector<std::wstring> opened_paths;
static std::set<DWORD> opener_threads;

static bool fake_open(const std::wstring &path) {
    Sleep(1);
    std::lock_guard<std::mutex> g(opened_lock);
    opened_paths.push_back(path);
    opener_threads.insert(GetCurrentThreadId());
    return path.find(L"missing") == std::wstring::npos;
}

static void test_boot_files() {
    const std::wstring root = L"C:\\Games\\Rhythm";
    BootFiles boot(root);
    check(boot.record(L"C:\\Games\\Rhythm\\data\\sound\\01000.ifs"), "a game file opened during boot is remembered");
    check(!boot.record(L"c:\\games\\RHYTHM\\DATA\\sound\\01000.IFS"), "the same file in other letter case is remembered once");
    check(!boot.record(L"C:\\Users\\someone\\Documents\\notes.txt"), "a file outside the game folder is never remembered");
    check(!boot.record(L"C:\\Games\\RhythmOther\\data\\a.ifs"), "a neighbouring folder with a similar name is not the game folder");
    check(!boot.record(L"C:\\Games\\Rhythm"), "the game folder itself is not a file");
    check(boot.record(L"C:\\Games\\Rhythm\\data\\sound\\system\\0\\é.sd9"), "file names outside ASCII are remembered");
    boot.finish();
    check(!boot.record(L"C:\\Games\\Rhythm\\data\\late.ifs"), "files opened after the boot is over are not remembered");
    check(boot.size() == 2, "only the boot's own game files are kept");

    auto back = parse_boot_files(boot.text(), root);
    check(back.size() == 2 && back[0] == L"C:\\Games\\Rhythm\\data\\sound\\01000.ifs" &&
              back[1] == L"C:\\Games\\Rhythm\\data\\sound\\system\\0\\é.sd9",
          "the next boot reads the files back in the order the game opened them");
    check(parse_boot_files(boot.text(), L"D:\\Elsewhere").empty(), "a list from another game folder warms nothing");
    check(parse_boot_files("\x01\x02garbage\r\n\r\nC:\\Games\\Rhythm\\..\\..\\Windows\\x.dll\r\n", root).empty(),
          "a damaged list warms nothing outside the game");
    check(parse_boot_files("", root).empty(), "an empty list warms nothing");

    BootFiles capped(root, 3);
    for (int i = 0; i < 10; i++) capped.record(root + L"\\data\\" + std::to_wstring(i));
    check(capped.size() == 3, "the list stops growing at its limit");

    std::vector<std::wstring> list;
    for (int i = 0; i < 400; i++) list.push_back(root + L"\\data\\" + std::to_wstring(i));
    list.push_back(root + L"\\data\\missing");
    size_t warmed = warm_files(list, 8, fake_open);
    std::set<std::wstring> unique(opened_paths.begin(), opened_paths.end());
    check(opened_paths.size() == list.size() && unique.size() == list.size(), "every listed file is opened exactly once");
    check(warmed == list.size() - 1, "a listed file that no longer exists is skipped");
    check(opener_threads.size() > 1, "the files are opened on several threads at once");
    check(warm_files({}, 8, fake_open) == 0, "an empty list finishes at once");

    int calls = 0;
    auto blocked_twice = [&]() -> HANDLE {
        calls++;
        if (calls <= 2) {
            SetLastError(ERROR_SHARING_VIOLATION);
            return INVALID_HANDLE_VALUE;
        }
        return reinterpret_cast<HANDLE>(42);
    };
    HANDLE got = open_retrying(blocked_twice, [] { return true; }, 1000);
    check(got == reinterpret_cast<HANDLE>(42) && calls == 3, "a game open that collides with the warm-up gets its file once the warm-up lets go");
    calls = 0;
    got = open_retrying(blocked_twice, [] { return false; }, 1000);
    check(got == INVALID_HANDLE_VALUE && calls == 1 && GetLastError() == ERROR_SHARING_VIOLATION,
          "without a warm-up running a sharing failure reaches the game unchanged");
    calls = 0;
    auto missing = [&]() -> HANDLE {
        calls++;
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    };
    got = open_retrying(missing, [] { return true; }, 1000);
    check(got == INVALID_HANDLE_VALUE && calls == 1 && GetLastError() == ERROR_FILE_NOT_FOUND, "a missing file is reported at once");
    auto always_blocked = []() -> HANDLE {
        SetLastError(ERROR_SHARING_VIOLATION);
        return INVALID_HANDLE_VALUE;
    };
    ULONGLONG t0 = GetTickCount64();
    got = open_retrying(always_blocked, [] { return true; }, 100);
    ULONGLONG waited = GetTickCount64() - t0;
    check(got == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION && waited >= 90 && waited < 1000,
          "a file another program keeps locked fails after a short wait");
}

static void test_chart_cache() {
    const size_t size = 64;
    std::vector<uint8_t> a(size, 1), b(size, 2), out(size);
    ChartCache cache(size);
    check(cache.find(10) == nullptr, "an empty cache knows no song");
    cache.put(10, a.data());
    cache.put(20, b.data());
    check(cache.find(10) && std::memcmp(cache.find(10), a.data(), size) == 0, "a song's stats come back as they were stored");
    check(cache.dirty(), "new stats mean the cache file needs writing");

    std::string file = cache.save(7);
    ChartCache next(size);
    check(next.load(file, 7) == 2, "the next boot reads every stored song");
    check(next.find(20) && std::memcmp(next.find(20), b.data(), size) == 0, "stats survive the trip through the file");
    check(next.dirty(), "a song missing from this boot is dropped at the next write");
    next.find(10);
    check(!next.dirty(), "when every song was used and nothing changed the file is left alone");
    ChartCache pruned(size);
    pruned.load(next.save(7), 7);
    check(pruned.size() == 2, "songs used this boot are kept");

    ChartCache only(size);
    only.load(file, 7);
    only.find(20);
    ChartCache after(size);
    check(after.load(only.save(7), 7) == 1 && after.find(10) == nullptr, "songs gone from the game are dropped from the file");

    ChartCache other(size);
    check(other.load(file, 8) == 0 && other.find(10) == nullptr, "stats from another game build are ignored");
    ChartCache wide(size * 2);
    check(wide.load(file, 7) == 0, "stats of another size are ignored");
    std::string bent = file;
    bent[bent.size() / 2] ^= 0x40;
    ChartCache broken(size);
    check(broken.load(bent, 7) == 0, "a damaged file is ignored");
    ChartCache cut(size);
    check(cut.load(file.substr(0, file.size() - 3), 7) == 0, "a cut-off file is ignored");
    check(ChartCache(size).load("", 7) == 0, "a missing file means an empty cache");

    uint8_t song[16] = {1, 2, 3};
    ChartStat stats[3] = {{0, 100, 5}, {-1, 0, 0}, {-1, 0, 0}};
    uint64_t k1 = chart_key(7, song, sizeof(song), stats, 3);
    check(k1 == chart_key(7, song, sizeof(song), stats, 3), "the same song and files give the same key");
    stats[0].mtime = 6;
    check(chart_key(7, song, sizeof(song), stats, 3) != k1, "a chart file written again gives a new key");
    stats[0].mtime = 5;
    stats[0].size = 101;
    check(chart_key(7, song, sizeof(song), stats, 3) != k1, "a chart file of another size gives a new key");
    stats[0].size = 100;
    stats[2].rc = 0;
    check(chart_key(7, song, sizeof(song), stats, 3) != k1, "a new chart file next to the old one gives a new key");
    stats[2].rc = -1;
    song[3] = 9;
    check(chart_key(7, song, sizeof(song), stats, 3) != k1, "changed song data gives a new key");
    song[3] = 0;
    check(chart_key(8, song, sizeof(song), stats, 3) != k1, "another game build gives a new key");
}

static void write_file(const std::wstring &path, const char *text) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD put = 0;
    WriteFile(f, text, DWORD(std::strlen(text)), &put, nullptr);
    CloseHandle(f);
}

static void test_change_tokens() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"spicefast-change-test\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW((dir + L"01000").c_str(), nullptr);
    write_file(dir + L"01000.ifs", "abcd");
    write_file(dir + L"01000\\01000.1", "chart");
    ChangeIndex first;
    check(first.load(dir), "the sound folder can be listed");
    uint64_t archive = first.change(L"01000.ifs"), loose = first.change(L"01000\\01000.1");
    check(archive != 0 && loose != 0, "existing chart files have a change token");
    check(first.change(L"01001.ifs") == 0 && first.change(L"01001\\01001.1") == 0, "missing chart files have none");
    check(first.change(L"01000.IFS") == archive, "letter case does not matter");

    HANDLE f = CreateFileW((dir + L"01000.ifs").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    FILETIME c, a, w;
    GetFileTime(f, &c, &a, &w);
    Sleep(20);
    DWORD put = 0;
    WriteFile(f, "abce", 4, &put, nullptr);
    SetFileTime(f, &c, &a, &w);
    CloseHandle(f);
    ChangeIndex second;
    second.load(dir);
    check(second.change(L"01000.ifs") != archive, "a chart rewritten with its old size and modification time is noticed");
    check(second.change(L"01000\\01000.1") == loose, "untouched charts keep their token");
    check(!ChangeIndex().load(dir + L"nowhere\\"), "a missing sound folder cannot be listed");

    uint64_t before = second.change(L"01000.ifs");
    CreateHardLinkW((dir + L"01000\\alias.bin").c_str(), (dir + L"01000.ifs").c_str(), nullptr);
    HANDLE g = CreateFileW((dir + L"01000\\alias.bin").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    GetFileTime(g, &c, &a, &w);
    Sleep(20);
    WriteFile(g, "abcf", 4, &put, nullptr);
    SetFileTime(g, &c, &a, &w);
    CloseHandle(g);
    ChangeIndex third;
    third.load(dir);
    check(third.change(L"01000.ifs") != before, "a chart rewritten through another name for the same file is noticed");
    DeleteFileW((dir + L"01000\\alias.bin").c_str());

    DeleteFileW((dir + L"01000\\01000.1").c_str());
    RemoveDirectoryW((dir + L"01000").c_str());
    DeleteFileW((dir + L"01000.ifs").c_str());
    RemoveDirectoryW(dir.c_str());
}


static void test_font_prep() {
    std::vector<uint8_t> a(5000), b(5000), c(7000);
    for (size_t i = 0; i < a.size(); i++) a[i] = uint8_t(i * 7);
    b = a;
    b[4999] ^= 1;
    for (size_t i = 0; i < c.size(); i++) c[i] = uint8_t(i * 13);
    check(font_hash(a.data(), a.size()) == font_hash(a.data(), a.size()) && font_hash(a.data(), a.size()) != font_hash(b.data(), b.size()),
          "font hashes are stable and tell apart fonts that differ in one byte");

    std::vector<FontSeen> list = {{a.size(), font_hash(a.data(), a.size()), L"data\\font\\\u3042.ttc"}, {c.size(), font_hash(c.data(), c.size()), L"data\\font\\c.ttf"}};
    auto back = load_fonts(save_fonts(list));
    check(back.size() == 2 && back[0].size == a.size() && back[0].hash == list[0].hash && back[0].path == list[0].path && back[1].path == list[1].path,
          "the list of fonts the game registered survives a save and load, including non-ASCII names");
    check(load_fonts("garbage\n12 x\n").empty(), "a damaged font list prepares nothing");

    FontPrep prep;
    prep.expect(list);
    int fake_a = 1, fake_c = 2;
    prep.provide(0, a, &fake_a, 3);
    prep.provide(1, c, &fake_c, 1);
    uint32_t count = 0;
    check(prep.claim(b.data(), uint32_t(b.size()), &count, 0) == nullptr, "a font whose bytes differ from the prepared one is registered by the game itself");
    check(prep.claim(a.data(), uint32_t(a.size()), &count, 0) == &fake_a && count == 3, "a font the game registers again is handed the copy prepared before it asked, with its font count");
    check(prep.claim(a.data(), uint32_t(a.size()), &count, 0) == nullptr, "a prepared font is handed out only once");
    auto left = prep.unclaimed();
    check(left.size() == 1 && left[0] == &fake_c, "fonts the game never asked for are released after boot");

    FontPrep late;
    late.expect(list);
    std::thread worker([&] {
        Sleep(30);
        late.provide(0, a, &fake_a, 1);
    });
    check(late.claim(a.data(), uint32_t(a.size()), &count, 2000) == &fake_a, "the game waits for a font that is still being prepared");
    worker.join();
    check(late.claim(c.data(), uint32_t(c.size()), &count, 20) == nullptr, "the game registers a font itself when its preparation does not finish in time");
    late.provide(1, c, &fake_c, 1);
    left = late.unclaimed();
    check(left.size() == 1 && left[0] == &fake_c, "a font prepared after the game gave up on it is still released");

    FontPrep ended;
    ended.expect(list);
    ended.unclaimed();
    check(!ended.provide(0, a, &fake_a, 1), "a font prepared after boot has ended is not kept, so it can be released");

    FontPrep failed;
    failed.expect(list);
    failed.provide(0, {}, nullptr, 0);
    check(failed.claim(a.data(), uint32_t(a.size()), &count, 1000) == nullptr && failed.unclaimed().empty(), "a font that could not be prepared is registered by the game itself");

    FontPrep record;
    record.seen(a.data(), uint32_t(a.size()));
    record.seen(c.data(), uint32_t(c.size()));
    auto seen = record.calls();
    check(seen.size() == 2 && seen[0].size == a.size() && seen[0].hash == list[0].hash && seen[1].hash == list[1].hash, "each font the game registers is remembered in order");
}

static void test_sound_ids() {
    auto ids = sound_ids({L"01000.ifs", L"01000-p0.ifs", L"01000", L"01001.IFS", L"abc", L"1234.ifs", L"99999x", L"02000-p0.ifs", L"03000.1"});
    check(ids == std::vector<int>({1000, 1001, 2000, 3000}), "song numbers are read from the sound folder's file and folder names, once each, in order");
    check(sound_ids({}).empty(), "an empty sound folder names no songs");
}

static void test_outline_pass() {
    uint32_t seed = 7;
    auto next = [&] { return seed = seed * 1664525u + 1013904223u; };
    bool same = true;
    int cases = 0;
    for (int round = 0; round < 300; round++) {
        int pitch4 = 8 + int(next() % 40), rows = 8 + int(next() % 40);
        int x0 = int(next() % 4), y0 = int(next() % 4);
        int w = int(next() % (pitch4 - x0 + 1)), h = int(next() % (rows - y0 + 1));
        int passes = 1 + int(next() % 3);
        uint32_t strength = next() % 256, color = next() & (round % 2 ? 0xffffffffu : 0x00ffffffu);
        std::vector<uint32_t> a(size_t(pitch4) * rows);
        for (auto &px : a) px = (next() % 3 == 0) ? 0 : next();
        auto b = a;
        outline_reference(a.data(), pitch4 * 4, x0, y0, w, h, passes, strength, color);
        outline_fast(b.data(), pitch4 * 4, x0, y0, w, h, passes, strength, color);
        same = same && a == b;
        cases++;
    }
    check(same && cases == 300, "the fast outline pass gives the same pixels as the game's own loop");
    std::vector<uint32_t> one = {0xff000000u, 0, 0, 0};
    outline_reference(one.data(), 8, 0, 0, 2, 2, 1, 255, 0x123456);
    check(one[0] == 0x00123456u && one[1] == 0xff123456u && one[2] == 0xff123456u && one[3] == 0xff123456u,
          "an outline pass takes the strongest neighbour and leaves out the pixel itself");
}

static void test_upload_queue() {
    int dev, a, b, c, x, y;
    UploadQueue q;
    check(!q.active(), "uploads go straight through outside a deferral scope");
    q.enter();
    check(q.active(), "uploads are held inside a deferral scope");
    check(q.add(&dev, &a, &x), "the first upload of a texture pair is held");
    check(!q.add(&dev, &a, &x), "a repeated upload of the same pair is merged into the held one");
    check(q.add(&dev, &b, &y), "a different pair is held separately");
    check(q.add(&dev, &a, &y), "the same source sent to another texture is held separately");
    q.enter();
    q.add(&dev, &c, &x);
    check(!q.leave(), "an inner scope does not send anything");
    check(q.active(), "the outer scope still holds uploads");
    check(q.leave(), "the outermost scope sends the held uploads");
    auto sent = q.take();
    check(sent.size() == 4 && sent[0].src == &a && sent[0].dst == &x && sent[1].src == &b && sent[2].dst == &y && sent[3].src == &c,
          "held uploads are sent once each in their original order");
    check(q.take().empty() && !q.active(), "nothing is held after sending");
    q.enter();
    check(q.add(&dev, &a, &x), "a pair sent earlier is held again in a later scope");
    q.leave();
    q.take();
}

static std::vector<double> drawn(double hz, double seconds, double jitter, uint32_t seed, int skip_every = 0) {
    std::vector<double> out;
    int total = int(seconds * hz);
    for (int i = 0; i < total; i++) {
        seed = seed * 1664525u + 1013904223u;
        if (skip_every && i % skip_every == skip_every - 1) continue;
        out.push_back(0.4 + i / hz + (double(seed >> 8) / double(1u << 24) - 0.5) * 2 * jitter);
    }
    return out;
}

static bool locked(const std::vector<double> &times, double vblank_hz) {
    FrameRun run;
    for (double t : times) run.feed(t);
    double hz = 0, span = 0;
    return run.locked(vblank_hz, hz, span);
}

static void test_frame_lock() {
    const double hz = 120.0067;
    bool every = true;
    for (uint32_t seed = 1; seed <= 40; seed++) every = locked(drawn(hz, 4.0, 0.0009, seed), hz) && every;
    check(every, "a game drawing one frame per refresh is confirmed every time, even with loosely timed frames");
    check(!locked(drawn(hz, 6.0, 0.0009, 5, 240), hz), "a game that misses a refresh every two seconds draws fewer frames than the display and is never confirmed");
    bool stalled = true;
    for (uint32_t seed = 1; seed <= 20; seed++) stalled = !locked(drawn(hz, 3.5, 0.0009, seed, 60), hz) && stalled;
    check(stalled, "a game stalled for one refresh every half second is never confirmed");
    double got = 0, span = 0;
    FrameRun skipping;
    for (double t : drawn(hz, 4.0, 0.0002, 5, 60)) skipping.feed(t);
    check(!skipping.locked(hz, got, span), "a game missing one refresh in sixty, drawing 118 fps on a 120 Hz display, is never confirmed");
    auto early = drawn(hz, 6.0, 0.0009, 5);
    early.erase(early.begin() + 200);
    check(locked(early, hz), "after a hitch early in the check, the check still confirms");
    check(!locked(drawn(hz, 6.0, 0.0009, 5, 10), hz), "a game missing every tenth refresh is too unsteady to confirm");
    bool caught = true;
    for (uint32_t seed = 1; seed <= 40; seed++)
        caught = !locked(drawn(119.5, 4.0, 0.0009, seed), hz) && !locked(drawn(119.9, 4.0, 0.0009, seed), hz) && !locked(drawn(120.04, 4.0, 0.0009, seed), hz) && caught;
    check(caught, "a game held to a frame cap instead of the display's refresh is never confirmed");
    check(!locked(drawn(hz / 2, 6.0, 0.0009, 3), hz), "a game drawing every other refresh is never confirmed");
    std::vector<double> doubled;
    for (double t : drawn(hz, 4.0, 0.0001, 3)) {
        doubled.push_back(t);
        doubled.push_back(t + 0.3 / hz);
    }
    check(!locked(doubled, hz), "a game drawing two frames per refresh is never confirmed");
    check(!locked(drawn(hz, 2.5, 0.0009, 3), hz), "less than three seconds of frames is not enough to confirm");
    check(!locked(drawn(hz, 4.0, 0.0009, 3), 0.0), "frames are never confirmed without a vblank rate");
    std::vector<double> settling = {0.0, 0.05, 0.061, 0.2, 0.25};
    for (double t : drawn(hz, 4.0, 0.0009, 4)) settling.push_back(t + 0.3);
    check(locked(settling, hz), "a few uneven frames as the check starts do not stop the confirmation");
    std::vector<double> recovered = drawn(hz, 0.5, 0.0003, 7);
    double t = recovered.back() + 0.01624;
    recovered.push_back(t);
    for (double gap : {7.75, 6.69, 7.04, 7.40, 6.85, 6.95, 8.48, 7.24, 6.61, 8.43, 6.93, 8.08}) recovered.push_back(t += gap / 1000);
    for (double next : drawn(hz, 3.3, 0.0003, 8)) recovered.push_back(next - 0.4 + t + 1 / hz);
    check(locked(recovered, hz), "after a hitch, the game catching up its queued frames does not delay the confirmation");
    std::vector<double> absorbed = drawn(hz, 3.4, 0.0002, 9);
    const double late_ms[] = {0.55, 5.7, 5.1, 3.6, 2.5, 2.0, 0.7};
    for (int i = 0; i < 7; i++) absorbed[50 + i] += late_ms[i] / 1000;
    check(locked(absorbed, hz), "frames that run late but still reach their own refresh do not restart the check");
    std::vector<double> slipped = drawn(hz, 3.4, 0.0002, 9);
    for (int i = 0; i < 4; i++) slipped[50 + i] += late_ms[i] / 1000;
    for (size_t i = 54; i < slipped.size(); i++) slipped[i] += 1 / hz;
    check(!locked(slipped, hz), "frames that end up a whole refresh behind restart the check");
    std::vector<double> extra = drawn(hz, 3.4, 0.0002, 9);
    extra.insert(extra.begin() + 200, extra[199] + 0.3 / hz);
    check(!locked(extra, hz), "an extra frame squeezed into one refresh restarts the check");
    std::vector<double> hidden;
    for (int i = 0; i < 480; i++) hidden.push_back(0.4 + i / hz);
    hidden[30] += 0.0009;
    hidden.erase(hidden.begin() + 200);
    hidden.insert(hidden.begin() + 201, 0.4 + 201.3 / hz);
    check(!locked(hidden, hz), "a lost refresh followed by a catch-up frame is never confirmed, even when the first frame ran late");
    FrameRun carried;
    for (double t : drawn(hz, 20.0, 0.0009, 6)) carried.feed(t);
    carried.clear();
    for (double t : drawn(119.9, 0.6, 0.0009, 6)) carried.feed(t + 21.0);
    check(!carried.locked(hz, got, span), "frames from before the check never count toward confirming it");
    check(vblank_matches(119.982, 120.0), "a display running at the game's own reference rate under a rounded 120 Hz mode is used");
    check(early_commit_open(0, 4, 100, 2400), "the first round can still commit early");
    check(early_commit_open(1, 4, 100, 2400) && early_commit_open(3, 4, 100, 2400), "a retry round commits early once its own frames confirm the rate");
    check(!early_commit_open(4, 4, 100, 2400), "after the game's last round nothing commits");
    check(!early_commit_open(1, 1, 100, 2400), "in a mode where the game keeps its first round, nothing commits after it");
    check(!early_commit_open(0, 4, 2399, 2400), "the deciding frame of a round never commits early");
    check(early_commit_open(0, 1, 1100, 1200), "a round the game is already averaging can still commit once the frames settle");
    {
        auto game_keeps = [](int32_t frame, int32_t end, int32_t counted, double accum, double sample, double ref, int setting) {
            double kept = 0.0;
            while (frame < end) {
                frame++;
                kept = sample;
                if (frame >= 460) {
                    counted++;
                    accum += sample - ref;
                    if (counted >= int32_t(10 * setting + 0.5)) kept = accum / counted + ref;
                }
            }
            return kept;
        };
        const double display = 60.0000267, dropped = 58.7, ref = 59.9;
        int32_t frame = 1100, counted = 640;
        double accum = counted * (dropped - ref);
        check(std::fabs(game_keeps(1199, 1200, counted, accum, display, ref, 60) - display) > 0.5, "forcing only the last sample leaves the boot's dropped frames in the game's average");
        prepare_commit(frame, 1200, counted);
        check(frame == 1199 && game_keeps(frame, 1200, counted, accum, display, ref, 60) == display, "a commit after the game started averaging stores exactly the display rate");
        frame = 300;
        counted = 0;
        prepare_commit(frame, 2400, counted);
        check(frame == 2399 && game_keeps(frame, 2400, counted, 0.0, 120.0066, 119.982, 120) == 120.0066, "a commit before the game averages stores exactly the display rate");
    }
    RateWindow tdj = monitor_window(true, 119.0, 121.0);
    check(tdj.contains(120.0066) && tdj.contains(119.982) && tdj.contains(119.88), "in 120 Hz mode a rate inside the game's own limits is used");
    check(!tdj.contains(60.0) && !tdj.contains(59.94) && !tdj.contains(144.0) && !tdj.contains(121.5), "in 120 Hz mode a rate the game would reject is never used");
    RateWindow ldj = monitor_window(false, 119.0, 121.0);
    check(ldj.contains(60.0) && ldj.contains(59.94) && ldj.contains(60.0034), "in 60 Hz mode a 60 Hz or 59.94 Hz display rate is used");
    check(ldj.contains(75.0) && ldj.contains(120.0066) && ldj.contains(144.0) && ldj.contains(165.0), "in 60 Hz mode any real display rate the game would keep is used");
    check(!ldj.contains(1.0) && !ldj.contains(0.0) && !ldj.contains(-60.0) && !ldj.contains(5000.0) && !ldj.contains(std::nan("")), "a rate no display runs at is never used");
    check(commit_rounds(true, 4) == 4 && commit_rounds(true, 0) == 1 && commit_rounds(false, 4) == 1, "spicefast commits in every round the game will run, and only the first when the game never retries");
    check(!vblank_matches(120.15, 120.0), "a vblank rate well away from the display's mode is never used");

    const double origin = 0.4;
    bool fast_ok = true;
    for (uint32_t seed = 1; seed <= 40; seed++) {
        FrameRun fast;
        for (double t : drawn(hz, 0.55, 0.00008, seed)) fast.feed_sync(t, true);
        double fhz = 0, fspan = 0;
        fast_ok = fast.locked_sync(hz, origin, fhz, fspan) && fspan >= 0.45 && fast_ok;
    }
    check(fast_ok, "a game directly synced to the display confirms in well under a second");

    FrameRun noisy_sync;
    for (double t : drawn(hz, 0.55, 0.0004, 11)) noisy_sync.feed_sync(t, true);
    check(!noisy_sync.locked_sync(hz, origin, got, span), "a directly synced game with high frame jitter waits longer until its uncertainty shrinks");
    for (double t : drawn(hz, 2.0, 0.0004, 12)) noisy_sync.feed_sync(t + 0.55, true);
    check(noisy_sync.locked_sync(hz, origin, got, span), "a jittery directly synced game still confirms once uncertainty is small");

    FrameRun sync_skip;
    for (double t : drawn(hz, 0.7, 0.00005, 5, 40)) sync_skip.feed_sync(t, true);
    check(!sync_skip.locked_sync(hz, origin, got, span), "a directly synced game that skips a refresh never confirms early");

    FrameRun unsync_flag;
    for (double t : drawn(hz, 0.6, 0.00005, 5)) unsync_flag.feed_sync(t, false);
    check(!unsync_flag.locked_sync(hz, origin, got, span), "frames without direct sync proof never take the sub-second path");

    bool fast_caps_caught = true;
    for (uint32_t seed = 1; seed <= 20; seed++) {
        for (double cap : {119.5, 119.9, 120.04}) {
            FrameRun capped;
            for (double t : drawn(cap, 0.8, 0.00005, seed)) capped.feed_sync(t, true);
            fast_caps_caught = !capped.locked_sync(hz, origin, got, span) && fast_caps_caught;
        }
    }
    check(fast_caps_caught, "a frame cap away from the display rate never confirms on the sub-second path");

    FrameRun steady_20s;
    for (double t : drawn(hz, 20.0, 0.0005, 13)) steady_20s.feed(t);
    check(steady_20s.steady_round(hz, got, span) && std::fabs(got - hz) < 0.005, "a steady full round settles after one round instead of retrying three more times");
    FrameRun steady_cap;
    for (double t : drawn(120.0, 20.0, 0.0005, 14)) steady_cap.feed(t);
    check(steady_cap.steady_round(120.0, got, span), "a steady capped full round on a non-120 Hz display also settles after one round");
    FrameRun hitched_round;
    auto hr = drawn(hz, 20.0, 0.0005, 15);
    for (size_t i = 800; i < hr.size(); i++) hr[i] += 0.25;
    for (double t : hr) hitched_round.feed(t);
    check(!hitched_round.steady_round(hz - 0.15, got, span), "a round bent by a hitch does not settle early and lets the game retry cleanly");
    FrameRun short_round;
    for (double t : drawn(hz, 5.0, 0.0005, 16)) short_round.feed(t);
    check(!short_round.steady_round(hz, got, span), "a partial round never counts as a completed steady round");
}

static void test_vblank_pacer() {
    const double hz = 120.0006;
    const double period = 1.0 / hz;

    VBlankPacer synced;
    for (int i = 0; i < 80; i++) {
        double vb = 1.0 + i * period;
        synced.observe_present(vb - 0.001, vb + 0.0001, uint64_t(i + 1), hz, true);
    }
    check(!synced.active(), "a game already synced to the display never engages the vblank pacer");

    VBlankPacer fast_132;
    bool engaged_132 = false;
    for (int i = 0; i < 60; i++) {
        double t = 1.0 + i / 132.0;
        uint64_t seq = uint64_t(std::floor((t - 1.0) * hz)) + 1;
        if (fast_132.observe_present(t - 0.0002, t, seq, hz, true)) engaged_132 = true;
    }
    check(engaged_132 && fast_132.active() && fast_132.unsynced_fps() > 130.0, "an unsynced 132 fps game on a 120 Hz display engages the vblank pacer");
    fast_132.note_paced(100);
    check(fast_132.should_wait(100, true), "the pacer waits when the display has not advanced past the last paced vblank");
    check(!fast_132.should_wait(101, true), "the pacer lets the frame proceed without waiting again once a vblank already elapsed");
    check(!fast_132.should_wait(100, false), "the pacer stops waiting if the display no longer matches the game's rate");
    check(fast_132.note_paced(101), "a frame finishing on the very next vblank counts as synced");
    check(!fast_132.note_paced(103), "a frame that skipped a vblank never counts as synced");
    check(!fast_132.note_paced(103), "a second frame on the same vblank never counts as synced");

    VBlankPacer fast_123;
    for (int i = 0; i < 60; i++) {
        double t = 1.0 + i / 123.2;
        uint64_t seq = uint64_t(std::floor((t - 1.0) * hz)) + 1;
        fast_123.observe_present(t - 0.0002, t, seq, hz, true);
    }
    check(fast_123.active(), "an unsynced 123 fps game on a 120 Hz display also engages the vblank pacer");

    VBlankPacer wrong_display;
    for (int i = 0; i < 60; i++) {
        double t = 1.0 + i / 132.0;
        uint64_t seq = uint64_t(std::floor((t - 1.0) * 144.0)) + 1;
        wrong_display.observe_present(t - 0.0002, t, seq, 144.0, false);
    }
    check(!wrong_display.active(), "a game on a 144 Hz display never engages the vblank pacer");

    VBlankPacer slow_cap;
    for (int i = 0; i < 80; i++) {
        double t = 1.0 + i / 119.5;
        uint64_t seq = uint64_t(std::floor((t - 1.0) * hz)) + 1;
        slow_cap.observe_present(t - 0.0002, t, seq, hz, true);
    }
    check(!slow_cap.active(), "a game capped below the display rate never engages the vblank pacer");

    for (int i = 0; i < 8; i++) {
        double vb = 5.0 + i * period;
        fast_132.observe_present(vb - 0.005, vb, uint64_t(500 + i), hz, true);
    }
    check(!fast_132.active(), "the pacer disengages automatically if native Present starts blocking on vblank again");
}

static void test_present_sync() {
    const double hz = 120.0067;
    const double period = 1.0 / hz;
    PresentSync ps;
    PresentSample s{10, 100, 100, 1.0, true};
    check(!ps.feed(1.0 - 0.001, 1.0, s, hz), "the first hardware present stat primes the tracker");
    s = {11, 101, 101, 1.0 + period, true};
    check(ps.feed(1.0 + period - 0.001, 1.0 + period, s, hz), "a 1-for-1 hardware present and refresh advance is confirmed");
    s = {12, 103, 103, 1.0 + 3 * period, true};
    check(!ps.feed(1.0 + 3 * period - 0.001, 1.0 + 3 * period, s, hz), "a missed hardware refresh is never confirmed");
    s = {13, 103, 103, 1.0 + 3 * period, true};
    check(!ps.feed(1.0 + 3.3 * period - 0.001, 1.0 + 3.3 * period, s, hz), "two presents in the same refresh are never confirmed");
    s = {14, 104, 104, 1.0 + 4 * period, false};
    check(!ps.feed(1.0 + 4 * period - 0.001, 1.0 + 4 * period, s, hz), "unavailable present stats are never confirmed");
    PresentSync mismatch;
    mismatch.feed(1.0 - 0.001, 1.0, {20, 200, 200, 1.0, true}, hz);
    check(!mismatch.feed(1.0 + period - 0.001, 1.0 + period, {21, 201, 201, 1.0 + 0.014, true}, hz),
          "hardware sync timestamps disagreeing with the display rate are never confirmed");
}

static void test_adpcm() {
    static const int16_t kCoefs[7][2] = {
        {256, 0}, {512, -256}, {0, 0}, {192, 64}, {240, 0}, {460, -208}, {392, -232},
    };
    auto test_one = [&](uint16_t channels, uint16_t block_align, uint32_t rate, int blocks, uint32_t tail_bytes, uint32_t seed, int fill = -1) {
        std::vector<uint8_t> wfx_buf(sizeof(WAVEFORMATEX) + 32, 0);
        auto wfx = reinterpret_cast<ADPCMWAVEFORMAT *>(wfx_buf.data());
        wfx->wfx.wFormatTag = WAVE_FORMAT_ADPCM;
        wfx->wfx.nChannels = channels;
        wfx->wfx.nSamplesPerSec = rate;
        wfx->wfx.nBlockAlign = block_align;
        wfx->wfx.wBitsPerSample = 4;
        wfx->wfx.cbSize = 32;
        uint16_t spb = uint16_t(((block_align - 7 * channels) * 2) / channels + 2);
        wfx->wSamplesPerBlock = spb;
        wfx->wNumCoef = 7;
        wfx->wfx.nAvgBytesPerSec = rate * block_align / spb;
        for (int i = 0; i < 7; i++) {
            wfx->aCoef[i].iCoef1 = kCoefs[i][0];
            wfx->aCoef[i].iCoef2 = kCoefs[i][1];
        }
        WAVEFORMATEX pcm{};
        pcm.wFormatTag = WAVE_FORMAT_PCM;
        pcm.nChannels = channels;
        pcm.nSamplesPerSec = rate;
        pcm.wBitsPerSample = 16;
        pcm.nBlockAlign = uint16_t(channels * 2);
        pcm.nAvgBytesPerSec = rate * pcm.nBlockAlign;

        AdpcmFormat fmt{};
        check(adpcm_parse_format(wfx, fmt), "adpcm format header is parsed");
        check(adpcm_pcm_compatible(fmt, &pcm), "16-bit PCM destination is accepted");

        HACMSTREAM stream = nullptr;
        MMRESULT mr = acmStreamOpen(&stream, nullptr, &wfx->wfx, &pcm, nullptr, 0, 0, ACM_STREAMOPENF_NONREALTIME);
        check(mr == 0 && stream != nullptr, "Windows msadp32.acm opens for reference comparison");
        if (mr != 0 || !stream) return;

        uint32_t src_len = uint32_t(blocks) * block_align + tail_bytes;
        std::vector<uint8_t> src(src_len);
        uint32_t rng = seed;
        auto next_u32 = [&] {
            rng = rng * 1664525u + 1013904223u;
            return rng;
        };
        for (size_t off = 0; off < src_len; off += block_align) {
            size_t rem = std::min<size_t>(block_align, src_len - off);
            for (size_t i = 0; i < rem; i++) src[off + i] = uint8_t(next_u32() >> 24);
            for (uint16_t ch = 0; ch < channels && ch < rem; ch++) src[off + ch] = uint8_t((next_u32() >> 24) % 7);
            for (uint16_t ch = 0; ch < channels && size_t(channels + ch * 2 + 1) < rem; ch++) {
                int16_t delta = int16_t(16 + ((next_u32() >> 16) % 1200));
                if ((off / block_align) % 5 == 0) delta = int16_t(int32_t(next_u32() >> 16) - 32768);
                std::memcpy(&src[off + channels + ch * 2], &delta, 2);
            }
            if (fill >= 0) {
                std::memset(&src[off], fill, rem);
                for (uint16_t ch = 0; ch < channels && ch < rem; ch++) src[off + ch] = 0;
                int16_t delta = 30000;
                for (uint16_t ch = 0; ch < channels && size_t(channels + ch * 2 + 1) < rem; ch++) std::memcpy(&src[off + channels + ch * 2], &delta, 2);
            }
        }

        DWORD ref_dst_size = 0;
        acmStreamSize(stream, src_len, &ref_dst_size, ACM_STREAMSIZEF_SOURCE);
        uint32_t got_dst_size = adpcm_dst_size(fmt, src_len);
        check(got_dst_size == ref_dst_size, "adpcm destination size matches msadp32.acm");

        std::vector<uint8_t> ref_dst(ref_dst_size + 64, 0xCC), got_dst(ref_dst_size + 64, 0xCC);
        ACMSTREAMHEADER hdr{};
        hdr.cbStruct = sizeof(hdr);
        hdr.pbSrc = src.data();
        hdr.cbSrcLength = src_len;
        hdr.pbDst = ref_dst.data();
        hdr.cbDstLength = ref_dst_size;
        check(acmStreamPrepareHeader(stream, &hdr, 0) == 0, "acmStreamPrepareHeader succeeds");
        check(acmStreamConvert(stream, &hdr, ACM_STREAMCONVERTF_BLOCKALIGN) == 0, "acmStreamConvert succeeds");
        acmStreamUnprepareHeader(stream, &hdr, 0);
        acmStreamClose(stream, 0);

        uint32_t src_used = 0, dst_used = 0;
        check(adpcm_decode(fmt, src.data(), src_len, got_dst.data(), ref_dst_size, src_used, dst_used), "fast adpcm decode succeeds");
        check(src_used == hdr.cbSrcLengthUsed, "fast adpcm consumes exact same source bytes as msadp32.acm");
        check(dst_used == hdr.cbDstLengthUsed, "fast adpcm produces exact same output bytes as msadp32.acm");
        check(dst_used == 0 || std::memcmp(ref_dst.data(), got_dst.data(), dst_used) == 0, "fast adpcm output is bit-for-bit identical to msadp32.acm");
    };
    test_one(2, 256, 44100, 12, 0, 101);
    test_one(2, 256, 44100, 5, 100, 202);
    test_one(1, 256, 44100, 10, 0, 303);
    test_one(1, 512, 22050, 6, 73, 404);
    test_one(2, 1024, 48000, 4, 0, 505);
    test_one(1, 256, 44100, 2, 0, 606, 0x88);
    test_one(2, 512, 44100, 2, 0, 707, 0x77);
}

static void test_atlas_pack() {
    auto verify_run = [&](int tex_w, int tex_h, int count, uint32_t seed) {
        std::vector<AtlasItem> items;
        AtlasPacker packer;
        uint32_t rng = seed;
        auto next = [&] {
            rng = rng * 1664525u + 1013904223u;
            return rng;
        };
        bool all_same = true;
        for (int i = 0; i < count; i++) {
            int w = 4 + int((next() >> 16) % 44);
            int h = 8 + int((next() >> 16) % 36);
            if (i % 40 == 0) w = 1 + int((next() >> 16) % 6);
            if (i % 55 == 0) h = 1 + int((next() >> 16) % 6);
            int rx = -1, ry = -1, gx = -1, gy = -1;
            int rr = atlas_pack_ref(tex_w, tex_h, items.data(), int(items.size()), w, h, rx, ry);
            int gr = packer.pack(tex_w, tex_h, items.data(), int(items.size()), w, h, gx, gy);
            if (rr != gr || (rr == 0 && (rx != gx || ry != gy))) {
                all_same = false;
                break;
            }
            if (rr == 0) items.push_back({uint32_t(i + 1), rx, ry, w, h});
        }
        return all_same;
    };
    check(verify_run(1024, 1024, 900, 1), "fast atlas packer matches reference on 1024x1024 random glyphs");
    check(verify_run(256, 128, 300, 2), "fast atlas packer matches reference when atlas fills completely");
    check(verify_run(512, 256, 400, 3), "fast atlas packer matches reference with mixed tall and tiny glyphs");
    {
        std::vector<AtlasItem> items;
        AtlasPacker packer;
        int rx = 0, ry = 0, gx = 0, gy = 0;
        check(packer.pack(64, 64, items.data(), 0, 10, 10, gx, gy) == 0 && gx == 0 && gy == 0, "empty atlas places first glyph at origin");
        items.push_back({1, 0, 0, 10, 10});
        check(packer.pack(64, 64, items.data(), 1, 10, 10, gx, gy) == 0 && gx == 11 && gy == 0, "second glyph goes right next to first");
        int reb_before = packer.rebuilds();
        items[0].tag = 99999;
        items.push_back({2, 11, 0, 10, 10});
        check(packer.pack(64, 64, items.data(), 2, 10, 10, gx, gy) == 0 && gx == 22 && gy == 0 && packer.rebuilds() == reb_before, "tag mutation and buffer reallocation do not trigger rebuild");
        items.clear();
        int rr = atlas_pack_ref(64, 64, items.data(), 0, 12, 12, rx, ry);
        int gr = packer.pack(64, 64, items.data(), 0, 12, 12, gx, gy);
        check(rr == gr && rx == gx && ry == gy, "atlas reset is detected cleanly");
        items.push_back({1, 0, 0, 64, 10});
        rr = atlas_pack_ref(64, 64, items.data(), 1, 10, 63, rx, ry);
        gr = packer.pack(64, 64, items.data(), 1, 10, 63, gx, gy);
        check(rr == gr && rr == 1, "oversized glyph fails just like the reference");
    }
}

static void test_glyph_outline_single_call() {
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT font = CreateFontA(-24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH, "Arial");
    HGDIOBJ old = SelectObject(dc, font);
    MAT2 id{{0, 1}, {0, 0}, {0, 0}, {0, 1}};
    bool all_ok = true;
    for (UINT fmt : {UINT(GGO_METRICS), UINT(GGO_BITMAP), UINT(GGO_NATIVE), UINT(GGO_GRAY2_BITMAP), UINT(GGO_GRAY4_BITMAP), UINT(GGO_GRAY8_BITMAP), UINT(GGO_GRAY8_BITMAP | GGO_UNHINTED)}) {
        for (UINT ch : {UINT(' '), UINT('A'), UINT('g'), UINT('8')}) {
            GLYPHMETRICS gm_ref{};
            DWORD needed = GetGlyphOutlineA(dc, ch, fmt, &gm_ref, 0, nullptr, &id);
            for (DWORD sz : {DWORD(2), needed == GDI_ERROR ? DWORD(64) : needed + 16}) {
                std::vector<uint8_t> buf(sz, 0);
                GLYPHMETRICS probe{};
                std::memset(&probe, 0xCD, sizeof(probe));
                DWORD r = GetGlyphOutlineA(dc, ch, fmt, &probe, sz, buf.data(), &id);
                bool old_uncached = (needed == GDI_ERROR || needed > sz);
                DWORD old_stored = (!old_uncached && r != GDI_ERROR) ? needed : 0;

                bool fast_uncached = false;
                DWORD fast_stored = 0;
                if (r == GDI_ERROR) {
                    GLYPHMETRICS scratch{};
                    DWORD n2 = GetGlyphOutlineA(dc, ch, fmt, &scratch, 0, nullptr, &id);
                    fast_uncached = (n2 == GDI_ERROR || n2 > sz);
                } else if (r > sz) {
                    fast_uncached = true;
                } else {
                    fast_stored = r;
                }
                if (old_uncached != fast_uncached || old_stored != fast_stored) all_ok = false;
                if (!fast_uncached && r != GDI_ERROR && r != needed) all_ok = false;
            }
        }
    }
    SelectObject(dc, old);
    DeleteObject(font);
    DeleteDC(dc);
    check(all_ok, "single GetGlyphOutline call matches two-call cacheability and stored byte count across all formats");
}

static std::vector<uint8_t> unhex(const char *s) {
    std::vector<uint8_t> out;
    for (size_t i = 0; s[i] && s[i + 1]; i += 2) {
        char b[3] = {s[i], s[i + 1], 0};
        out.push_back(static_cast<uint8_t>(std::strtoul(b, nullptr, 16)));
    }
    return out;
}

struct FakeServer {
    int requests = 0;
    int status = 200;
    int body_error = 0;
    std::string host = "example.test:80";
    std::string served;
    std::vector<std::string> urls;
};
static FakeServer server;
static std::map<void *, std::string> fake_bodies;

static int fake_request(void *h, uintptr_t method, const char *url, const char *const *, const void *, uintptr_t) {
    server.requests++;
    server.urls.push_back(url ? url : "");
    fake_bodies[h] = server.served;
    return method == 2 ? 0 : -9;
}

static int fake_get(void *h, uintptr_t kind, void *buf, uintptr_t size, const char *name) {
    std::string v;
    if (kind == 1) {
        if (std::strcmp(name, "X-Eamuse-Info") == 0) v = "1-aaaaaaaa-bbbb";
        else if (std::strcmp(name, "X-Compress") == 0) v = "lz77";
        else return -3;
    } else if (kind == 2) {
        if (server.body_error) return server.body_error;
        v = fake_bodies[h];
    } else {
        return -9;
    }
    if (v.size() > size) return -20;
    std::memcpy(buf, v.data(), v.size());
    return static_cast<int>(v.size());
}

static int fake_ctrl(void *, uintptr_t cmd, uintptr_t, uintptr_t) { return cmd == 2 ? server.status : 0; }

static bool fake_origin(void *, std::string &out) {
    out = server.host;
    return true;
}

static int destroyed = 0;
static void fake_destroy(void *h) {
    destroyed++;
    fake_bodies.erase(h);
}

static const char *crate_a = "697aadde3c745dc9a91172192c8d9c32540fcab0c3f0427f4e7f86c13e6d629a26a8d1ab619eb495ba30defc46481b2f465e46887b47d2e9328a01406d0e3535117d2182cbd5a6a4b21f03bbe2dcfbae809a3b1c391e12444abeb78e9323764cda889ad7cf162ec63b4250f323f736d7e2c4a574b34fa6285956f0e66ff017436885f1099acc307b2dbda23a57fde5357aeabe226e84a079f9d10fc10c92730f06d5fcb19dbfb0b60ab86276973e36b21c9e097a0959ce";
static const char *crate_b = "4447e417a22272faae0edb328d47179cf5ac98ce5237197684e6ed0f06b3056adf4921e6ce6064dde06c112dcd40f9f8c24ad1e208d48af9a799a51527a33f2c673ebc879361c934863290e86b4926b85d320e9105a68b1a2c34b5b6d869c87efec7cb80d0f2a08d13efaeb82c1d19090859e51bcd8400e9c9c254500330825d8e775bbfdf06d71050c6d2b7ace94491820d819c16eb65ded3f4a507d947c4c30b1b5c9853d6ffe8b550bd24429367359dc011b9985293";
static const char *crate_c = "369f682143745df190ad103b2380de1a172451b8c0ba636012589c5a624c7f9f6febef83d7bdedecc714efd71cd401075e485b833a6603c7278c064cb79ec9ca610f4ebd756b19b1015b4981f4e6ba94d45f4568411268473ab278ffa911467eecb8a33dce112cc50f7766c4e4ce7795b4b0d100b081a02e6f61c8df2eb2e8097685834aeab34dd52dbda23a57fde53ae6c29a6278c5ed37a82e0fc33e92730f";
static const char *crate_url = "http://example.test/core/?model=LDJ:J:A:A:2026091600&f=IIDX34music.crate";

static std::string game_call(XrpcCache &cache, const char *url, const char *info, const char *compress, const char *body_hex) {
    static int next_handle = 1;
    void *h = reinterpret_cast<void *>(static_cast<uintptr_t>(0x1000 + next_handle++));
    std::string info_line = std::string("X-Eamuse-Info: ") + info;
    std::string comp_line = std::string("X-Compress: ") + compress;
    const char *headers[] = {info_line.c_str(), comp_line.c_str(), nullptr};
    auto body = unhex(body_hex);
    std::string seen;
    int r = cache.request(h, 2, url, headers, body.data(), body.size());
    seen += "request=" + std::to_string(r);
    seen += " status=" + std::to_string(cache.ctrl(h, 2, 0, 0));
    char buf[256];
    for (const char *name : {"X-Eamuse-Info", "X-Compress", "X-Meta", "X-RPCMeta"}) {
        int n = cache.get(h, 1, buf, 0x40, name);
        seen += std::string(" ") + name + "=" + std::to_string(n) + ":" + (n > 0 ? std::string(buf, buf + n) : "");
    }
    int n = cache.get(h, 2, buf, sizeof(buf), nullptr);
    seen += " body=" + std::to_string(n) + ":" + (n > 0 ? std::string(buf, buf + n) : "");
    cache.destroy(h);
    return seen;
}

static void test_xrpc_cache() {
    {
        std::string info = "1-5f3a2b1c-abcd";
        auto body = unhex(crate_a);
        std::vector<uint8_t> plain;
        check(eamuse_decode(info, "lz77", body.data(), body.size(), plain), "an encrypted, compressed server request decodes");
        auto want = unhex("a045807f00000038014363616c6c2e446d6f64656c2e4473726369642e42746167014a4949445833346d757369632e456d6574686f642e4370726f63bebebf000000005c000000154c444a3a4a3a413a413a323032363039313630300000000000000015303132333435363738394142434445463031323300000000000000095a453473414d4e51000000000000000663726174650000000000000231000000");
        check(plain == want, "the decoded request matches the plaintext byte for byte");
        std::vector<uint8_t> junk;
        check(!eamuse_decode("garbage", "lz77", body.data(), body.size(), junk), "a malformed X-Eamuse-Info is rejected");
        check(!eamuse_decode(info, "zip", body.data(), body.size(), junk), "an unknown compression is rejected");
    }
    {
        const char *headers[] = {"Content-Type: x", "X-Eamuse-Info: 1-5f3a2b1c-abcd", "x-compress: lz77", nullptr};
        check(httpac_header(headers, "X-Eamuse-Info") == "1-5f3a2b1c-abcd", "a request header is found by name");
        check(httpac_header(headers, "X-Compress") == "lz77", "header names match without regard to case");
        check(httpac_header(headers, "X-Missing").empty(), "a missing header reads as empty");
        check(httpac_header(nullptr, "X-Eamuse-Info").empty(), "no header list reads as empty");
    }
    {
        check(xrpc_cacheable_url(crate_url), "music.crate is cacheable");
        check(xrpc_cacheable_url("http://x/?model=LDJ:J:A:A:2026091600&f=IIDX33music.crate"), "music.crate of another IIDX version is cacheable");
        check(!xrpc_cacheable_url("http://x/?model=LDJ:J:A:A:2026091600&f=IIDX34pc.common"), "pc.common is never cached");
        check(!xrpc_cacheable_url("http://x/?model=LDJ:J:A:A:2026091600&f=IIDX34music.crater"), "only the exact method name matches");
        check(!xrpc_cacheable_url(nullptr), "no url is not cacheable");
    }
    {
        std::vector<uint8_t> a, b, c;
        auto ba = unhex(crate_a), bb = unhex(crate_b), bc = unhex(crate_c);
        eamuse_decode("1-5f3a2b1c-abcd", "lz77", ba.data(), ba.size(), a);
        eamuse_decode("1-11111111-2222", "lz77", bb.data(), bb.size(), b);
        eamuse_decode("1-5f3a2b1c-abcd", "none", bc.data(), bc.size(), c);
        std::string ka, kb, kc, kd;
        check(xrpc_request_key(crate_url, a, ka) && xrpc_request_key(crate_url, b, kb) && xrpc_request_key(crate_url, c, kc), "request keys are made");
        check(ka == kb, "the same request from a later boot (new tag, encryption key) has the same key");
        check(ka != kc, "a request with different arguments has a different key");
        check(xrpc_request_key("http://other.test/?model=LDJ:J:A:A:2026091600&f=IIDX34music.crate", a, kd) && kd != ka, "a different server has a different key");
        std::vector<uint8_t> bad(a.begin(), a.begin() + 10);
        check(!xrpc_request_key(crate_url, bad, kd), "a truncated request has no key");
    }
    {
        XrpcReply r;
        r.request_ret = 0;
        r.status = 200;
        r.headers = {{"X-Eamuse-Info", 15, "1-aaaaaaaa-bbbb"}, {"X-Meta", -3, ""}};
        r.body_ret = 5;
        r.body = {1, 2, 3, 4, 5};
        r.saved_at = 1234567;
        r.took_ms = 900;
        std::string bytes = xrpc_reply_save("key-1", r);
        XrpcReply back;
        check(xrpc_reply_load(bytes, "key-1", back), "a saved reply loads");
        check(back.status == 200 && back.body == r.body && back.body_ret == 5 && back.headers.size() == 2 && back.headers[0].value == "1-aaaaaaaa-bbbb" &&
                  back.headers[1].ret == -3 && back.saved_at == 1234567 && back.took_ms == 900,
              "a loaded reply matches what was saved");
        check(!xrpc_reply_load(bytes, "key-2", back), "a reply saved for another request is not used");
        check(!xrpc_reply_load(bytes.substr(0, bytes.size() - 1), "key-1", back), "a truncated reply file is not used");
        std::string flipped = bytes;
        flipped[flipped.size() / 2] ^= 0x40;
        check(!xrpc_reply_load(flipped, "key-1", back), "a corrupted reply file is not used");
    }
    {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        std::wstring dir = std::wstring(tmp) + L"sf-xrpc-" + std::to_wstring(GetCurrentProcessId()) + L"\\";
        HttpacApi api{fake_request, fake_get, fake_ctrl, fake_destroy, fake_origin};
        server = {};
        server.served = "reply-one";
        std::string first, second, third;
        {
            XrpcCache boot1(api, dir, false);
            first = game_call(boot1, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(server.requests == 1, "first boot asks the server for music.crate");
            check(boot1.recorded() == 1 && boot1.replayed() == 0, "first boot saves the server's reply");
        }
        server.served = "reply-two";
        {
            XrpcCache boot2(api, dir, false);
            int before = server.requests;
            destroyed = 0;
            second = game_call(boot2, crate_url, "1-11111111-2222", "lz77", crate_b);
            check(server.requests == before, "second boot answers music.crate without contacting the server");
            check(second == first, "the game reads the same status, headers and body as the first boot");
            check(destroyed == 1, "the unused connection is still released");
            check(boot2.replayed() == 1, "the replay is counted");
            game_call(boot2, crate_url, "1-5f3a2b1c-abcd", "none", crate_c);
            check(server.requests == before + 1, "a crate request with other arguments still goes to the server");
            boot2.boot_finished();
            third = game_call(boot2, crate_url, "1-11111111-2222", "lz77", crate_b);
            check(server.requests == before + 2, "after boot, music.crate goes to the server again");
            check(third.find("reply-two") != std::string::npos, "after boot, the game sees the server's current reply");
        }
        {
            XrpcCache boot3(api, dir, false);
            std::string fourth = game_call(boot3, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(fourth.find("reply-two") != std::string::npos, "the next boot replays the refreshed reply");
        }
        {
            server.status = 500;
            XrpcCache boot4(api, dir, false);
            int before = server.requests;
            std::string other = "http://example.test/core/?model=LDJ:J:A:A:2026091600&f=IIDX33music.crate";
            game_call(boot4, other.c_str(), "1-5f3a2b1c-abcd", "lz77", crate_a);
            boot4.boot_finished();
            XrpcCache boot5(api, dir, false);
            game_call(boot5, other.c_str(), "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(server.requests == before + 2, "a failed server reply is never saved or replayed");
            server.status = 200;
        }
        {
            XrpcCache boot6(api, dir, false);
            int before = server.requests;
            std::string other = "http://example.test/core/?model=LDJ:J:A:A:2026091600&f=IIDX34pc.common";
            game_call(boot6, other.c_str(), "1-5f3a2b1c-abcd", "lz77", crate_a);
            XrpcCache boot7(api, dir, false);
            game_call(boot7, other.c_str(), "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(server.requests == before + 2, "requests other than music.crate always go to the server");
        }
        {
            std::string other = "http://example.test/core/?model=LDJ:J:A:A:2026091600&f=IIDX32music.crate";
            auto ok = unhex("2e6e736fb51f21c01f641a84f8f803e3e4a28f519a2c251da1971719149bdac89d097153b95f2e9e40b30668bb11762a40e33e0e2f3a77c19c7795ac2eaa30006052");
            auto bad = unhex("2e6e736fb51f21c01f641a84f8f803e3e4a28f519a2c251da1971719149bdac89d097153b95f2e9e40b30668bb11762a40e33e0e2f3a77c19c7795ad2eaa30006052");
            server.served.assign(bad.begin(), bad.end());
            XrpcCache boot9(api, dir, false);
            game_call(boot9, other.c_str(), "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(boot9.recorded() == 0, "a reply the server marks as failed is not saved");
            server.served.assign(ok.begin(), ok.end());
            game_call(boot9, other.c_str(), "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(boot9.recorded() == 1, "a reply the server marks as ok is saved");
            server.served = "reply-two";
        }
        {
            XrpcCache boot10(api, dir, false);
            int before = server.requests;
            server.host = "slow.test:443";
            game_call(boot10, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(server.requests == before + 1, "the same request to another server is not answered from this server's copy");
            server.host = "example.test:80";
        }
        {
            server.body_error = -5;
            std::string other = "http://example.test/core/?model=LDJ:J:A:A:2026091600&f=IIDX31music.crate";
            XrpcCache boot11(api, dir, false);
            std::string seen = game_call(boot11, other.c_str(), "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(seen.find("body=-5:") != std::string::npos, "a failed body read reaches the game unchanged");
            check(boot11.recorded() == 0, "a failed body read is not saved");
            server.body_error = 0;
        }
        {
            XrpcCache boot8(api, dir, false);
            int before = server.requests;
            game_call(boot8, crate_url, "1-5f3a2b1c-abcd", "lz77", "00112233");
            check(server.requests == before + 1, "a request that cannot be decoded goes to the server untouched");
        }
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((dir + L"*").c_str(), &fd);
        if (f != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((dir + fd.cFileName).c_str());
            } while (FindNextFileW(f, &fd));
            FindClose(f);
        }
        RemoveDirectoryW(dir.c_str());
    }
}

static HANDLE parked_event = nullptr;

__declspec(noinline) static DWORD WINAPI parked_in_test(LPVOID) {
    WaitForSingleObject(parked_event, INFINITE);
    return 7;
}

static void test_hang_report() {
    parked_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD parked_id = 0;
    HANDLE parked = CreateThread(nullptr, 0, parked_in_test, nullptr, 0, &parked_id);
    Sleep(100);
    std::vector<StuckThread> threads = capture_threads(GetCurrentThreadId());
    const StuckThread *found = nullptr;
    bool saw_self = false;
    for (auto &t : threads) {
        if (t.id == parked_id) found = &t;
        if (t.id == GetCurrentThreadId()) saw_self = true;
    }
    check(!saw_self, "hang report skips the thread taking it");
    check(found != nullptr, "hang report lists every other thread");
    if (found) {
        std::string line = hang_line(*found, true);
        check(line.find("main") != std::string::npos, "hang report marks the main thread");
        check(line.find("test_units.exe+0x") != std::string::npos, "hang report names the game code a thread waits in");
        check(line.find("ntdll.dll+0x") != std::string::npos || line.find("KERNELBASE.dll+0x") != std::string::npos,
              "hang report names the system call a thread waits in");
        auto begin = reinterpret_cast<uintptr_t>(&parked_in_test);
        bool in_parked = false;
        for (auto pc : found->frames) in_parked |= pc >= begin && pc < begin + 0x80;
        check(in_parked, "hang report walks back to the function that is waiting");
        check(hang_line(*found, false).find("main") == std::string::npos, "hang report marks only the main thread");
    }
    SetEvent(parked_event);
    check(WaitForSingleObject(parked, 2000) == WAIT_OBJECT_0, "threads keep running after a hang report");
    DWORD code = 0;
    GetExitCodeThread(parked, &code);
    check(code == 7, "a reported thread finishes normally");
    CloseHandle(parked);
    CloseHandle(parked_event);
    check(frame_name(0x10).rfind("0x", 0) == 0, "addresses outside any module print as raw addresses");
}

template <typename F> static bool finishes_within(DWORD ms, F fn) {
    struct Job {
        F fn;
        HANDLE done;
    };
    auto job = new Job{fn, CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HANDLE done = job->done;
    std::thread([job] {
        job->fn();
        SetEvent(job->done);
    }).detach();
    return WaitForSingleObject(done, ms) == WAIT_OBJECT_0;
}

static std::string read_exactly(HANDLE pipe, size_t want) {
    std::string got;
    char buf[4096];
    ULONGLONG deadline = GetTickCount64() + 5000;
    while (got.size() < want && GetTickCount64() < deadline) {
        DWORD ready = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &ready, nullptr)) break;
        if (!ready) {
            Sleep(5);
            continue;
        }
        DWORD n = 0;
        DWORD take = DWORD(std::min<size_t>({sizeof(buf), want - got.size(), size_t(ready)}));
        if (!ReadFile(pipe, buf, take, &n, nullptr) || !n) break;
        got.append(buf, n);
    }
    return got;
}

static void test_hang_report_during_loads() {
    static volatile LONG stop = 0;
    HANDLE loader = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        while (!stop) {
            HMODULE m = LoadLibraryW(L"winhttp.dll");
            if (m) FreeLibrary(m);
        }
        return 0;
    }, nullptr, 0, nullptr);
    bool done = finishes_within(10000, [] {
        for (int i = 0; i < 300; i++) capture_threads(0);
    });
    check(done, "hang report never waits on a thread it paused while that thread loads a DLL");
    stop = 1;
    WaitForSingleObject(loader, 5000);
}

static void test_std_relay() {
    HANDLE out_before = GetStdHandle(STD_OUTPUT_HANDLE), err_before = GetStdHandle(STD_ERROR_HANDLE);
    std_relay_remember();
    HANDLE plugin_read = nullptr, plugin_write = nullptr;
    CreatePipe(&plugin_read, &plugin_write, nullptr, 0);
    SetStdHandle(STD_OUTPUT_HANDLE, plugin_write);
    std_relay_watch();
    HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
    check(console != nullptr && console != plugin_write, "a plugin's console pipe gets a relay in front of it");
    std::string sent;
    for (int i = 0; i < 300000; i++) sent += char('a' + i % 26);
    bool logged = finishes_within(3000, [console, &sent] {
        for (size_t off = 0; off < sent.size(); off += 1000) {
            DWORD put = 0;
            WriteFile(console, sent.data() + off, 1000, &put, nullptr);
        }
    });
    check(logged, "spice keeps logging while a plugin is not reading its console pipe");
    bool queried = finishes_within(1000, [console] {
        LARGE_INTEGER pos{};
        SetFilePointerEx(console, LARGE_INTEGER{}, &pos, FILE_CURRENT);
    });
    check(queried, "the graphics driver's console check returns while a plugin is not reading");
    check(read_exactly(plugin_read, sent.size()) == sent, "the plugin receives every console byte in order once it reads");

    SetStdHandle(STD_OUTPUT_HANDLE, out_before);
    std_relay_remember();
    std_relay_watch();
    check(GetStdHandle(STD_OUTPUT_HANDLE) == out_before && GetStdHandle(STD_ERROR_HANDLE) == err_before, "the console is left alone when nothing moved it");

    HANDLE second_read = nullptr, second_write = nullptr;
    CreatePipe(&second_read, &second_write, nullptr, 0);
    SetStdHandle(STD_OUTPUT_HANDLE, second_write);
    SetStdHandle(STD_ERROR_HANDLE, second_write);
    std_relay_watch();
    HANDLE out_now = GetStdHandle(STD_OUTPUT_HANDLE);
    check(out_now != second_write && GetStdHandle(STD_ERROR_HANDLE) == out_now, "a console moved to a plugin's pipe is routed through one relay");
    std::string line = "hello from spice\r\n";
    bool line_done = finishes_within(1000, [out_now, &line] {
        for (int i = 0; i < 2000; i++) {
            DWORD put = 0;
            WriteFile(out_now, line.data(), DWORD(line.size()), &put, nullptr);
        }
    });
    check(line_done, "spice logs through the relay without waiting on the plugin");
    std::string expect;
    for (int i = 0; i < 2000; i++) expect += line;
    check(read_exactly(second_read, expect.size()) == expect, "the plugin reads spice's log through the relay");
    std_relay_watch();
    check(GetStdHandle(STD_OUTPUT_HANDLE) == out_now, "a relayed console is not relayed twice");
    SetStdHandle(STD_OUTPUT_HANDLE, out_before);
    SetStdHandle(STD_ERROR_HANDLE, err_before);
}

static void test_flat_cache() {
    std::vector<std::string> keys;
    for (int i = 0; i < 260; i++) keys.push_back("key_" + std::to_string(i));
    FlatIndex ix;
    ix.reset(4);
    for (uint32_t i = 0; i < keys.size(); i++) {
        uint64_t h = (i < 4) ? 0x123456789ABCDEF0ull : fast_hash64(keys[i].data(), keys[i].size());
        check(h != 0, "fast_hash64 never returns zero");
        bool inserted = ix.put(h, i, [&](uint32_t off) { return keys[off] == keys[i]; });
        check(inserted, "new key is inserted into flat index");
    }
    check(ix.count == keys.size(), "flat index tracks exact count across resizes");
    for (uint32_t i = 0; i < keys.size(); i++) {
        uint32_t found = 9999;
        uint64_t h = (i < 4) ? 0x123456789ABCDEF0ull : fast_hash64(keys[i].data(), keys[i].size());
        check(ix.find(h, found, [&](uint32_t off) { return keys[off] == keys[i]; }) && found == i, "flat index finds every inserted key after multiple resizes and hash collisions");
    }
    uint32_t new_off = 999;
    uint64_t bh = 0x123456789ABCDEF0ull;
    check(!ix.put(bh, new_off, [&](uint32_t off) { return off < keys.size() && keys[off] == keys[1]; }), "updating an existing key returns false");
    uint32_t updated = 0;
    check(ix.find(bh, updated, [&](uint32_t off) { return off == new_off; }) && updated == new_off, "updating an existing key stores the new offset");
    uint32_t stale = 0;
    check(!ix.find(bh, stale, [&](uint32_t off) { return off == 1; }), "updating an existing key removes the old offset");
    uint32_t missing = 0;
    check(!ix.find(fast_hash64("omega", 5), missing, [&](uint32_t) { return true; }), "missing key is not found");
}

static void test_read_ahead() {
    std::wstring root = L"D:\\Games\\Test";
    check(relative_game_path(root, L"D:\\Games\\Test\\data\\a.ifs") == L"data\\a.ifs", "relative path strips the game root");
    check(relative_game_path(root, L"C:\\Windows\\System32\\a.dll").empty(), "paths outside the game root are ignored");
    check(relative_game_path(root, L"D:\\Games\\Test\\..\\other\\a.ifs").empty(), "parent traversals are rejected");
    ReadLog log(root, 256 * 1024, 2 * 1024 * 1024);
    void *h1 = reinterpret_cast<void *>(0x101);
    void *h2 = reinterpret_cast<void *>(0x102);
    void *h3 = reinterpret_cast<void *>(0x103);
    log.on_open(h1, L"D:\\Games\\Test\\data\\small.bin");
    log.on_read(h1, 64 * 1024);
    log.on_close(h1);
    log.on_open(h2, L"D:\\Games\\Test\\data\\big.ifs");
    log.on_read(h2, 1024 * 1024);
    log.on_read(h2, 512 * 1024);
    log.on_close(h2);
    log.on_open(h3, L"D:\\Games\\Test\\data\\over.ifs");
    log.on_read(h3, 1024 * 1024);
    log.on_close(h3);
    log.finish();
    log.on_open(h1, L"D:\\Games\\Test\\data\\after.ifs");
    log.on_read(h1, 1024 * 1024);
    auto out = log.entries();
    check(out.size() == 1 && out[0].rel_path == L"data\\big.ifs" && out[0].bytes == 1536 * 1024, "read log keeps files over the floor and within budget");
    std::string text = format_read_ahead(out);
    auto parsed = parse_read_ahead(text + "999999 ..\\escape.ifs\n1000 data\\tiny.ifs\n-500000 data\\neg.ifs\n", root, 256 * 1024, 2 * 1024 * 1024);
    check(parsed.size() == 1 && parsed[0].rel_path == L"data\\big.ifs" && parsed[0].bytes == 1536 * 1024, "read ahead round-trips safely and rejects escapes, negatives, and tiny files");
    auto over_budget = parse_read_ahead("1500000 data\\a.ifs\n1500000 data\\b.ifs\n", root, 256 * 1024, 2 * 1024 * 1024);
    check(over_budget.size() == 1 && over_budget[0].rel_path == L"data\\a.ifs", "read ahead enforces total budget while parsing");
}

int main() {
    test_flat_cache();
    test_read_ahead();
    test_xrpc_cache();
    test_eventlog();
    test_spice_event_log();
    test_s3p();
    test_prune();
    test_boot_timing();
    test_bar_pace();
    test_bar_hold();
    test_status_line();
    test_art_place();
    test_utility_cmdline();
    test_instance_lock_name();
    test_instance_lock();
    test_game_windows();
    test_exclusive_fullscreen();
    test_splash_rect();
    test_splash_above_game();
    test_window_rect_file();
    test_fit_art();
    test_splash_theme();
    test_game_kind();
    test_refresh_judge();
    test_cadence_fit();
    test_commit_decision();
    test_font_memo();
    test_boot_files();
    test_chart_cache();
    test_change_tokens();
    test_upload_queue();
    test_font_prep();
    test_sound_ids();
    test_outline_pass();
    test_frame_lock();
    test_vblank_pacer();
    test_present_sync();
    test_adpcm();
    test_atlas_pack();
    test_glyph_outline_single_call();
    test_hang_report();
    test_hang_report_during_loads();
    test_std_relay();
    if (failures == 0) std::printf("units: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
