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
#include "../src/cache_prune.h"
#include "../src/chart_cache.h"
#include "../src/clock_wait.h"
#include "../src/memory_room.h"
#include "../src/dc_fonts.h"
#include "../src/drive_ahead.h"
#include "../src/eventlog_cache.h"
#include "../src/font_memo.h"
#include "../src/font_prep.h"
#include "../src/game_id.h"
#include "../src/glyph_store.h"
#include "../src/gd_afp.h"
#include "../src/gd_steps.h"
#include "../src/gd_pack.h"
#include "../src/gd_lzss.h"
#include "../src/hang_report.h"
#include "../src/hash_memo.h"
#include "../src/instance_lock.h"
#include "../src/ip_table.h"
#include "../src/launch_args.h"
#include "../src/once_pick.h"
#include "../src/outline_pass.h"
#include "../src/read_ahead.h"
#include "../src/rect_copy.h"
#include "../src/refresh_judge.h"
#include "../src/s3p.h"
#include "../src/score_wait.h"
#include "../src/std_relay.h"
#include "../src/splash_layout.h"
#include "../src/splash_paint.h"
#include "../src/thread_snaps.h"
#include "../src/prepared_memory.h"
#include "../src/art_place.h"
#include "../src/asio_lookup.h"
#include "../src/upload_queue.h"
#include "../src/xml_cache_rule.h"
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
    EventLogCache nobuf;
    fake = {};
    fake.records.push_back(make_record(1, 100));
    check(!nobuf.read(fake_read, reinterpret_cast<HANDLE>(6), EVENTLOG_SEQUENTIAL_READ | EVENTLOG_FORWARDS_READ, 0, nullptr, 0, &got, &need) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "a read with no buffer is refused the way Windows refuses it, whatever size it asks for");
    if (HANDLE real = OpenEventLogW(nullptr, L"Application")) {
        DWORD real_got = 77, our_got = 77, real_need = 5, our_need = 5;
        SetLastError(0);
        BOOL real_ok = ReadEventLogA(real, EVENTLOG_SEQUENTIAL_READ | EVENTLOG_FORWARDS_READ, 0, nullptr, 0, &real_got, &real_need);
        DWORD real_err = GetLastError();
        EventLogCache mine;
        SetLastError(0);
        BOOL our_ok = mine.read(ReadEventLogA, real, EVENTLOG_SEQUENTIAL_READ | EVENTLOG_FORWARDS_READ, 0, nullptr, 0, &our_got, &our_need);
        check(our_ok == real_ok && GetLastError() == real_err && our_got == real_got && our_need == real_need,
              "a read with no buffer gets exactly the answer the real Windows event log gives");
        CloseEventLog(real);
    }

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
    write_text(file, "2.4\n");
    BootTiming quick = read_boot_timing(timeline, file);
    check(quick.expected() > 2.39 && quick.expected() < 2.41, "a game that boots in under three seconds still paces its bar on the last boot");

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
    const wchar_t *plain = L"\"C:\\Games\\GITADORA\\spice64.exe\" -w -z spicefast.dll -k ifs_hook.dll";
    check(warm_up_safe(plain, false), "the graphics driver loads ahead on a normal launch, layeredfs included");
    check(!warm_up_safe(L"spice64.exe -w -pebprint", false), "the graphics driver is not loaded ahead when spice lists every module after the game loads");
    check(!warm_up_safe(L"spice64.exe -AUTOMAP -z spicefast.dll", false) && !warm_up_safe(L"spice64.exe --netdump", false),
          "the graphics driver is not loaded ahead when spice patches every module for automap or netdump");
    check(!warm_up_safe(plain, true), "the graphics driver is not loaded ahead when spice hooks unisintr after the game loads");
    check(warm_up_safe(L"\"C:\\-pebprint\\spice64.exe\" -w", false), "a folder named like a spice option doesn't stop the warm-up");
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
    RECT gd_main{0, 0, 1920, 1080}, gd_left{0, 0, 1080, 1920}, gd_right{0, 0, 1080, 1920}, gd_small{0, 0, 800, 1280};
    GameWindows arena = classify_game_windows({gd_left, gd_small, gd_main, gd_right}, {L"LEFT", L"SMALL", L"GITADORA", L"RIGHT"});
    check(arena.main_index == 2 && arena.sub_index == 1, "on a Gitadora cabinet the GITADORA window gets the loading screen and the SMALL touch window gets the art");
    GameWindows arena_early = classify_game_windows({gd_left, gd_main}, {L"LEFT", L"GITADORA"});
    check(arena_early.main_index == 1 && arena_early.sub_index == -1, "the Gitadora side panels never take the loading screen");
    GameWindows untitled = classify_game_windows({landscape, portrait}, {L"", L""});
    check(untitled.main_index == 1 && untitled.sub_index == 0, "windows without cabinet names are classified by shape");
}

static void test_overlay_size() {
    SIZE uhd = overlay_size(3840, 2160, true);
    check(uhd.cx == 1920 && uhd.cy == 1080, "a 4K game screen gets its loading screen drawn at 1080p and scaled up, so it costs a quarter of the memory");
    SIZE fhd = overlay_size(1920, 1080, true);
    check(fhd.cx == 1920 && fhd.cy == 1080, "a 1080p game screen gets its loading screen at full size");
    SIZE qhd = overlay_size(2560, 1440, true);
    check(qhd.cx == 2560 && qhd.cy == 1440, "a 1440p game screen keeps a sharp loading screen");
    SIZE port = overlay_size(1080, 1920, true);
    check(port.cx == 1080 && port.cy == 1920, "a portrait game screen keeps its loading screen at full size");
    SIZE eight = overlay_size(7680, 4320, true);
    check(eight.cx == 1920 && eight.cy == 1080, "an 8K game screen also gets a 1080p loading screen");
    SIZE odd = overlay_size(3841, 2161, true);
    check(odd.cx == 3841 && odd.cy == 2161, "a screen that does not halve evenly keeps its full size");
    SIZE sharp = overlay_size(3840, 2160, false);
    check(sharp.cx == 3840 && sharp.cy == 2160, "SOUND VOLTEX and beatmania IIDX keep a full 4K loading screen");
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

    SplashFinish gd_mid = splash_finish(gitadora_theme(), 0.04);
    check(gd_mid.fill > 0.0 && gd_mid.fill < 1.0 && gd_mid.alpha > 0.0 && gd_mid.alpha < 1.0 && !gd_mid.closed, "the GITADORA title starts showing through the moment it appears while the bar finishes filling");
    check(splash_finish(gitadora_theme(), 0.1).fill == 1.0 && !splash_finish(gitadora_theme(), 0.1).closed, "the GITADORA bar is full before the loading screen is gone");
    check(splash_finish(gitadora_theme(), 0.13).closed, "the GITADORA loading screen is gone 0.13 s after the title appears");
    check(splash_fade_start(gitadora_theme()) == 0.0 && splash_fade_start(vortex_theme()) == vortex_theme().finish_fill, "only GITADORA fades while its bar fills");
    SplashFinish sv_mid = splash_finish(vortex_theme(), 0.4);
    check(sv_mid.fill == 1.0 && sv_mid.alpha > 0.0 && sv_mid.alpha < 1.0 && !sv_mid.closed, "SOUND VOLTEX keeps its unhurried bar fill and fade");
    check(!splash_finish(iidx_theme(), 0.5).closed && splash_finish(iidx_theme(), 0.56).closed, "beatmania IIDX keeps its 0.55 s finish");
    SplashFinish start = splash_finish(gitadora_theme(), 0.0);
    check(start.fill == 0.0 && start.alpha == 1.0 && !start.closed, "the finish starts from where the bar was");
}

static void test_ip_table() {
    alignas(MIB_IPADDRTABLE) unsigned char buf[sizeof(DWORD) + 3 * sizeof(MIB_IPADDRROW)] = {};
    auto table = reinterpret_cast<MIB_IPADDRTABLE *>(buf);
    table->dwNumEntries = 2;
    table->table[0].dwAddr = 0x0100007F;
    table->table[1].dwAddr = 0x070CA8C0;
    check(ip_parse("10.100.100.10") == 0x0A64640A, "a dotted address becomes the value Windows stores");
    check(ip_parse("255.0.0.0") == 0x000000FF, "a mask is read the same way");
    check(ip_parse("") == 0 && ip_parse("10.1.2") == 0 && ip_parse("10.1.2.300") == 0, "a malformed address reads as none");
    check(ip_table_has(table, 0x070CA8C0), "an address listed in the table is found");
    check(!ip_table_has(table, 0x0A64640A), "the spoofed adapter address is missing from the real table");

    ULONG size = 0;
    check(ip_table_single(nullptr, &size, 0x0A64640A, 0x000000FF, 77) == ERROR_INSUFFICIENT_BUFFER,
          "asking for the size of the spoofed table reports it like Windows does");
    check(size == sizeof(DWORD) + sizeof(MIB_IPADDRROW), "the spoofed table holds one row");

    ULONG tight = 4;
    check(ip_table_single(table, &tight, 0x0A64640A, 0x000000FF, 77) == ERROR_INSUFFICIENT_BUFFER,
          "a buffer too small for the spoofed table is refused");
    check(tight == size, "a refused buffer is told the size it needs");

    ULONG room = sizeof(buf);
    check(ip_table_single(table, &room, 0x0A64640A, 0x000000FF, 77) == NO_ERROR, "the spoofed table is written");
    check(table->dwNumEntries == 1 && table->table[0].dwAddr == 0x0A64640A, "the game sees only the spoofed address");
    check(table->table[0].dwMask == 0x000000FF && table->table[0].dwIndex == 77, "the spoofed row keeps the adapter mask and index");
    check(ip_table_has(table, 0x0A64640A), "the spoofed address is now in the table");
    check(room == size, "the written size matches one row");
}

static void test_gd_steps() {
    std::vector<int> ids = {-1, 3, 10, 11, 12, 13, 14, 15, 16, 17, 18, -1, -1, -1, -1, -1, -1, -1, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, -1};
    check(gd_step_table(ids) == 2, "the boot steps are found where the run of ids 10 to 18 starts");
    check(gd_title_step(ids) == 22, "the title step is the id 24 that follows the boot run");
    auto no_title = ids;
    no_title[22] = -1;
    check(gd_step_table(no_title) == gd_no_table, "a boot run without the title steps after it is not the step table");
    auto gap = ids;
    gap[6] = -1;
    check(gd_step_table(gap) == gd_no_table, "a broken boot run is not the step table");
    auto twice = ids;
    twice.insert(twice.end(), ids.begin(), ids.end());
    check(gd_step_table(twice) == gd_no_table, "two candidate tables are refused");
    std::vector<int> distant = {10, 11, 12, 13, 14, 15, 16, 17, 18};
    distant.resize(distant.size() + 40, -1);
    distant.insert(distant.end(), {20, 21, 22, 23, 24});
    check(gd_step_table(distant) == gd_no_table, "title steps far from the boot run are not part of the table");
    check(gd_step_table(std::vector<int>()) == gd_no_table, "an empty section has no step table");
    std::vector<int> scenes = {-1, 1, 2, 3, 4, 5, -1, 1, 2, 3, 4, 5, 6, 7, -1};
    check(gd_scene_table(scenes) == 1, "the game's five top-level scenes are found, apart from longer step tables");
    auto two_scenes = scenes;
    two_scenes.insert(two_scenes.end(), {1, 2, 3, 4, 5, -1});
    check(gd_scene_table(two_scenes) == gd_no_table, "two candidate scene tables are refused");
    check(gd_scene_table({1, 2, 3, 4, 5}) == gd_no_table, "a scene run at the end of the section is not trusted");
    check(gd_scene_table(ids) == gd_no_table, "the boot step table is not the scene table");

    const int64_t f = 10000000;
    check(!gd_present_due(f + f / 25, f, f), "a frame 40 ms after the last shown one is dropped while booting");
    check(gd_present_due(f + f / 20, f, f), "a frame 50 ms after the last shown one is shown");
    check(gd_present_due(f, 0, f), "the first frame of boot is shown");

    check(gd_keep_stepping(1, 1, 0, f), "a step still running is stepped again in the same frame");
    check(!gd_keep_stepping(0, 1, 0, f), "a finished step is not stepped again");
    check(!gd_keep_stepping(0x100000000ull, 1, 0, f), "only the low 32 bits say whether a step is still running");
    check(!gd_keep_stepping(1, 1000, 0, f), "a step is stepped at most 1000 times a frame");
    check(!gd_keep_stepping(1, 5, f / 125, f), "a frame spends at most 8 ms stepping");
    check(gd_keep_stepping(1, 5, f / 125 - 1, f), "a frame keeps stepping under 8 ms");

    check(gd_skipped_at_boot(22) && gd_skipped_at_boot(23), "the warning and opening steps, hidden behind the loading screen, are skipped while booting");
    check(!gd_skipped_at_boot(20) && !gd_skipped_at_boot(21) && !gd_skipped_at_boot(24) && !gd_skipped_at_boot(18), "every other boot step still runs");

    check(!gd_title_shown(1, 0, 0, f) && !gd_title_shown(1, 1, f, f), "the loading screen stays up while the title loads and its wipe plays");
    check(gd_title_shown(1, 2, f / 10, f), "the loading screen closes once the title wipe has finished");
    check(gd_title_shown(0, 0, 0, f), "the loading screen closes if the title step ends early");
    check(gd_title_repeat(3, 4, 1), "the title wipe plays its frames back to back behind the loading screen");
    check(!gd_title_repeat(0, 0, 0), "a title still loading its movie runs once per frame, so the title keeps its full time on screen");
    check(!gd_title_repeat(25, 26, 2), "once the wipe is done the title runs at its own pace");
    check(gd_backup_notice(1) && gd_backup_notice(2) && gd_backup_notice(7), "after a backup RAM clear the loading screen closes so the operator reads the game's notice");
    check(!gd_backup_notice(0) && !gd_backup_notice(3) && !gd_backup_notice(4) && !gd_backup_notice(5) && !gd_backup_notice(6), "a normal boot keeps the loading screen up through the backup RAM check");
    check(gd_title_shown(0x100000000ull, 0, 0, f), "only the low 32 bits say whether the title step is still running");
    check(!gd_title_shown(1, 1, 5 * f, f) && gd_title_shown(1, 1, 5 * f + 1, f), "the loading screen never waits more than 5 s on the title");
    check(gd_ends_boot(25) && gd_ends_boot(30) && gd_ends_boot(51) && gd_ends_boot(70), "any step off the way to the title, like the attract demo, ends the boot");
    bool on_path = true;
    for (int id = 10; id <= 18; id++) on_path &= !gd_ends_boot(id);
    for (int id = 20; id <= 24; id++) on_path &= !gd_ends_boot(id);
    check(on_path, "the boot and title steps keep the boot going");
    check(!gd_boot_overdue(119.9) && gd_boot_overdue(120.1), "a boot still going after two minutes is ended so the game runs as it normally would");
    check(gd_test_gate(21) && !gd_test_gate(20) && !gd_test_gate(22) && !gd_test_gate(18), "the step that opens the test menu when TEST is held is the one watched for it");
    check(gd_bank_pause(false, false, false) && gd_bank_pause(false, true, false) && gd_bank_pause(false, false, true), "after the boot the sound loader keeps its own pauses");
    check(!gd_bank_pause(true, true, false), "while booting the sound loader reads its next chunk without pausing");
    check(!gd_bank_pause(true, false, true), "while booting the sound loader steps past finished files without pausing");
    check(gd_bank_pause(true, false, false), "with nothing to read the sound loader still rests while booting");
}

static void test_gd_frame_limiter() {
    const std::vector<uint8_t> head = {0xFF, 0x15, 0x89, 0x15, 0x3E, 0x00, 0x48, 0x2B, 0x05, 0xBA, 0x33, 0xBF, 0x14};
    const std::vector<uint8_t> stock = {0x48, 0x83, 0xF8, 0x0E, 0x73, 0x10, 0xB9, 0x0E, 0x00, 0x00, 0x00, 0x48, 0x2B, 0xC8, 0x74, 0x06, 0xFF, 0x15, 0xC4, 0x14, 0x3E, 0x00};
    const std::vector<uint8_t> taken = {0x48, 0x89, 0xC1, 0x48, 0xB8, 0x30, 0x11, 0x00, 0x80, 0x01, 0x00, 0x00, 0x00, 0xFF, 0xD0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    const std::vector<uint8_t> tail = {0xE8, 0x47, 0xC9, 0x27, 0x00, 0xFF, 0x15, 0x61, 0x15, 0x3E, 0x00, 0x48, 0x89, 0x05, 0x92, 0x33, 0xBF, 0x14};
    auto code = [&](const std::vector<uint8_t> &cap) {
        std::vector<uint8_t> out(64, 0xCC);
        for (auto part : {&head, &cap, &tail}) out.insert(out.end(), part->begin(), part->end());
        out.resize(256, 0xCC);
        return out;
    };
    auto plain = code(stock), other = code(taken);
    auto a = gd_frame_limiter(plain.data(), plain.size()), b = gd_frame_limiter(other.data(), other.size());
    check(a.clock == plain.data() + 64 && a.cap == a.clock + 13 && a.present == a.cap + 22, "the game's own frame limiter is found");
    check(b.clock == other.data() + 64 && b.cap == b.clock + 13 && b.present == b.cap + 22, "a frame limiter another mod already replaced is still found");
    auto faster = stock;
    faster[3] = faster[7] = 6;
    auto edited = code(faster);
    check(gd_frame_limiter(edited.data(), edited.size()).clock == edited.data() + 64, "a frame limiter with a changed frame time is still found");
    auto stranger = plain;
    stranger[64 + 13 + 22 + 5 + 2] ^= 1;
    check(!gd_frame_limiter(stranger.data(), stranger.size()).clock, "code that reads two different clocks is not the frame limiter");
    auto twice = plain;
    twice.insert(twice.end(), plain.begin(), plain.end());
    check(!gd_frame_limiter(twice.data(), twice.size()).clock, "two candidate frame limiters are refused");
    check(!gd_foreign_pacer(a.cap), "the game's own frame limiter needs no bypass");
    check(!gd_foreign_pacer(gd_frame_limiter(edited.data(), edited.size()).cap), "a changed frame time needs no bypass");
    check(gd_foreign_pacer(b.cap) == b.cap + 5, "the pacing function a 120 Hz mod calls each frame is found");
    auto half = taken;
    half[21] = 0x00;
    auto writing = code(half);
    check(!gd_foreign_pacer(writing.data() + 64 + 13), "a limiter that is still being replaced is left alone");
}

static void test_gd_read_ahead() {
    const std::wstring root = L"C:\\Games\\Guitar";
    const uint64_t mb = 1 << 20;
    ReadLog log(root, 0, 100 * mb);
    log.on_open(reinterpret_cast<void *>(1), root + L"\\data\\font\\a.ttc");
    log.on_open(reinterpret_cast<void *>(2), root + L"\\data\\afp\\b.ifs");
    log.on_read(reinterpret_cast<void *>(2), 3 * mb);
    log.on_read(reinterpret_cast<void *>(1), mb / 2);
    log.on_read(reinterpret_cast<void *>(1), mb);
    log.on_read(reinterpret_cast<void *>(9), 50 * mb);
    log.on_open(reinterpret_cast<void *>(3), L"C:\\Users\\someone\\big.bin");
    log.on_read(reinterpret_cast<void *>(3), 50 * mb);
    log.on_open(reinterpret_cast<void *>(2), root + L"\\data\\afp\\c.ifs");
    log.on_read(reinterpret_cast<void *>(2), 2 * mb);
    log.on_open(reinterpret_cast<void *>(4), root + L"\\DATA\\AFP\\B.IFS");
    log.on_read(reinterpret_cast<void *>(4), mb);
    log.on_open(reinterpret_cast<void *>(5), root + L"\\data\\tiny.xml");
    log.on_read(reinterpret_cast<void *>(5), 1000);
    auto all = parse_read_ahead(format_read_ahead(log.entries()), root, 0, 100 * mb);
    check(all.size() == 4, "every game file the boot read is remembered once");
    check(all.size() == 4 && all[0].rel_path == L"data\\afp\\b.ifs" && all[1].rel_path == L"data\\font\\a.ttc" &&
              all[2].rel_path == L"data\\afp\\c.ifs" && all[3].rel_path == L"data\\tiny.xml",
          "files are read ahead in the order the game first read them");
    check(all.size() == 4 && all[0].bytes == 4 * mb && all[1].bytes == mb + mb / 2 && all[2].bytes == 2 * mb,
          "the bytes read through every handle of a file add up, and a reused handle counts for its new file");
    auto big = parse_read_ahead(format_read_ahead(log.entries()), root, mb, 100 * mb);
    check(big.size() == 3, "files under the size floor are not worth reading ahead");
    auto budget = parse_read_ahead(format_read_ahead(log.entries()), root, 0, 5 * mb);
    check(budget.size() == 2, "reading ahead stops once the byte budget is spent");
    log.finish();
    log.on_open(reinterpret_cast<void *>(6), root + L"\\data\\late.ifs");
    log.on_read(reinterpret_cast<void *>(6), 10 * mb);
    check(parse_read_ahead(format_read_ahead(log.entries()), root, 0, 100 * mb).size() == 4, "reads after the boot are not remembered");
}

static void test_gd_afp() {
    check(afp_key("/data/product/afp/AFP_Common_10.ifs") == "afp_common_10.ifs", "an archive is known by its lower-case file name");
    check(afp_key("afp_title.ifs") == "afp_title.ifs" && afp_key(nullptr).empty(), "names without folders work and no name is empty");
    check(afp_key("C:\\x\\Y.IFS") == "y.ifs", "backslash paths are named the same way");

    char a[4], b[4], c[4], d[4];
    AfpStore store;
    store.add("a.ifs", 10);
    store.add("b.ifs", 20);
    store.add("c.ifs", 30);
    int i = store.next();
    check(i == 0 && store.key(0) == "a.ifs" && store.size(0) == 10, "archives are read in the order they were listed");
    store.done(i, a);
    check(store.take("a.ifs", 10) == a, "an archive read ahead is handed to the game");
    check(store.handed(a) && store.consume(a) && !store.consume(a), "the game's read of a handed archive is skipped exactly once");
    check(!store.handed(a), "a consumed archive is no longer treated as handed");
    check(store.take("a.ifs", 10) == nullptr, "an archive is handed over only once");
    check(store.take("b.ifs", 20) == nullptr, "an archive nobody started reading is left to the game");
    i = store.next();
    check(i == 2, "an archive the game already read itself is never read again");
    store.done(i, c);
    check(store.take("c.ifs", 31) == nullptr, "an archive whose size changed is left to the game");
    check(store.take("zzz.ifs", 30) == nullptr && store.take("", 30) == nullptr, "unknown archives are left to the game");
    auto left = store.leftovers();
    check(left.size() == 1 && left[0] == c, "archives read ahead but never taken are returned for freeing");
    check(store.leftovers().empty(), "leftovers are returned only once");

    AfpStore slow;
    slow.add("d.ifs", 40);
    slow.add("e.ifs", 50);
    int got = slow.next();
    std::thread worker([&] {
        Sleep(60);
        slow.done(got, d);
    });
    DWORD t0 = GetTickCount();
    void *taken = slow.take("d.ifs", 40);
    DWORD waited = GetTickCount() - t0;
    worker.join();
    check(taken == d && waited >= 30, "the game waits for an archive that is being read instead of reading it twice");
    int e = slow.next();
    slow.done(e, nullptr);
    check(slow.take("e.ifs", 50) == nullptr, "an archive that failed to read is left to the game");

    AfpStore stopped;
    stopped.add("f.ifs", 1);
    stopped.stop();
    check(stopped.next() == -1, "stopping leaves queued archives unread");
    check(stopped.take("f.ifs", 1) == nullptr, "a stopped store hands nothing over");

    AfpStore late;
    late.add("g.ifs", 7);
    late.add("h.ifs", 8);
    int g = late.next(), h = late.next();
    check(late.done(g, a), "an archive read before the store stops is kept");
    late.stop();
    check(late.take("g.ifs", 7) == nullptr, "an archive already read is not handed over once the store stops");
    check(!late.done(h, b), "an archive that finishes reading after the store stops is given back to its reader to free");
    check(late.take("h.ifs", 8) == nullptr, "an archive that finished after the stop is never handed over");
    auto rest = late.leftovers();
    check(rest.size() == 1 && rest[0] == a, "the archive read before the stop is still returned for freeing");

    AfpStore waiting;
    waiting.add("i.ifs", 9);
    int wi = waiting.next();
    void *waited_for = d;
    std::thread stopper([&] {
        Sleep(40);
        waiting.stop();
    });
    waited_for = waiting.take("i.ifs", 9);
    stopper.join();
    check(waited_for == nullptr, "the game stops waiting for an archive when the store stops");
    check(!waiting.done(wi, c), "the archive the game stopped waiting for is freed by its reader");
}

static void test_rect_copy() {
    const int w = 16, h = 8;
    const size_t sp = w * 4 + 12, dp = w * 4 + 36;
    std::vector<uint8_t> src(sp * h), dst(dp * h, 0xEE);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w * 4; x++) src[y * sp + x] = uint8_t(y * 31 + x);
    auto px = [&](const std::vector<uint8_t> &b, size_t pitch, int x, int y) { return b[y * pitch + x * 4] | b[y * pitch + x * 4 + 3] << 24; };
    size_t n = copy_rects(src.data(), sp, dst.data(), dp, w, h, {{2, 1, 3, 2}, {10, 5, 4, 3}});
    check(n == 2, "every glyph rectangle is copied");
    bool inside = true, outside = true;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            bool in = (x >= 2 && x < 5 && y >= 1 && y < 3) || (x >= 10 && x < 14 && y >= 5 && y < 8);
            if (in) inside &= px(dst, dp, x, y) == px(src, sp, x, y);
            else outside &= dst[y * dp + x * 4] == 0xEE && dst[y * dp + x * 4 + 3] == 0xEE;
        }
    check(inside, "the glyph pixels reach the texture at the same place");
    check(outside, "pixels outside the glyphs are left as they were");
    check(dst[0 * dp + w * 4] == 0xEE, "the padding past the texture width is not touched");
    std::vector<uint8_t> clip(dp * h, 0xEE);
    size_t c = copy_rects(src.data(), sp, clip.data(), dp, w, h, {{14, 6, 5, 5}, {-3, -3, 2, 2}, {20, 1, 2, 2}, {1, 1, 0, 4}});
    check(c == 1, "rectangles are clipped to the texture and empty ones are skipped");
    check(px(clip, dp, 15, 7) == px(src, sp, 15, 7) && clip[(h - 1) * dp + w * 4] == 0xEE, "a clipped rectangle stops at the texture edge");
    check(copy_rects(src.data(), sp, dst.data(), dp, w, h, {}) == 0, "nothing to copy copies nothing");

    std::vector<uint8_t> shadow(sp * h, 0);
    for (int y = 1; y < 3; y++)
        for (int x = 2; x < 5; x++) shadow[y * sp + x * 4 + 1] = 0x7F;
    check(pixels_outside(shadow.data(), sp, w, h, {{2, 1, 3, 2}}) == 0, "glyphs drawn only inside their rectangles are all carried over");
    shadow[6 * sp + 9 * 4 + 3] = 0x10;
    shadow[0 * sp + 0 * 4] = 0x01;
    shadow[0 * sp + w * 4] = 0x55;
    check(pixels_outside(shadow.data(), sp, w, h, {{2, 1, 3, 2}}) == 2, "pixels drawn outside every glyph rectangle are counted, padding past the width is not");
    check(pixels_outside(shadow.data(), sp, w, h, {{2, 1, 3, 2}, {9, 6, 1, 1}, {0, 0, 1, 1}}) == 0, "a pixel inside any rectangle is not counted");

    std::vector<uint8_t> shade0(sp * h, 0x11), shade1(sp * h, 0x22), tex0(dp * h, 0), tex1(dp * h, 0);
    int t0 = 0, t1 = 1;
    ShadowAtlas two[2];
    two[0] = {&t0, shade0.data(), sp, w, h, {{0, 0, 2, 2}}};
    two[1] = {&t1, shade1.data(), sp, w, h, {{1, 1, 2, 2}, {5, 5, 1, 1}}};
    int locks0 = 0, unlocks1 = 0, fail_unlock = 1, fail_lock = 0;
    auto lock = [&](void *t, uint8_t *&bits, size_t &pitch) {
        if (t == &t0) locks0++;
        if (t == &t1 && fail_lock) return false;
        bits = t == &t0 ? tex0.data() : tex1.data();
        pitch = dp;
        return true;
    };
    auto unlock = [&](void *t) {
        if (t != &t1) return true;
        unlocks1++;
        return !fail_unlock;
    };
    size_t failed = send_atlases(two, 2, lock, unlock);
    check(failed == 1 && two[0].sent && two[0].placed == 1 && !two[1].sent, "a text texture that fails to close is retried, not counted as sent");
    fail_unlock = 0;
    fail_lock = 1;
    failed = send_atlases(two, 2, lock, unlock);
    check(failed == 1 && !two[1].sent && locks0 == 1, "a text texture that fails to open is retried and the one already sent is left alone");
    fail_lock = 0;
    tex1.assign(dp * h, 0);
    failed = send_atlases(two, 2, lock, unlock);
    check(failed == 0 && two[1].sent && two[1].placed == 2 && locks0 == 1 && tex1[1 * dp + 4] == 0x22 && tex1[5 * dp + 20] == 0x22 && tex1[0] == 0,
          "the retried text texture gets all its glyphs");
}

static void test_gd_pack() {
    std::vector<AtlasItem> placed;
    int x = -1, y = -1;
    check(gd_pack_ref(64, 64, nullptr, 0, 10, 10, x, y) == 0 && x == 0 && y == 0, "the first glyph goes to the top left corner");
    placed.push_back({0, 0, 0, 10, 10});
    check(gd_pack_ref(64, 64, placed.data(), 1, 10, 10, x, y) == 0 && x == 11 && y == 0, "the next glyph goes right of it with a one pixel gap");
    check(gd_pack_ref(64, 10, placed.data(), 1, 10, 10, x, y) == 1, "a glyph taller than the space left is refused");

    uint32_t seed = 12345;
    auto rnd = [&](int lo, int hi) {
        seed = seed * 1664525u + 1013904223u;
        return lo + int((seed >> 8) % uint32_t(hi - lo + 1));
    };
    bool same = true;
    int placed_total = 0, middle_inserts = 0;
    for (int round = 0; round < 6 && same; round++) {
        int tw = round % 2 ? 1024 : 300, th = round % 2 ? 512 : 260;
        std::vector<AtlasItem> items;
        GdPacker fast;
        for (int i = 0; i < 4000 && same; i++) {
            int w = rnd(1, round < 4 ? 40 : 120), h = rnd(1, round < 4 ? 40 : 90);
            int rx = -7, ry = -7, fx = -9, fy = -9;
            int rr = gd_pack_ref(tw, th, items.data(), int(items.size()), w, h, rx, ry);
            int fr = fast.pack(tw, th, items.data(), int(items.size()), w, h, fx, fy);
            if (rr != fr || (rr == 0 && (rx != fx || ry != fy))) {
                same = false;
                std::printf("pack differs at %d: ref %d (%d,%d) fast %d (%d,%d) for %dx%d\n", i, rr, rx, ry, fr, fx, fy, w, h);
            }
            if (rr == 0) {
                AtlasItem it{uint32_t(i), rx, ry, w, h};
                auto at = round < 2 ? items.end() : std::lower_bound(items.begin(), items.end(), it, [](const AtlasItem &a, const AtlasItem &b) {
                    return a.y != b.y ? a.y < b.y : a.x < b.x;
                });
                if (at != items.end()) middle_inserts++;
                items.insert(at, it);
                placed_total++;
            }
            if (round == 5 && i == 2000) items.resize(items.size() / 3);
        }
    }
    check(same, "the fast packer places every glyph exactly where the game's own packer would");
    check(placed_total > 3000, "the comparison covered thousands of glyphs");
    check(middle_inserts > 20, "glyphs that fill gaps in earlier rows were part of the comparison");

    bool odd = true;
    for (int t = 0; t < 300 && odd; t++) {
        std::vector<AtlasItem> items;
        int n = rnd(0, 60);
        for (int i = 0; i < n; i++) items.push_back({0, rnd(-5, 200), rnd(-5, 200), rnd(0, 50), rnd(0, 50)});
        GdPacker fast;
        int tw = rnd(3, 260), th = rnd(1, 260), w = rnd(0, std::min(60, tw - 2)), h = rnd(0, 60);
        int rx = -7, ry = -7, fx = -9, fy = -9;
        int rr = gd_pack_ref(tw, th, items.data(), n, w, h, rx, ry);
        int fr = fast.pack(tw, th, items.data(), n, w, h, fx, fy);
        odd = rr == fr && (rr != 0 || (rx == fx && ry == fy));
    }
    check(odd, "the fast packer agrees with the game's packer on arbitrary layouts");
}

static uint8_t lzss_ring[0x1000];

static uint64_t lzss_game(uint8_t *dst, const uint8_t *src, int cap) {
    uint32_t u = uint32_t(src[0]) << 24 | uint32_t(src[1]) << 16 | uint32_t(src[2]) << 8 | src[3];
    uint32_t c = uint32_t(src[4]) << 24 | uint32_t(src[5]) << 16 | uint32_t(src[6]) << 8 | src[7];
    if (int(u) > cap) return 0xffffffff;
    const uint8_t *in = src + 8;
    if (c == 0) {
        std::memcpy(dst, in, u);
        return 0;
    }
    std::memset(lzss_ring, 0, sizeof(lzss_ring));
    const uint8_t *end = in + c;
    uint8_t *out = dst, *out_end = dst + u;
    uint32_t flags = 0, r = 0xfee;
    for (;;) {
        flags >>= 1;
        if (!(flags & 0x100)) {
            if (in >= end) return 0;
            flags = *in++ | 0xff00;
        }
        if (flags & 1) {
            if (in >= end) return 0;
            uint8_t b = *in;
            if (out >= out_end) return 0xffffffff;
            *out++ = b;
            lzss_ring[r] = b;
            r = (r + 1) & 0xfff;
            in++;
            continue;
        }
        if (in >= end - 1) return 0;
        int left = (in[1] & 0xf) + 2;
        uint32_t pos = (in[1] & 0xf0) << 4 | in[0];
        if (out >= out_end - left) return 0xffffffff;
        do {
            uint8_t b = lzss_ring[pos];
            pos = (pos + 1) & 0xfff;
            *out++ = b;
            lzss_ring[r] = b;
            r = (r + 1) & 0xfff;
        } while (--left >= 0);
        in += 2;
    }
}

static std::vector<uint8_t> lzss_pack(const std::vector<uint8_t> &data, uint32_t seed) {
    std::vector<uint8_t> body;
    size_t i = 0;
    while (i < data.size()) {
        size_t flag_at = body.size();
        body.push_back(0);
        for (int bit = 0; bit < 8 && i < data.size(); bit++) {
            size_t best = 0, best_d = 0;
            size_t lo = i > 4096 ? i - 4096 : 0;
            seed = seed * 1103515245u + 12345u;
            size_t from = (seed >> 16) % 4 == 0 && i > 600 ? i - 600 : lo;
            for (size_t j = i; j-- > from;) {
                size_t n = 0;
                while (n < 18 && i + n < data.size() && data[j + n] == data[i + n]) n++;
                if (n > best) {
                    best = n;
                    best_d = i - j;
                    if (n == 18) break;
                }
            }
            if (best >= 3) {
                uint32_t pos = uint32_t(0xfee + i - best_d) & 0xfff;
                body.push_back(uint8_t(pos));
                body.push_back(uint8_t((pos >> 4) & 0xf0 | (best - 3)));
                i += best;
            } else {
                body[flag_at] |= uint8_t(1 << bit);
                body.push_back(data[i++]);
            }
        }
    }
    std::vector<uint8_t> out(8);
    uint32_t u = uint32_t(data.size()), c = uint32_t(body.size());
    for (int k = 0; k < 4; k++) {
        out[k] = uint8_t(u >> (24 - 8 * k));
        out[4 + k] = uint8_t(c >> (24 - 8 * k));
    }
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

static void put_be(std::vector<uint8_t> &v, size_t at, uint32_t x) {
    for (int k = 0; k < 4; k++) v[at + k] = uint8_t(x >> (24 - 8 * k));
}

static bool lzss_same(const std::vector<uint8_t> &packed, int cap, size_t room) {
    std::vector<uint8_t> a(room + 64, 0xA5), b(room + 64, 0xA5);
    uint64_t ra = lzss_game(a.data(), packed.data(), cap);
    uint64_t rb = gd_lzss_decode(b.data(), packed.data(), cap);
    return ra == rb && a == b;
}

static void test_gd_lzss() {
    std::vector<uint8_t> text;
    const char *words[] = {"gitadora ", "guitar ", "drum ", "galaxy ", "wave ", "delta ", "\x00\x00\x00\x00", "\xff\xfe"};
    uint32_t seed = 99;
    while (text.size() < 120000) {
        seed = seed * 1664525u + 1013904223u;
        const char *w = words[(seed >> 20) % 8];
        size_t n = (seed >> 20) % 8 == 6 ? 4 : (seed >> 20) % 8 == 7 ? 2 : std::strlen(w);
        text.insert(text.end(), w, w + n);
        if ((seed >> 12) % 7 == 0) text.push_back(uint8_t(seed >> 3));
        if ((seed >> 9) % 97 == 0) text.insert(text.end(), size_t((seed >> 4) % 300), uint8_t(seed));
    }
    auto packed = lzss_pack(text, 7);
    std::vector<uint8_t> out(text.size(), 0);
    check(gd_lzss_decode(out.data(), packed.data(), int(text.size())) == 0 && out == text, "a compressed texture unpacks to exactly its original bytes");
    check(packed.size() < text.size() / 2, "the sample is really compressed, with long and overlapping matches");
    check(lzss_same(packed, int(text.size()), text.size()), "the fast decoder writes the same bytes and returns the same result as the game's decoder");

    std::vector<uint8_t> raw(8 + 40);
    put_be(raw, 0, 40);
    put_be(raw, 4, 0);
    for (int k = 0; k < 40; k++) raw[8 + k] = uint8_t(k * 7);
    check(lzss_same(raw, 40, 40), "an uncompressed entry is copied as is");
    check(lzss_same(raw, 39, 40) && gd_lzss_decode(out.data(), raw.data(), 39) == 0xffffffff, "an entry larger than the buffer is refused");
    std::vector<uint8_t> huge(8 + 16, 0x5A);
    put_be(huge, 0, 0x80000010u);
    put_be(huge, 4, 0);
    std::vector<uint8_t> untouched(64, 0x33);
    check(gd_lzss_decode(untouched.data(), huge.data(), 64) == 0 && untouched == std::vector<uint8_t>(64, 0x33), "a damaged uncompressed entry whose size reads as negative copies nothing, like the game");

    std::vector<uint8_t> zeros(8 + 3);
    put_be(zeros, 0, 18);
    put_be(zeros, 4, 3);
    zeros[8] = 0x00;
    zeros[9] = 0x10;
    zeros[10] = 0x0f;
    check(lzss_same(zeros, 18, 18), "a match that reaches before the start reads zeros like the game's empty window");

    std::vector<uint8_t> big(10000);
    for (size_t k = 0; k < big.size(); k++) big[k] = uint8_t((k * 2654435761u) >> 13);
    auto spread = lzss_pack(big, 3);
    check(lzss_same(spread, int(big.size()), big.size()), "matches across the whole 4 KB window decode the same");
    check(lzss_same(spread, int(big.size()) + 5000, big.size() + 5000), "a buffer bigger than the entry is left alone past the end");
    auto shorter = spread;
    put_be(shorter, 0, 5000);
    check(lzss_same(shorter, 5000, 5000) && gd_lzss_decode(out.data(), shorter.data(), 5000) == 0xffffffff, "data that runs past the stated size is refused at the same byte");
    auto cut = spread;
    put_be(cut, 4, uint32_t(spread.size() - 8) / 2);
    check(lzss_same(cut, int(big.size()), big.size()), "a truncated stream stops at the same byte");

    bool garbage = true;
    for (int t = 0; t < 3000 && garbage; t++) {
        seed = seed * 1664525u + 1013904223u;
        size_t c = 1 + (seed >> 8) % 600;
        uint32_t u = (seed >> 4) % 5 == 0 ? uint32_t((seed >> 10) % 64) : uint32_t((seed >> 10) % 9000);
        std::vector<uint8_t> v(8 + c);
        put_be(v, 0, u);
        put_be(v, 4, uint32_t(c));
        for (size_t k = 0; k < c; k++) {
            seed = seed * 1664525u + 1013904223u;
            v[8 + k] = uint8_t(seed >> 24);
        }
        int cap = int(u) + int((seed >> 3) % 3) - 1;
        garbage = lzss_same(v, cap, u + 2);
        if (!garbage) std::printf("lzss differs on random stream %d (u=%u c=%zu cap=%d)\n", t, u, c, cap);
    }
    check(garbage, "the fast decoder agrees with the game's decoder on arbitrary streams");
}

static std::vector<uint8_t> lzss_stream(uint32_t &seed, uint32_t size, uint32_t comp, int tokens, int dist_max) {
    auto rnd = [&](uint32_t n) {
        seed = seed * 1664525u + 1013904223u;
        return n ? (seed >> 8) % n : 0;
    };
    std::vector<uint8_t> body;
    int left = tokens;
    while (left > 0) {
        uint8_t flags = uint8_t(rnd(4) == 0 ? 0xFF : rnd(4) == 0 ? 0 : rnd(256));
        body.push_back(flags);
        for (int b = 0; b < 8 && left > 0; b++, left--) {
            if (flags >> b & 1) {
                body.push_back(uint8_t(rnd(3) ? rnd(8) : rnd(256)));
            } else {
                uint32_t pos = rnd(uint32_t(dist_max));
                uint32_t len = rnd(16);
                body.push_back(uint8_t(pos & 0xFF));
                body.push_back(uint8_t((pos >> 4 & 0xF0) | len));
            }
        }
    }
    if (comp == ~0u) comp = uint32_t(body.size());
    std::vector<uint8_t> out = {uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size),
                                uint8_t(comp >> 24), uint8_t(comp >> 16), uint8_t(comp >> 8), uint8_t(comp)};
    out.insert(out.end(), body.begin(), body.end());
    out.resize(out.size() + 64, 0xCD);
    return out;
}

static bool lzss_agrees(const std::vector<uint8_t> &in, int cap, size_t room) {
    std::vector<uint8_t> a(room + 64, 0x5A), b(room + 64, 0x5A);
    uint64_t ra = lzss_game(a.data(), in.data(), cap);
    uint64_t rb = gd_lzss_decode(b.data(), in.data(), cap);
    if (ra != rb || a != b) {
        size_t at = 0;
        while (at < a.size() && a[at] == b[at]) at++;
        std::printf("lzss differs: ref %llx fast %llx, first byte difference at %zu\n", (unsigned long long)ra, (unsigned long long)rb, at);
        return false;
    }
    return true;
}

static void test_gd_lzss_tokens() {
    std::vector<uint8_t> raw = {0, 0, 0, 5, 0, 0, 0, 0, 'h', 'e', 'l', 'l', 'o'};
    std::vector<uint8_t> out(8, 0);
    check(gd_lzss_decode(out.data(), raw.data(), 8) == 0 && std::memcmp(out.data(), "hello", 5) == 0, "a stored block is copied as is");
    check(gd_lzss_decode(out.data(), raw.data(), 4) == 0xFFFFFFFFu, "a block larger than the buffer is refused like the game does");

    std::vector<uint8_t> run = {0, 0, 0, 9, 0, 0, 0, 4, 0x01, 'a', 0xEE, 0xF5};
    std::vector<uint8_t> got(16, 0x77);
    uint64_t r = gd_lzss_decode(got.data(), run.data(), 16);
    check(r == 0 && got[0] == 'a', "a literal is written first");
    check(std::vector<uint8_t>(got.begin() + 1, got.begin() + 9) == std::vector<uint8_t>(8, 'a') && got[9] == 0x77, "a match one byte back repeats the last byte");

    uint32_t seed = 7;
    bool same = true;
    int cases = 0;
    for (int t = 0; t < 4000 && same; t++) {
        int tokens = int(1 + (t % 7 == 0 ? 6000 : t % 300));
        int dist = t % 3 == 0 ? 4096 : t % 3 == 1 ? 64 : 4080;
        uint32_t size = uint32_t(t % 5 == 0 ? tokens * 18 : t % 5 == 1 ? tokens * 6 : t % 5 == 2 ? tokens : tokens * 18 + 4000);
        uint32_t comp = t % 11 == 0 ? uint32_t(tokens) : ~0u;
        auto in = lzss_stream(seed, size, comp, tokens, dist);
        int cap = t % 13 == 0 ? int(size) - 1 : int(size);
        same = lzss_agrees(in, cap, size_t(std::max<int>(cap, int(size))));
        cases++;
    }
    check(same, "the fast decoder writes the same bytes and returns the same result as the game's decoder");
    check(cases == 4000, "the comparison covered thousands of streams");

    bool tail = true;
    for (uint32_t size = 0; size < 40 && tail; size++)
        for (uint32_t cut = 0; cut < 12 && tail; cut++) {
            uint32_t s2 = seed;
            auto in = lzss_stream(s2, size, cut, 20, 4096);
            tail = lzss_agrees(in, int(size), size);
            seed += 17;
        }
    check(tail, "truncated streams and full outputs stop exactly where the game's decoder stops");
}

static void test_game_kind() {
    check(game_kind_of(L"soundvoltex.dll") == GameKind::Vortex, "the Vortex game DLL is recognised");
    check(game_kind_of(L"bm2dx.dll") == GameKind::Iidx, "the IIDX game DLL is recognised");
    check(game_kind_of(L"BM2DX.DLL") == GameKind::Iidx, "game DLL names match regardless of case");
    check(game_kind_of(L"C:\\Games\\x\\modules\\bm2dx.dll") == GameKind::Iidx, "a full module path is matched by its file name");
    check(game_kind_of(L"gdxg.dll") == GameKind::Gitadora, "the Gitadora game DLL is recognised");
    check(game_kind_of(L"gamemdx.dll") == GameKind::Unknown, "a game spicefast does not know stays unknown");
    check(game_kind_of(nullptr) == GameKind::Unknown, "no name is unknown");
    check(std::wstring(game_model(GameKind::Vortex)) == L"KFC", "Vortex caches are keyed by its model");
    check(std::wstring(game_model(GameKind::Iidx)) == L"LDJ", "IIDX caches are keyed by its model");
    check(std::wstring(game_model(GameKind::Gitadora)) == L"M32", "Gitadora caches are keyed by its model");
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
    f = CreateFileW((dir + L"\\modules\\gdxg.dll").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    CloseHandle(f);
    check(game_in_folder(dir) == GameKind::Gitadora, "a Gitadora data folder is recognised by modules\\gdxg.dll");
    DeleteFileW((dir + L"\\modules\\gdxg.dll").c_str());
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

static void test_xml_cache_rule() {
    check(big_xml_dir("/data/product/xml/trbitem-info.xml") && 907182 >= big_xml_min_size("/data/product/xml/trbitem-info.xml"),
          "GITADORA's 0.9 MB item list is parsed once and cached between boots");
    check(4451368 >= big_xml_min_size("/data/product/xml/mdb_gw_delta.xml"), "GITADORA's music database stays cached");
    check(200000 < big_xml_min_size("/data/product/xml/small.xml"), "GITADORA's small XML files are still read fresh");
    check(900000 < big_xml_min_size("/data/others/music_db.xml") && big_xml_dir("data/others/music_db.xml"), "Vortex keeps caching only its XML files of 1 MB and up");
    check(!big_xml_dir("/data/product/font/x.xml"), "XML files outside the data folders are never cached");
}

static void test_dc_fonts() {
    {
        HFONT real = CreateFontA(-20, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Arial");
        LOGFONTA dirty, clean;
        std::memset(&dirty, 0xCC, sizeof(dirty));
        std::memset(&clean, 0x00, sizeof(clean));
        bool a = read_logfont(real, dirty), b = read_logfont(real, clean);
        check(a && b && std::memcmp(&dirty, &clean, sizeof(LOGFONTA)) == 0, "a font's description reads the same whatever was in memory before");
        DcFonts known;
        int hdc = 0;
        FontFacts facts{};
        facts.lf = clean;
        known.selected(&hdc, real, &clean);
        known.learn(&hdc, real, facts, known.generation());
        const void *which = nullptr;
        FontFacts out{};
        known.selected(&hdc, real, &dirty);
        check(known.find(&hdc, which, out), "selecting the same font again keeps its glyphs on the fast path");
        DeleteObject(real);
    }
    DcFonts fonts;
    int dc = 0, other_dc = 0, f1 = 0, f2 = 0, pen = 0;
    FontFacts a{}, b{}, got{};
    a.lf.lfHeight = 24;
    a.id = {100, 7};
    b.lf.lfHeight = 32;
    b.id = {200, 8};
    const void *font = nullptr;
    fonts.selected(&dc, &f1, &a.lf);
    check(!fonts.find(&dc, font, got), "a font the game just selected is looked up the slow way once");
    fonts.learn(&dc, &f1, a, fonts.generation());
    check(fonts.find(&dc, font, got) && font == &f1 && got.lf.lfHeight == 24 && got.id.size == 100,
          "after that, glyphs on the DC skip asking Windows which font is selected");
    fonts.learn(&other_dc, &f1, b, fonts.generation());
    check(!fonts.find(&other_dc, font, got), "a DC whose font the game never set through its own calls is always looked up the slow way");
    fonts.selected(&dc, &f2, &b.lf);
    check(!fonts.find(&dc, font, got), "switching the DC to a new font is noticed at once");
    fonts.learn(&dc, &f2, b, fonts.generation());
    fonts.selected(&dc, &f1, &a.lf);
    check(fonts.find(&dc, font, got) && font == &f1 && got.lf.lfHeight == 24, "switching back to a known font needs no lookup");
    fonts.selected(&dc, &pen, nullptr);
    check(fonts.find(&dc, font, got) && font == &f1, "selecting a pen or bitmap leaves the DC's font as it was");
    fonts.object_deleted(&f1);
    check(!fonts.find(&dc, font, got), "a deleted font is forgotten");
    fonts.selected(&dc, &f1, &a.lf);
    check(!fonts.find(&dc, font, got), "a new font that reuses a deleted font's handle is never mistaken for the old one");
    fonts.learn(&dc, &f1, b, fonts.generation());
    fonts.dc_deleted(&dc);
    check(!fonts.find(&dc, font, got), "a new DC that reuses a deleted DC's handle starts the slow way");
    fonts.selected(&dc, &f2, &b.lf);
    check(fonts.find(&dc, font, got) && font == &f2, "a font known before is reused on a new DC");
    fonts.fonts_changed();
    check(!fonts.find(&dc, font, got), "installing fonts makes every font be looked up again");
    auto before = fonts.generation();
    fonts.fonts_changed();
    fonts.learn(&dc, &f2, b, before);
    check(!fonts.find(&dc, font, got), "a font looked up while fonts were being installed or removed is looked up again");
    fonts.selected(&dc, &f1, &a.lf);
    before = fonts.generation();
    fonts.object_deleted(&f1);
    fonts.selected(&dc, &f1, &a.lf);
    fonts.learn(&dc, &f1, a, before);
    check(!fonts.find(&dc, font, got), "a font looked up while the game deleted it is never remembered for the handle's next font");
    fonts.learn(&dc, &f1, b, fonts.generation());
    check(fonts.find(&dc, font, got) && got.lf.lfHeight == 32, "a lookup with nothing changed meanwhile is remembered");
    fonts.selected(&dc, &f1, &a.lf);
    check(!fonts.find(&dc, font, got), "a font handle that Windows freed and reused for another font is noticed when the game selects it");
    fonts.learn(&dc, &f1, a, fonts.generation());
    fonts.selected(&dc, &f1, &a.lf);
    check(fonts.find(&dc, font, got) && got.lf.lfHeight == 24, "selecting the same font again keeps the fast path");
    fonts.selected(&other_dc, &f1, &a.lf);
    fonts.object_deleted(&other_dc);
    check(!fonts.find(&other_dc, font, got), "a DC the game frees with DeleteObject is forgotten");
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
    memo.forget(&h1);
    check(memo.get(&h1, a, id, probe(600, 3)) && probes == 7 && id.size == 600, "a deleted font's handle is probed again when a new font reuses it");
    int h4 = 0;
    auto racing = [&](FontIdentity &got) {
        probes++;
        memo.clear();
        got.size = 700;
        got.check = 2;
        return true;
    };
    check(memo.get(&h4, a, id, racing) && probes == 8 && id.size == 700, "a probe that raced a font change still answers the glyph that asked");
    check(memo.get(&h4, a, id, probe(800, 1)) && probes == 9 && id.size == 800, "a probe that raced a font change is not remembered");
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
    FontPrep known;
    known.expect(list);
    known.provide(0, a, &fake_a, 3);
    uint64_t known_hash = 0;
    check(known.claim(a.data(), uint32_t(a.size()), &count, 0, &known_hash) == &fake_a && known_hash == list[0].hash, "a font handed its prepared copy comes with the hash already checked when it was prepared");
    known.seen(a.data(), uint32_t(a.size()), 0x1234);
    check(known.calls().size() == 1 && known.calls()[0].hash == 0x1234, "a font whose hash is already known is remembered without hashing it again");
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

static int sdk_scan(const std::string &clsid, std::string &found) {
    HKEY clsids = nullptr;
    if (RegOpenKeyA(HKEY_CLASSES_ROOT, "clsid", &clsids) != ERROR_SUCCESS) return asio_unsure;
    int result = asio_missing;
    std::string want = clsid;
    CharLowerBuffA(want.data(), DWORD(want.size()));
    char name[512];
    for (DWORD i = 0; RegEnumKeyA(clsids, i, name, sizeof(name)) == ERROR_SUCCESS; i++) {
        CharLowerBuffA(name, DWORD(std::strlen(name)));
        if (want == name) {
            found = name;
            result = asio_found;
            break;
        }
    }
    RegCloseKey(clsids);
    return result;
}

static void test_asio_lookup() {
    HKEY clsids = nullptr;
    check(RegOpenKeyA(HKEY_CLASSES_ROOT, "clsid", &clsids) == ERROR_SUCCESS, "the COM class list opens");
    if (!clsids) return;
    char first[512] = {};
    RegEnumKeyA(clsids, 0, first, sizeof(first));
    char last[512] = {};
    DWORD count = 0;
    RegQueryInfoKeyA(clsids, nullptr, nullptr, nullptr, &count, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    if (count) RegEnumKeyA(clsids, count - 1, last, sizeof(last));
    std::string upper = "{00021401-0000-0000-C000-000000000046}";
    std::string lower = upper;
    CharLowerBuffA(lower.data(), DWORD(lower.size()));
    for (const std::string &clsid : {std::string(first), std::string(last), upper, lower, std::string("{A80362FF-CE76-4DD9-874A-704C57BF0D6A}"), std::string("{00000000-1111-2222-3333-444444444444}")}) {
        std::string slow, fast_name;
        int slow_result = sdk_scan(clsid, slow);
        char name[512] = {};
        std::string probe = clsid;
        CharLowerBuffA(probe.data(), DWORD(probe.size()));
        int fast = asio_lookup(clsids, probe.c_str(), name, sizeof(name));
        char msg[200];
        std::snprintf(msg, sizeof(msg), "the game finds the same ASIO driver class %s without walking every class", clsid.c_str());
        check(fast == slow_result && (fast != asio_found || slow == name), msg);
    }
    char name[512] = {};
    check(asio_lookup(clsids, "{00021401-0000-0000-c000-000000000046}\\inprocserver32", name, sizeof(name)) == asio_unsure, "a driver class naming a sub key falls back to the game's own search");
    check(asio_lookup(clsids, "", name, sizeof(name)) == asio_unsure, "an empty driver class falls back to the game's own search");
    check(asio_lookup(clsids, "{00021401-0000-0000-c000-000000000046} ", name, sizeof(name)) == asio_unsure, "a driver class with spaces falls back to the game's own search");
    check(asio_lookup(clsids, "{00021401-0000-0000-c000-000000000046}", name, 8) == asio_unsure, "a name buffer too small for the class falls back to the game's own search");
    RegCloseKey(clsids);
}


namespace drive_fake {
int opens = 0, ioctls = 0, closes = 0;
HANDLE next = reinterpret_cast<HANDLE>(0x40);
DWORD open_error = 0;
bool fail_open = false;
std::string last_path;
HANDLE WINAPI open(LPCSTR path, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) {
    opens++;
    last_path = path;
    if (fail_open) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    SetLastError(open_error);
    return next;
}
BOOL WINAPI ioctl(HANDLE, DWORD code, LPVOID in, DWORD in_size, LPVOID out, DWORD out_size, LPDWORD got, LPOVERLAPPED) {
    ioctls++;
    auto o = static_cast<uint8_t *>(out);
    DWORD n = out_size < 6 ? out_size : 6;
    for (DWORD i = 0; i < n; i++) o[i] = uint8_t(code + i + ioctls + (in_size ? static_cast<uint8_t *>(in)[0] : 0));
    *got = n;
    SetLastError(ERROR_MORE_DATA);
    return TRUE;
}
bool fail_close = false;
BOOL WINAPI close(HANDLE) {
    closes++;
    if (fail_close) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    return TRUE;
}
void reset() {
    opens = ioctls = closes = 0;
    fail_open = false;
    fail_close = false;
    open_error = 0;
}
}

static ThreadSnaps test_snaps;
static HANDLE snaps_ready[2];
static HANDLE snaps_go;
static HANDLE snaps_done;
static DWORD snaps_code = 99;

static DWORD WINAPI snaps_alloc(void *) {
    SetEvent(snaps_ready[0]);
    WaitForSingleObject(snaps_go, INFINITE);
    void *p = HeapAlloc(GetProcessHeap(), 0, 3 << 20);
    HeapFree(GetProcessHeap(), 0, p);
    return 0;
}

static DWORD snaps_walk_list(HANDLE h);

static DWORD WINAPI snaps_walk(void *arg) {
    snaps_code = snaps_walk_list(arg);
    SetEvent(snaps_done);
    return 0;
}

static DWORD snaps_walk_open(HANDLE h);

static DWORD snaps_walk_list(HANDLE h) {
    SetEvent(snaps_ready[1]);
    WaitForSingleObject(snaps_go, INFINITE);
    if (!test_snaps.open(h)) return 1;
    return snaps_walk_open(h);
}

static DWORD WINAPI snaps_once(void *) {
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD r = test_snaps.open(h) ? snaps_walk_open(h) : 1;
    CloseHandle(h);
    return r;
}

static DWORD WINAPI snaps_hold(void *) {
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    test_snaps.open(h);
    return 0;
}

static size_t snaps_opened = 0;
static bool snaps_cycles = false, snaps_intact = false, snaps_again = false;

static DWORD WINAPI snaps_crowd(void *) {
    snaps_cycles = true;
    for (int i = 0; i < 50; i++) {
        HANDLE m = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        snaps_cycles = snaps_cycles && test_snaps.open(m) && snaps_walk_open(m) == 0;
        CloseHandle(m);
    }
    HANDLE many[ThreadSnaps::slots + 1];
    for (auto &m : many) {
        m = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (test_snaps.open(m)) snaps_opened++;
    }
    snaps_intact = true;
    for (size_t i = 0; i < ThreadSnaps::slots; i++) snaps_intact = snaps_intact && snaps_walk_open(many[i]) == 0;
    for (auto &m : many) CloseHandle(m);
    HANDLE again = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    snaps_again = test_snaps.open(again) && snaps_walk_open(again) == 0;
    CloseHandle(again);
    return 0;
}

static volatile LONG snaps_spin_stop = 0;

static DWORD WINAPI snaps_spin(void *) {
    while (!snaps_spin_stop) {
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (test_snaps.open(h)) snaps_walk_open(h);
        CloseHandle(h);
    }
    return 0;
}

static DWORD snaps_walk_open(HANDLE h) {
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    bool ours = false;
    DWORD seen = 0;
    bool main_seen = false;
    for (BOOL ok = test_snaps.step(h, &te, true, ours); ok; ok = test_snaps.step(h, &te, false, ours)) {
        seen++;
        if (te.th32ThreadID == GetCurrentThreadId()) main_seen = true;
        if (te.th32OwnerProcessID != GetCurrentProcessId()) return 2;
    }
    if (!ours || GetLastError() != ERROR_NO_MORE_FILES) return 3;
    if (!main_seen || seen < 2) return 4;
    return 0;
}

static int fake_threads_left = 0;
static LONG fake_threads_end = 0;

static LONG NTAPI fake_next_thread(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE out) {
    if (fake_threads_left-- <= 0) return fake_threads_end;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), out, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return 0;
}

static void test_thread_snaps_partial() {
    ThreadSnaps snaps;
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    THREADENTRY32 te{sizeof(te)};
    bool ours = false;
    fake_threads_left = 3;
    fake_threads_end = LONG(0xC000009A);
    check(!snaps.open(h, fake_next_thread), "a thread list Windows stopped giving halfway is handed to Windows instead of used");
    check(!snaps.step(h, &te, true, ours) && !ours, "spice's thread pause never gets a half thread list");
    fake_threads_left = 3;
    fake_threads_end = LONG(0x8000001A);
    int seen = 0;
    if (snaps.open(h, fake_next_thread))
        for (BOOL ok = snaps.step(h, &te, true, ours); ok; ok = snaps.step(h, &te, false, ours)) seen++;
    check(seen == 3, "a thread list Windows finished normally is used in full");
    snaps.forget(h);
    CloseHandle(h);
}

static ThreadSnaps live_snaps;
static HANDLE live_release = nullptr;
static volatile LONG live_listed = 0;

static HANDLE collecting, resume_collect;

static LONG NTAPI paused_next(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE) {
    SetEvent(collecting);
    WaitForSingleObject(resume_collect, INFINITE);
    return LONG(0x8000001A);
}

static DWORD WINAPI paused_snapshot(void *h) {
    return live_snaps.open(h, paused_next);
}

static void test_collecting_snapshot() {
    collecting = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    resume_collect = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE pending = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE worker = CreateThread(nullptr, 0, paused_snapshot, pending, 0, nullptr);
    check(WaitForSingleObject(collecting, 3000) == WAIT_OBJECT_0, "a thread list is being collected");
    HANDLE more[ThreadSnaps::slots];
    size_t opened = 0;
    for (auto &h : more) {
        h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (live_snaps.open(h)) opened++;
    }
    check(opened == ThreadSnaps::slots - 1, "a thread list still being collected keeps its slot");
    SetEvent(resume_collect);
    WaitForSingleObject(worker, INFINITE);
    for (auto h : more) {
        live_snaps.forget(h);
        CloseHandle(h);
    }
    live_snaps.forget(pending);
    for (auto h : {worker, pending, resume_collect, collecting}) CloseHandle(h);
}

static DWORD WINAPI snaps_live(void *) {
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (live_snaps.open(h)) {
        THREADENTRY32 te{sizeof(te)};
        bool ours = false;
        for (BOOL ok = live_snaps.step(h, &te, true, ours); ok; ok = live_snaps.step(h, &te, false, ours)) {
        }
        InterlockedIncrement(&live_listed);
    }
    CloseHandle(h);
    WaitForSingleObject(live_release, INFINITE);
    return 0;
}

static void test_thread_snaps_live() {
    live_release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE threads[ThreadSnaps::slots];
    for (auto &t : threads) t = CreateThread(nullptr, 0, snaps_live, nullptr, 0, nullptr);
    ULONGLONG until = GetTickCount64() + 5000;
    while (live_listed < LONG(ThreadSnaps::slots) && GetTickCount64() < until) Sleep(1);
    check(live_listed == LONG(ThreadSnaps::slots), "all concurrent thread lists finish");
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    check(live_snaps.open(h), "threads that are still running but finished reading their thread lists don't use up the slots");
    live_snaps.forget(h);
    SetEvent(live_release);
    for (auto &t : threads) {
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
    CloseHandle(h);
    CloseHandle(live_release);
}

static void test_thread_snaps() {
    test_collecting_snapshot();
    test_thread_snaps_partial();
    test_thread_snaps_live();
    check(test_snaps.ready(), "spice's thread pause lists threads without the toolhelp snapshot");
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE heap = GetProcessHeap();
    snaps_ready[0] = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    snaps_ready[1] = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    snaps_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    snaps_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE probe = CreateThread(nullptr, 0, snaps_alloc, nullptr, 0, nullptr);
    HANDLE walker = CreateThread(nullptr, 0, snaps_walk, h, 0, nullptr);
    WaitForMultipleObjects(2, snaps_ready, TRUE, INFINITE);
    HeapLock(heap);
    SetEvent(snaps_go);
    bool blocked = WaitForSingleObject(probe, 300) == WAIT_TIMEOUT;
    bool walked = WaitForSingleObject(snaps_done, 3000) == WAIT_OBJECT_0;
    HeapUnlock(heap);
    WaitForSingleObject(probe, INFINITE);
    WaitForSingleObject(walker, INFINITE);
    DWORD code = snaps_code;
    check(blocked, "a held heap lock stops other threads' allocations");
    check(walked, "spice's thread pause lists threads while a suspended thread holds the heap lock");
    check(code == 0, "spice's thread pause lists every thread of the game, then reports no more");
    bool ours = true;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    test_snaps.forget(h);
    check(!test_snaps.step(h, &te, true, ours) && !ours, "a closed thread list is handed back to Windows");
    HANDLE crowd = CreateThread(nullptr, 0, snaps_crowd, nullptr, 0, nullptr);
    WaitForSingleObject(crowd, INFINITE);
    CloseHandle(crowd);
    check(snaps_cycles, "spice's thread pause keeps working after many thread lists");
    check(snaps_opened == ThreadSnaps::slots, "a thread list beyond the fixed slots is handed to Windows");
    check(snaps_intact, "thread lists still being read stay intact when another list is opened");
    check(snaps_again, "finished thread lists free their slots");
    for (size_t i = 0; i < ThreadSnaps::slots; i++) {
        HANDLE g = CreateThread(nullptr, 0, snaps_hold, nullptr, 0, nullptr);
        WaitForSingleObject(g, INFINITE);
        CloseHandle(g);
    }
    HANDLE late = CreateThread(nullptr, 0, snaps_once, nullptr, 0, nullptr);
    WaitForSingleObject(late, INFINITE);
    DWORD late_code = 9;
    GetExitCodeThread(late, &late_code);
    CloseHandle(late);
    check(late_code == 0, "threads that listed threads and exited don't use up the slots");
    snaps_spin_stop = 0;
    HANDLE spinner = CreateThread(nullptr, 0, snaps_spin, nullptr, 0, nullptr);
    Sleep(20);
    bool never_stuck = true;
    for (int i = 0; i < 200 && never_stuck; i++) {
        SuspendThread(spinner);
        HANDLE w = CreateThread(nullptr, 0, snaps_once, nullptr, 0, nullptr);
        never_stuck = WaitForSingleObject(w, 2000) == WAIT_OBJECT_0;
        ResumeThread(spinner);
        WaitForSingleObject(w, INFINITE);
        DWORD c = 9;
        GetExitCodeThread(w, &c);
        never_stuck = never_stuck && c == 0;
        CloseHandle(w);
    }
    InterlockedExchange(&snaps_spin_stop, 1);
    WaitForSingleObject(spinner, INFINITE);
    CloseHandle(spinner);
    check(never_stuck, "spice's thread pause never waits on a thread it has suspended mid-list");
    CloseHandle(probe);
    CloseHandle(walker);
    CloseHandle(h);
    CloseHandle(snaps_ready[0]);
    CloseHandle(snaps_ready[1]);
    CloseHandle(snaps_go);
    CloseHandle(snaps_done);
}

static uint64_t store_hash(const void *key) {
    uint64_t h;
    std::memcpy(&h, key, 8);
    return h % 5;
}

using TestStore = GlyphStore<12, 6>;

static void store_record(std::vector<uint8_t> &blob, uint64_t id, uint32_t tag, uint32_t result, const std::vector<uint8_t> &data) {
    uint8_t key[12] = {};
    std::memcpy(key, &id, 8);
    std::memcpy(key + 8, &tag, 4);
    uint8_t metrics[6] = {1, 2, 3, 4, 5, uint8_t(result)};
    uint32_t touched = 1, n = uint32_t(data.size());
    auto put = [&](const void *p, size_t k) { blob.insert(blob.end(), static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + k); };
    put(key, 12);
    put(&result, 4);
    put(&touched, 4);
    put(metrics, 6);
    put(&n, 4);
    put(data.data(), data.size());
}

static const uint8_t *store_find(TestStore &st, uint64_t id, uint32_t tag) {
    uint8_t key[12] = {};
    std::memcpy(key, &id, 8);
    std::memcpy(key + 8, &tag, 4);
    return st.find(store_hash(key), key);
}

static void test_prepared_memory() {
    PreparedMemory held;
    HANDLE worker = held.start(1 << 20, true);
    check(worker != nullptr, "glyph image memory starts being prepared on a spare thread");
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    held.drop();
    QueryPerformanceCounter(&b);
    check((b.QuadPart - a.QuadPart) * 1000 < f.QuadPart * 100, "dropping prepared memory never waits for a thread that can't run yet");
    ResumeThread(worker);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    PreparedMemory used;
    HANDLE w2 = used.start(1 << 20, false);
    uint8_t *mem = used.take(1 << 20);
    bool zero = mem != nullptr;
    for (size_t i = 0; mem && i < (1u << 20); i += 4096) zero = zero && mem[i] == 0;
    if (mem) std::memset(mem, 7, 1 << 20);
    if (w2) {
        WaitForSingleObject(w2, INFINITE);
        CloseHandle(w2);
    }
    MEMORY_BASIC_INFORMATION mbi{};
    check(zero && mem && VirtualQuery(mem, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT && mem[12345] == 7, "the game gets the prepared memory and keeps it after the spare thread finishes");
    check(!used.take(1 << 20), "prepared memory is handed out once");
    PreparedMemory other;
    HANDLE w3 = other.start(1 << 20, false);
    check(!other.take(1 << 21), "memory prepared for another size is not handed out");
    other.drop();
    if (w3) {
        WaitForSingleObject(w3, INFINITE);
        CloseHandle(w3);
    }
    if (mem) VirtualFree(mem, 0, MEM_RELEASE);
}

static void test_hash_memo() {
    std::vector<uint8_t> font(20u << 20);
    uint64_t s = 88172645463325252ull;
    for (auto &b : font) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        b = uint8_t(s);
    }
    uint64_t start = 1469598103934665603ull, want = start;
    for (uint8_t b : font) want = (want ^ b) * 1099511628211ull;
    MixMemo memo;
    LARGE_INTEGER f, a, b, c, d;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    uint64_t first = memo.mix(start, font.data(), font.size());
    QueryPerformanceCounter(&b);
    check(first == want && memo.dirty(), "a font seen for the first time gets the same glyph cache identity as before");
    MixMemo next;
    next.adopt(memo.blob());
    QueryPerformanceCounter(&c);
    uint64_t again = next.mix(start, font.data(), font.size());
    QueryPerformanceCounter(&d);
    check(again == want && !next.dirty(), "a font seen last boot keeps its glyph cache identity");
    std::vector<uint8_t> damaged = memo.blob();
    damaged.back() ^= 1;
    MixMemo broken;
    broken.adopt(damaged);
    check(broken.mix(start, font.data(), font.size()) == want, "a damaged font memory file never changes a font's glyph cache identity");
    MixMemo crowded;
    for (uint64_t i = 0; i < MixMemo::max_rows + 20; i++) crowded.mix(i, font.data(), 64);
    MixMemo crowded_next;
    crowded_next.adopt(crowded.blob());
    bool newest = true;
    for (uint64_t i = 20; i < MixMemo::max_rows + 20; i++) newest = newest && crowded_next.mix(i, font.data(), 64) == fnv_mix(i, font.data(), 64);
    check(newest && !crowded_next.dirty(), "the font memory keeps the most recent fonts when it is full");
    check((d.QuadPart - c.QuadPart) * 3 < (b.QuadPart - a.QuadPart) + f.QuadPart / 1000, "a font seen last boot is recognised several times faster than hashing it byte by byte");
    font[12345] ^= 1;
    uint64_t changed = start;
    for (uint8_t x : font) changed = (changed ^ x) * 1099511628211ull;
    check(next.mix(start, font.data(), font.size()) == changed && next.dirty(), "a changed font gets a new glyph cache identity");
    check(next.mix(start ^ 1, font.data(), 100) == fnv_mix(start ^ 1, font.data(), 100), "the same font after different fonts gets its own identity");
    check(quick_hash(font.data(), 31) != quick_hash(font.data() + 1, 31) && quick_hash(nullptr, 0) == quick_hash(font.data(), 0), "short and empty fonts are told apart");
}

static void test_glyph_store() {
    std::vector<uint8_t> blob;
    for (uint64_t i = 0; i < 300; i++) store_record(blob, i, 7, uint32_t(i), std::vector<uint8_t>(i % 9, uint8_t(i)));
    store_record(blob, 42, 7, 4242, {9, 9});
    size_t whole = blob.size();
    store_record(blob, 999, 7, 1, {1, 2, 3, 4});
    blob.resize(blob.size() - 2);
    TestStore st(store_hash);
    st.adopt(blob);
    bool all = true;
    for (uint64_t i = 0; i < 300; i++) {
        if (i == 42) continue;
        const uint8_t *r = store_find(st, i, 7);
        all = all && r && TestStore::result(r) == i && TestStore::size(r) == i % 9 && (i % 9 == 0 || TestStore::data(r)[0] == uint8_t(i)) &&
              TestStore::metrics(r)[5] == uint8_t(i) && TestStore::touched(r) == 1;
    }
    check(all, "every saved glyph comes back from the glyph cache file");
    const uint8_t *dup = store_find(st, 42, 7);
    check(dup && TestStore::result(dup) == 4242 && TestStore::size(dup) == 2, "a glyph saved twice comes back as its latest version");
    check(!store_find(st, 999, 7), "a glyph cut off at the end of the file is ignored");
    check(!store_find(st, 5, 8), "a glyph never saved is not found even when its hash matches another");
    check(st.count() == 300, "the glyph cache counts each glyph once");
    uint8_t metrics[6] = {6, 6, 6, 6, 6, 6};
    std::vector<uint8_t> added;
    for (uint64_t i = 1000; i < 1400; i++) {
        uint8_t key[12] = {};
        std::memcpy(key, &i, 8);
        uint32_t tag = 7;
        std::memcpy(key + 8, &tag, 4);
        uint8_t d[3] = {uint8_t(i), 1, 2};
        st.add(key, uint32_t(i), 0, metrics, d, 3);
    }
    bool grown = true;
    for (uint64_t i = 0; i < 1400; i++) {
        if (i >= 300 && i < 1000) continue;
        const uint8_t *r = store_find(st, i, 7);
        grown = grown && r && (i == 42 || TestStore::result(r) == i);
    }
    check(grown, "glyphs rendered during play are found alongside the saved ones");
    std::vector<uint8_t> out = st.take_unsaved();
    check(st.take_unsaved().empty(), "rendered glyphs are saved once");
    std::vector<uint8_t> next(blob.begin(), blob.begin() + whole);
    next.insert(next.end(), out.begin(), out.end());
    TestStore again(store_hash);
    again.adopt(next);
    const uint8_t *r = store_find(again, 1399, 7);
    check(again.count() == 700 && r && TestStore::result(r) == 1399 && TestStore::size(r) == 3 && TestStore::data(r)[0] == uint8_t(1399) && TestStore::touched(r) == 0,
          "glyphs rendered during play come back on the next boot");
    TestStore empty(store_hash);
    empty.adopt({});
    check(!store_find(empty, 1, 7), "an empty glyph cache finds nothing");

    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    std::wstring path = std::wstring(dir) + L"spicefast-glyph-test.bin";
    auto write_all = [&](const std::vector<uint8_t> &b) {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD put = 0;
        if (!b.empty()) WriteFile(f, b.data(), DWORD(b.size()), &put, nullptr);
        CloseHandle(f);
    };
    auto read_all = [&]() {
        std::vector<uint8_t> b;
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return b;
        LARGE_INTEGER size{};
        GetFileSizeEx(f, &size);
        b.resize(size_t(size.QuadPart));
        DWORD got = 0;
        if (!b.empty()) ReadFile(f, b.data(), DWORD(b.size()), &got, nullptr);
        CloseHandle(f);
        return b;
    };
    auto add_one = [&](TestStore &s, uint64_t id) {
        uint8_t key[12] = {}, metrics[6] = {6, 5, 4, 3, 2, 1}, d[5] = {uint8_t(id), 7, 7, 7, 7};
        uint32_t tag = 7;
        std::memcpy(key, &id, 8);
        std::memcpy(key + 8, &tag, 4);
        s.add(key, uint32_t(id), 0, metrics, d, 5);
    };
    auto save = [&](TestStore &s) {
        size_t keep = s.saved();
        std::vector<uint8_t> more = s.take_unsaved();
        size_t end = append_records(path.c_str(), keep, more);
        s.mark_saved(end);
        return end != TestStore::unknown;
    };
    write_all(blob);
    TestStore cut(store_hash);
    cut.adopt(read_all());
    add_one(cut, 5000);
    bool saved_cut = save(cut);
    add_one(cut, 5001);
    bool saved_more = save(cut);
    TestStore healed(store_hash);
    healed.adopt(read_all());
    const uint8_t *a = store_find(healed, 5000, 7), *b = store_find(healed, 5001, 7), *c = store_find(healed, 299, 7);
    check(saved_cut && saved_more && healed.count() == 302 && a && b && c && TestStore::data(a)[0] == uint8_t(5000) && TestStore::size(a) == 5 &&
              TestStore::data(b)[0] == uint8_t(5001) && TestStore::result(c) == 299 && healed.saved() == read_all().size(),
          "glyphs saved after a cut-off glyph file come back intact on the next boot");
    TestStore blind(store_hash);
    blind.adopt({}, false);
    add_one(blind, 6000);
    std::vector<uint8_t> before = read_all();
    check(!save(blind) && read_all() == before, "a glyph file that could not be read is left alone");
    std::vector<uint8_t> grown_file = read_all();
    TestStore stale(store_hash);
    stale.adopt(grown_file);
    write_all(std::vector<uint8_t>(grown_file.begin(), grown_file.begin() + 17));
    add_one(stale, 7000);
    save(stale);
    add_one(stale, 7001);
    save(stale);
    TestStore fresh(store_hash);
    fresh.adopt(read_all());
    const uint8_t *f7 = store_find(fresh, 7000, 7), *f71 = store_find(fresh, 7001, 7);
    check(f7 && f71 && fresh.count() == 2 && TestStore::data(f7)[0] == uint8_t(7000) && fresh.saved() == read_all().size(),
          "a glyph file cut short by something else still reads cleanly after saving twice");
    DeleteFileW(path.c_str());
    TestStore none(store_hash);
    none.adopt({});
    add_one(none, 8000);
    bool created = save(none);
    TestStore first(store_hash);
    first.adopt(read_all());
    check(created && store_find(first, 8000, 7) && first.count() == 1, "the first glyph file is created from scratch");
    DeleteFileW(path.c_str());
}

static void test_drive_ahead() {
    using namespace drive_fake;
    DriveApi api{open, ioctl, close};
    const char *drive = "\\\\.\\PhysicalDrive0";
    std::vector<uint8_t> query = {0, 2, 0, 0, 0xd0, 0, 0, 0x4f, 0xc2, 0xa0, 0xb0};

    reset();
    open_error = 0;
    DriveAhead ahead(drive, 0xC0000000, 3, OPEN_EXISTING, 0x7c088, query, 0x210);
    ahead.read(api);
    check(opens == 1 && ioctls == 1 && closes == 1, "the drive health is read once ahead of the game");
    HANDLE h = ahead.open(api, drive, 0xC0000000, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    check(h != INVALID_HANDLE_VALUE && GetLastError() == 0 && opens == 1, "the game opens the drive without waiting on it");
    std::vector<uint8_t> out(0x210, 0xEE), want(0x210, 0xEE);
    DWORD got = 0;
    BOOL ok = ahead.ioctl(api, h, 0x7c088, query.data(), DWORD(query.size()), out.data(), 0x210, &got, nullptr);
    for (int i = 0; i < 6; i++) want[i] = uint8_t(0x7c088 + i + 1 + query[0]);
    check(ok && got == 6 && out == want && GetLastError() == ERROR_MORE_DATA && ioctls == 1,
          "the game gets exactly the answer the drive gave, down to the bytes it left alone and the error code");
    check(ahead.close(api, h) && closes == 1, "closing the game's drive handle needs no real close");

    HANDLE again = ahead.open(api, drive, 0xC0000000, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    check(again == next && opens == 2, "a second look at the drive reads it live");
    ahead.ioctl(api, again, 0x7c088, query.data(), DWORD(query.size()), out.data(), 0x210, &got, nullptr);
    check(ioctls == 2, "a second health read asks the drive");
    ahead.close(api, again);
    check(closes == 2, "a live drive handle is really closed");

    reset();
    DriveAhead other(drive, 0xC0000000, 3, OPEN_EXISTING, 0x7c088, query, 0x210);
    other.read(api);
    HANDLE h1 = other.open(api, "\\\\.\\PhysicalDrive1", 0xC0000000, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    check(h1 == next && opens == 2 && last_path == "\\\\.\\PhysicalDrive1", "another drive opens for real");
    HANDLE hs = other.open(api, drive, GENERIC_READ, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    check(hs == next && opens == 3, "the drive opened another way opens for real");

    reset();
    DriveAhead changed(drive, 0xC0000000, 3, OPEN_EXISTING, 0x7c088, query, 0x210);
    changed.read(api);
    HANDLE hc = changed.open(api, drive, 0xC0000000, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    std::vector<uint8_t> q2 = query;
    q2[4] = 0xd1;
    changed.ioctl(api, hc, 0x7c088, q2.data(), DWORD(q2.size()), out.data(), 0x210, &got, nullptr);
    check(opens == 2 && ioctls == 2 && closes == 2, "a different question is put to the drive itself");
    check(out[0] == uint8_t(0x7c088 + 2 + 0) && got == 6, "the answer to a different question comes from the drive");
    check(changed.close(api, hc) && closes == 2, "after a live question the game's handle still closes cleanly");
    SetLastError(0);
    check(!changed.ioctl(api, hc, 0x7c088, query.data(), DWORD(query.size()), out.data(), 0x210, &got, nullptr) && GetLastError() == ERROR_INVALID_HANDLE && ioctls == 2,
          "a closed drive handle is refused like any closed handle");

    reset();
    fail_open = true;
    DriveAhead denied(drive, 0xC0000000, 3, OPEN_EXISTING, 0x7c088, query, 0x210);
    denied.read(api);
    SetLastError(0);
    HANDLE hd = denied.open(api, drive, 0xC0000000, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    check(hd == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && opens == 1, "a drive the game may not open is refused the same way");

    reset();
    DriveAhead late(drive, 0xC0000000, 3, OPEN_EXISTING, 0x7c088, query, 0x210);
    std::thread t([&] {
        Sleep(50);
        late.read(api);
    });
    HANDLE hl = late.open(api, drive, 0xC0000000, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    t.join();
    check(hl != INVALID_HANDLE_VALUE && opens == 1, "a game that asks before the early read is done waits for it instead of asking twice");

    reset();
    fail_close = true;
    DriveAhead closing(drive, 0xC0000000, 3, OPEN_EXISTING, 0x7c088, query, 0x210);
    closing.read(api);
    fail_close = false;
    HANDLE hx = closing.open(api, drive, 0xC0000000, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    closing.ioctl(api, hx, 0x7c088, query.data(), DWORD(query.size()), out.data(), 0x210, &got, nullptr);
    SetLastError(0);
    check(!closing.close(api, hx) && GetLastError() == ERROR_INVALID_HANDLE && closes == 1, "closing the game's drive handle gives the answer the drive's close gave");

    reset();
    DriveAhead never(drive, 0xC0000000, 3, OPEN_EXISTING, 0x7c088, query, 0x210);
    never.abandon();
    HANDLE hn = never.open(api, drive, 0xC0000000, 3, nullptr, OPEN_EXISTING, 0, nullptr);
    check(hn == next && opens == 1, "without an early read the drive is opened live");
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
        size_t n = v.size() < size ? v.size() : static_cast<size_t>(size);
        std::memcpy(buf, v.data(), n);
        return static_cast<int>(n);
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
        int n = cache.get(h, 1, buf, std::strcmp(name, "X-Eamuse-Info") == 0 ? 0x40 : 0x20, name);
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
            check(destroyed == 0, "the replayed connection is kept for the refresh after boot");
            check(boot2.replayed() == 1, "the replay is counted");
            game_call(boot2, crate_url, "1-5f3a2b1c-abcd", "none", crate_c);
            check(server.requests == before + 1, "a crate request with other arguments still goes to the server");
            boot2.boot_finished();
            check(server.requests == before + 2, "right after boot, the replayed request is sent to the server");
            check(server.urls.back() == crate_url, "the refresh asks for the same clear rates");
            check(destroyed == 2, "the refreshed connection is released afterwards");
            check(boot2.refreshed() == 1, "the refresh is counted");
            third = game_call(boot2, crate_url, "1-11111111-2222", "lz77", crate_b);
            check(server.requests == before + 3, "after boot, music.crate goes to the server again");
            check(third.find("reply-two") != std::string::npos, "after boot, the game sees the server's current reply");
        }
        server.served = "reply-three";
        {
            XrpcCache boot2b(api, dir, false);
            std::string seen = game_call(boot2b, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(seen.find("reply-two") != std::string::npos, "a boot replays the copy saved last time");
            boot2b.boot_finished();
        }
        {
            XrpcCache boot2c(api, dir, false);
            std::string seen = game_call(boot2c, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(seen.find("reply-three") != std::string::npos, "clear rates are never more than one boot old, even when the game only asks during boot");
            server.status = 500;
            boot2c.boot_finished();
            server.status = 200;
        }
        {
            XrpcCache boot2d(api, dir, false);
            std::string seen = game_call(boot2d, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(seen.find("reply-three") != std::string::npos, "a failed refresh keeps the last good copy");
            server.served = std::string(257, 'x');
            boot2d.boot_finished();
        }
        {
            XrpcCache boot2e(api, dir, false);
            std::string seen = game_call(boot2e, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(seen.find("reply-three") != std::string::npos, "a refreshed reply too big for the game's buffer is not saved, even when the read is cut short");
            server.served = std::string(256, 'y');
            boot2e.boot_finished();
        }
        {
            XrpcCache boot2x(api, dir, false);
            std::string seen = game_call(boot2x, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            check(seen.find(std::string(256, 'y')) != std::string::npos, "a refreshed reply that exactly fills the game's buffer is saved");
            server.served = "reply-four";
            boot2x.boot_finished();
        }
        {
            XrpcCache boot2y(api, dir, true);
            game_call(boot2y, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            int before = server.requests, gone = destroyed;
            int scheduled = boot2y.boot_finished();
            check(server.requests == before && destroyed == gone + 1, "with no AVS thread to run on, a kept connection is released without a refresh");
            check(scheduled == 0, "a refresh that could not start is not reported as running");
        }
        {
            static XrpcCache *spawned_for = nullptr;
            static int (*spawned_fn)(void *) = nullptr;
            static void *spawned_arg = nullptr;
            XrpcCache boot2z(api, dir, true);
            spawned_for = &boot2z;
            boot2z.spawn = [](int (*fn)(void *), void *arg) {
                spawned_fn = fn;
                spawned_arg = arg;
                return 1;
            };
            game_call(boot2z, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            int before = server.requests;
            boot2z.boot_finished();
            check(spawned_fn && server.requests == before, "the refresh runs on a thread started through AVS, not on the caller");
            if (spawned_fn) spawned_fn(spawned_arg);
            check(server.requests == before + 1 && boot2z.refreshed() == 1, "the AVS thread sends the refresh and saves it");
            spawned_for = nullptr;
        }
        {
            XrpcCache boot2f(api, dir, false);
            void *h = reinterpret_cast<void *>(static_cast<uintptr_t>(0x9000));
            std::string info_line = "X-Eamuse-Info: 1-5f3a2b1c-abcd";
            const char *headers[] = {info_line.c_str(), "X-Compress: lz77", nullptr};
            auto body = unhex(crate_a);
            int before = server.requests;
            boot2f.request(h, 2, crate_url, headers, body.data(), body.size());
            char buf[256];
            boot2f.ctrl(h, 2, 0, 0);
            int n = boot2f.get(h, 2, buf, sizeof(buf), nullptr);
            check(n > 0 && std::string(buf, buf + n) == "reply-four", "the game reads the saved copy");
            boot2f.boot_finished();
            check(server.requests == before, "a connection the game still holds is not refreshed yet");
            int gone = destroyed;
            boot2f.destroy(h);
            check(server.requests == before + 1 && destroyed == gone + 1, "a connection released after boot is refreshed and released at once");
        }
        server.served = "reply-two";
        {
            XrpcCache boot2g(api, dir, false);
            void *h = reinterpret_cast<void *>(static_cast<uintptr_t>(0x9100));
            std::string info_line = "X-Eamuse-Info: 1-5f3a2b1c-abcd";
            const char *headers[] = {info_line.c_str(), "X-Compress: lz77", nullptr};
            auto body = unhex(crate_a);
            int before = server.requests;
            boot2g.request(h, 2, crate_url, headers, body.data(), body.size());
            boot2g.ctrl(h, 2, 0, 0);
            boot2g.request(h, 2, crate_url, headers, body.data(), body.size());
            char buf[256];
            boot2g.get(h, 2, buf, sizeof(buf), nullptr);
            boot2g.destroy(h);
            int gone = destroyed;
            boot2g.boot_finished();
            check(server.requests == before + 1 && destroyed == gone + 1, "a connection the game reused is refreshed once and released once");
        }
        {
            XrpcCache boot2h(api, dir, false);
            game_call(boot2h, crate_url, "1-5f3a2b1c-abcd", "lz77", crate_a);
            boot2h.boot_finished();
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
        auto began = GetTickCount64();
        for (int i = 0; i < 300 && GetTickCount64() - began < 6000; i++) capture_threads(0);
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

static void test_once_pick() {
    auto mem = static_cast<uint8_t *>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    mem[0] = 0xC3;
    int boot = 0, later = 0;
    write_once_pick(mem + 16, &boot, &later, mem);
    auto pick = reinterpret_cast<void *(*)()>(mem + 16);
    check(pick() == &boot, "the warning and logo screens are skipped the first time, while booting");
    check(pick() == &later && pick() == &later, "every later attract loop plays the warning and logo screens");
    VirtualFree(mem, 0, MEM_RELEASE);
}

struct ServerJobs {
    uint8_t bytes[0xA0] = {};
    int32_t &scores() { return *reinterpret_cast<int32_t *>(bytes + 0x18); }
    int32_t &frames() { return *reinterpret_cast<int32_t *>(bytes + 0x80); }
    int32_t &moved_on() { return *reinterpret_cast<int32_t *>(bytes + 0x90); }
};

static void test_score_wait() {
    const uint8_t original[score_wait_size] = {0x83, 0xB9, 0x80, 0, 0, 0, 0, 0x75, 0x0D, 0x83, 0x79, 0x18, 0, 0x75, 0x11, 0xC7, 0x41,
                                              0x18, 1, 0, 0, 0, 0x83, 0x79, 0x18, 0, 0x0F, 0x84, 0x1A, 0, 0, 0, 0xC3};
    const uint8_t next_job[] = {0xFF, 0x81, 0x90, 0, 0, 0, 0xC3};
    auto mem = static_cast<uint8_t *>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    std::memcpy(mem, original, sizeof(original));
    std::memcpy(mem + 58, next_job, sizeof(next_job));
    auto job = reinterpret_cast<void (*)(ServerJobs *)>(mem);
    {
        ServerJobs s;
        job(&s);
        s.frames() = 1;
        s.scores() = 2;
        job(&s);
        check(s.moved_on() == 0, "the stock game holds the loading screen until every score is in");
    }
    uint8_t code[score_wait_size] = {};
    check(unblock_score_wait(original, code), "the score wait is recognised");
    if (code[0]) std::memcpy(mem, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), mem, 4096);
    {
        ServerJobs s;
        job(&s);
        check(s.scores() == 1, "the score download still starts");
        check(s.moved_on() == 1, "the title screen opens without waiting for the scores");
    }
    {
        ServerJobs s;
        s.scores() = 2;
        job(&s);
        check(s.scores() == 2, "a score download that is already running is left alone");
        check(s.moved_on() == 1, "a card can be used while scores are still downloading");
    }
    uint8_t other[score_wait_size];
    std::memcpy(other, original, sizeof(other));
    other[13] = 0x74;
    check(!unblock_score_wait(other, code), "different game code is left untouched");
    VirtualFree(mem, 0, MEM_RELEASE);
}

static void test_shared_data_age() {
    constexpr int64_t second = 1'000'000'000, boot = 9'000 * second;
    auto refetched = [](int64_t at, int64_t now) { return now - at > shared_data_stale_after; };
    auto fetch = [](SharedDataAge &age, int64_t before, int64_t now) {
        age.on_start(before, now, false);
        age.on_done(now);
    };
    auto card = [](int64_t now) { return now - shared_data_stale_after - 1; };
    {
        SharedDataAge age;
        fetch(age, card(boot), boot);
        int64_t now = boot + 5 * second;
        check(refetched(age.on_start(card(now), now, false), now), "with scores in, every card still gets fresh server data as in the stock game");
    }
    {
        SharedDataAge age;
        fetch(age, card(boot), boot);
        for (int64_t after : {5, 100, 299}) {
            int64_t now = boot + after * second, given = age.on_start(card(now), now, true);
            check(!refetched(given, now), "a card used during the score download does not wait behind it");
            age.on_done(given);
        }
        int64_t now = boot + 301 * second;
        check(refetched(age.on_start(card(now), now, true), now), "server data older than 5 minutes is fetched again even during a score download");
        age.on_done(now + second);
        now += 100 * second;
        check(!refetched(age.on_start(card(now), now, true), now), "freshly fetched server data counts as new again");
    }
    {
        SharedDataAge age;
        fetch(age, card(boot), boot);
        int64_t now = boot + 90 * second;
        check(!refetched(age.on_start(boot, now, true), now), "the attract loop does not queue a refetch behind the score download");
    }
    {
        SharedDataAge age;
        int64_t start = boot - shared_data_stale_after, now = boot + 15 * second;
        age.on_start(start, boot + second, false);
        age.on_done(start);
        check(refetched(age.on_start(card(now), now, true), now), "server data that never arrived is always fetched");
    }
}

static std::vector<uint8_t> clock_wait_code() {
    return {0x55, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8D, 0x6C, 0x24, 0x20, 0x48, 0xC7, 0x45, 0x00, 0xFE, 0xFF,
            0xFF, 0xFF, 0x0F, 0xB6, 0x05, 0x67, 0x00, 0x00, 0x00, 0x85, 0xC0, 0x74, 0x06, 0x48, 0x8D, 0x65,
            0x10, 0x5D, 0xC3, 0x0F, 0xB6, 0x05, 0x55, 0x00, 0x00, 0x00, 0x85, 0xC0, 0x74, 0x06, 0x48, 0x8D,
            0x65, 0x10, 0x5D, 0xC3, 0xB9, 0xF4, 0x01, 0x00, 0x00, 0xE8, 0x92, 0x53, 0xFD, 0xFF, 0xEB, 0xD2};
}

static DWORD memory_state(const void *at) {
    MEMORY_BASIC_INFORMATION m{};
    return VirtualQuery(at, &m, sizeof(m)) ? m.State : 0;
}

static void test_memory_room() {
    constexpr size_t big = 16u << 20;
    uint8_t *a = alloc_high(big), *b = alloc_high(big), *tiny = alloc_high(100);
    check(a && b && tiny, "big and small buffers are handed out");
    check(uintptr_t(a) >= high_memory_start && uintptr_t(b) >= high_memory_start, "big buffers stay far above the game's DLLs");
    check(a && b && (a + big <= b || b + big <= a), "two big buffers never overlap");
    if (a && b && tiny) {
        a[0] = 1, a[big - 1] = 2, b[0] = 3, tiny[99] = 4;
        check(a[0] == 1 && a[big - 1] == 2 && b[0] == 3 && tiny[99] == 4, "the whole buffer is usable");
    }
    free_high(a, big);
    free_high(b, big);
    free_high(tiny, 100);
    check(memory_state(a) == MEM_FREE, "a freed big buffer goes back to Windows");
    free_high(nullptr, big);

    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(big), nullptr);
    auto w = static_cast<uint8_t *>(MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0));
    if (w) w[big - 1] = 77;
    const uint8_t *v = map_high(m, big);
    check(uintptr_t(v) >= high_memory_start && v && v[big - 1] == 77, "mapped game files stay far above the game's DLLs");
    if (v) UnmapViewOfFile(v);
    if (w) UnmapViewOfFile(w);
    CloseHandle(m);
    check(map_high(nullptr, big) == nullptr, "a mapping that failed gives no view");

    LowRoom room;
    check(!room.release(), "there is nothing to release before room is held");
    check(room.hold(low_room_bytes), "room is held");
    void *at = room.address();
    check(at && memory_state(at) == MEM_RESERVE, "nothing else can take the held room");
    check(!room.hold(low_room_bytes) && room.address() == at, "room is held once");
    check(room.release() && memory_state(at) == MEM_FREE, "released room is free for hooks");
    check(!room.release(), "room is released once");
}

static void test_clock_wait() {
    auto code = clock_wait_code();
    code.resize(256);
    ClockFlags f;
    check(read_clock_flags(code.data(), f), "clock wait: the game's wait loop is recognised");
    check(f.done == code.data() + 0x80, "clock wait: the clock-is-set flag is found");
    check(f.stop == code.data() + 0x7F, "clock wait: the shutdown flag is found");
    for (size_t at : {size_t(0), size_t(0x12), size_t(0x34), size_t(0x3F)}) {
        auto other = code;
        other[at] ^= 0x40;
        ClockFlags g;
        check(!read_clock_flags(other.data(), g), "clock wait: other code is left alone");
    }

    volatile uint8_t done = 1, stop = 0;
    ClockFlags live{&done, &stop};
    auto began = GetTickCount64();
    check(wait_for_clock(live, 1000) == ClockWait::Set, "clock wait: a clock that is already set needs no wait");
    check(GetTickCount64() - began < 200, "clock wait: an already set clock returns at once");

    done = 0;
    stop = 1;
    check(wait_for_clock(live, 1000) == ClockWait::Stopped, "clock wait: a game shutting down is not held");

    stop = 0;
    began = GetTickCount64();
    check(wait_for_clock(live, 200) == ClockWait::GaveUp, "clock wait: silent time servers do not hold the boot");
    auto took = GetTickCount64() - began;
    check(took >= 150 && took < 1000, "clock wait: giving up takes about the limit");

    std::thread answer([&] {
        Sleep(100);
        done = 1;
    });
    began = GetTickCount64();
    check(wait_for_clock(live, 5000) == ClockWait::Set, "clock wait: an answer in time is used");
    check(GetTickCount64() - began < 1500, "clock wait: the boot goes on as soon as the answer is in");
    answer.join();
}

int main() {
    test_once_pick();
    test_flat_cache();
    test_read_ahead();
    test_drive_ahead();
    test_thread_snaps();
    test_prepared_memory();
    test_glyph_store();
    test_hash_memo();
    test_xml_cache_rule();
    test_dc_fonts();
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
    test_overlay_size();
    test_splash_rect();
    test_splash_above_game();
    test_window_rect_file();
    test_fit_art();
    test_splash_theme();
    test_game_kind();
    test_ip_table();
    test_gd_steps();
    test_gd_frame_limiter();
    test_gd_pack();
    test_gd_lzss();
    test_gd_lzss_tokens();
    test_gd_afp();
    test_gd_read_ahead();
    test_rect_copy();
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
    test_asio_lookup();
    test_hang_report();
    test_hang_report_during_loads();
    test_std_relay();
    test_clock_wait();
    test_memory_room();
    test_score_wait();
    test_shared_data_age();
    if (failures == 0) std::printf("units: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
