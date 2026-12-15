// Window-side helpers without a game, backend or audio device: readiness
// markers, client recognition, watcher exclusivity/timeout and tool files.
#include "../gui/watcher.h"
#include "../gui/app_config.h"
#include <cstdio>
#include <vector>

static int checks = 0, failures = 0;
static void check(bool pass, const char *name)
{
    ++checks;
    if (!pass) ++failures;
    printf("%s: %s\n", pass ? "PASS" : "FAIL", name);
}

static bool writeBytes(const std::wstring &path, const std::vector<unsigned char> &bytes)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(file, bytes.data(), DWORD(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    return ok;
}

static void checkAudioStartup()
{
    asio::ClientAudioModules state;
    auto observe = [&](const wchar_t *name, const wchar_t *path = L"") {
        MODULEENTRY32W module = {};
        wcscpy_s(module.szModule, name);
        wcscpy_s(module.szExePath, path);
        state.observe(module, L"C:\\audio\\osu!asio_sound.dll");
    };
    observe(L"coreclr.dll");
    observe(L"clrjit.dll");
    check(!state.ready(2000) && !state.ready(30000), "CLR alone never starts the backend on cold boot");
    observe(L"BASS.dll");
    check(!state.ready(30000), "wait for the mixer even on slow startup");
    observe(L"BASSMIX.dll");
    check(!state.ready(1999) && state.ready(2000), "warm startup keeps the original two-second minimum");
    state.jit = false;
    check(!state.ready(7999) && state.ready(8000), "precompiled client still needs audio and eight seconds");
    state.clr = false;
    check(!state.ready(8000), "native audio without CLR is insufficient");
    observe(L"osu!asio_sound.dll", L"C:\\other\\osu!asio_sound.dll");
    check(!state.hook, "same filename in another directory does not confirm the hook");
    observe(L"osu!asio_sound.dll", L"C:\\AUDIO\\osu!asio_sound.dll");
    check(state.hook, "the expected full path matches case-insensitively");

    int reads = 0;
    DWORD error = asio::audioModuleSnapshot(state, [&](auto &sample) {
        if (++reads == 1) { sample.bass = true; return ERROR_BAD_LENGTH; }
        sample.mixer = true;
        return ERROR_SUCCESS;
    });
    check(!error && reads == 2 && state.mixer && !state.bass, "retry a changing snapshot without merging partial results");
    reads = 0;
    error = asio::audioModuleSnapshot(state, [&](auto &sample) {
        ++reads; sample.hook = true; return ERROR_BAD_LENGTH;
    });
    check(error == ERROR_BAD_LENGTH && reads == 3 && !state.hook, "snapshot retries are bounded and discard incomplete matches");
    reads = 0;
    error = asio::audioModuleSnapshot(state, [&](auto &) { ++reads; return ERROR_ACCESS_DENIED; });
    check(error == ERROR_ACCESS_DENIED && reads == 1, "permanent errors are returned immediately");
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    error = asio::audioModuleSnapshot(state, [&](auto &sample) {
        return asio::readAudioModules(GetCurrentProcessId(), self, sample);
    });
    check(!error && state.hook, "production snapshot finds this probe by its full path without a game");
}

static void checkFailureLogs(const std::wstring &fixture)
{
    using namespace lazer;
    namespace ui = asio::i18n;
    const auto out = fixture + L"attach.stdout.log", err = fixture + L"attach.stderr.log";
    const auto managed = fixture + L"managed-42.log", hook = fixture + L"asio_hook.log";
    const std::string oldHook = std::string(300000, 'a') + "\nold hook failure\n";
    check(writeFileAtomic(managed, "old PID\n") && writeFileAtomic(hook, oldHook), "seed previous session logs");
    const AttachmentLogs attempt{out, err, managed, hook};
    const std::string bom = "\xef\xbb\xbf";
    writeFileAtomic(out, bom);
    writeFileAtomic(err, " \r\n");
    check(attempt.failure(false).path.empty(), "empty or BOM-only logs do not offer a log button");

    writeFileAtomic(out, bom + "[FMOD] 48000 Hz\r\nDLL注入失败。\r\n");
    writeFileAtomic(err, "");
    auto report = attempt.failure(false);
    check(report.path == out && report.details.empty(), "stdout-only failure opens stdout without replaying it or stale logs");

    const std::string failure = "[ASIO attach] phase=startup error=0x80131509";
    writeFileAtomic(err, failure + "\r\n");
    report = attempt.failure(false);
    check(report.path == err && report.details == std::vector<std::string>{failure},
        "stderr takes priority and startup failure does not suggest managed bridge fixes");
    writeFileAtomic(err, ui::text("backend.adapter_failed", {"0x80131509"}));
    report = attempt.failure(false);
    check(report.details.size() == 2 && report.details.back() == ui::text("gui.hint_bridge_load"),
        "adapter load failure keeps its specific hint only");
    const auto adapter = ui::text("backend.adapter_failed", {"0x80004005"});
    writeFileAtomic(err, adapter);
    report = attempt.failure(false);
    check(report.details.size() == 2 && report.details.back() == ui::text("gui.hint_debug_log") && attempt.failure(true).details.size() == 1,
        "debug hint only when adapter diagnostics are absent and debug is disabled");
    writeFileAtomic(managed, "old PID\n本次记录\r\n");
    writeFileAtomic(hook, oldHook + "new hook line\n");
    report = attempt.failure(false);
    check(report.details == std::vector<std::string>{adapter, "[managed] 本次记录", "[hook] new hook line"},
        "only new lines from reused PID and large shared log appear in Activity");
    for (const auto &path : {out, err, managed, hook}) DeleteFileW(path.c_str());
}

// Smallest PE32+ header that carries (or omits) a CLI data directory.
static std::vector<unsigned char> peImage(bool managed)
{
    std::vector<unsigned char> image(1024, 0);
    image[0] = 'M'; image[1] = 'Z';
    image[0x3c] = 0x80;
    memcpy(&image[0x80], "PE\0\0", 4);
    const size_t optional = 0x80 + 24;
    image[optional] = 0x0b; image[optional + 1] = 0x02;
    if (managed) {
        DWORD *cli = reinterpret_cast<DWORD *>(&image[optional + 112 + 14 * 8]);
        cli[0] = 0x2008; cli[1] = 72;
    }
    return image;
}

int main()
{
    using namespace lazer;
    namespace ui = asio::i18n;
    setvbuf(stdout, nullptr, _IONBF, 0);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring repo = self;
    repo.resize(repo.find_last_of(L'\\'));                 // tests\bin
    repo.resize(repo.find_last_of(L'\\'));                 // tests
    repo.resize(repo.find_last_of(L'\\'));                 // repository root
    ui::initialize(repo);
    checkAudioStartup();

    for (const char *code : ui::codes) {
        check(ui::select(code), "catalog selects");
        BackendLine ready = parseBackendLine("[ASIO_READY] " + ui::text("backend.ready", {"42"}));
        BackendLine verified = parseBackendLine(std::string("[Verified Contract] ") + ui::text("contract.verified"));
        BackendLine adaptive = parseBackendLine(std::string("[Compat/Adaptive] ") + ui::text("contract.adaptive"));
        check(ready.ready && verified.contract == ContractKind::Verified && adaptive.contract == ContractKind::Adaptive,
            "fixed markers are recognized whatever the translated wording");
        BackendLine words = parseBackendLine(ui::text("backend.ready", {"42"}));
        check(!words.ready && words.contract == ContractKind::None, "translated display text alone never marks readiness");
    }
    check(!parseBackendLine(" [ASIO_READY] indented").ready && !parseBackendLine("looks ready").ready, "markers must start the line");

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring fixture = std::wstring(temp) + L"LazerAsioWatcherProbe_" + std::to_wstring(GetCurrentProcessId()) + L"\\";
    CreateDirectoryW(fixture.c_str(), nullptr);
    checkFailureLogs(fixture);
    for (const wchar_t *name : {L"osu!.exe", L"osu!.dll", L"coreclr.dll", L"hostfxr.dll"}) writeBytes(fixture + name, {'x'});
    writeBytes(fixture + L"osu.Game.dll", peImage(true));
    writeBytes(fixture + L"osu.Framework.dll", peImage(true));
    check(looksLikeLazerClient(fixture + L"osu!.exe"), "lazer layout with managed game/framework images is accepted");
    writeBytes(fixture + L"osu.Framework.dll", peImage(false));
    check(!looksLikeLazerClient(fixture + L"osu!.exe"), "native image named osu.Framework.dll is rejected");
    writeBytes(fixture + L"osu.Framework.dll", {'M', 'Z'});
    check(!looksLikeLazerClient(fixture + L"osu!.exe"), "truncated image is rejected");
    writeBytes(fixture + L"osu.Framework.dll", peImage(true));
    DeleteFileW((fixture + L"hostfxr.dll").c_str());
    check(!looksLikeLazerClient(fixture + L"osu!.exe"), "missing runtime file rejects a stable-style folder");

    check(sanitizeProcessName(L"  osu!.exe ") == L"osu!" && sanitizeProcessName(L"MyLazer.EXE") == L"MyLazer", "process names drop .exe and spaces");
    check(sanitizeProcessName(L"C:\\Games\\osu!.exe").empty() && sanitizeProcessName(L"a|b").empty() && sanitizeProcessName(L" ").empty(),
        "paths and invalid file names are rejected");

    asio::Settings in;
    in.buffer = 64; in.driver = 3; in.rate = 0; in.volume = 7; in.debug = 1; in.contractMode = 0;
    asio::Settings out;
    std::string error;
    check(asio::parseSettings(formatSettings(in), out, error) && out.buffer == 64 && out.driver == 3 && out.rate == 0 &&
        out.volume == 7 && out.debug == 1 && out.contractMode == 0, "written config.ini round-trips all six fields");
    std::wstring atomicTarget = fixture + L"atomic.ini";
    check(writeFileAtomic(atomicTarget, "a") && writeFileAtomic(atomicTarget, "bb") &&
        GetFileAttributesW((atomicTarget + L".tmp").c_str()) == INVALID_FILE_ATTRIBUTES, "atomic writes replace the target and leave no temporary");

    const std::wstring mutexName = L"Local\\LazerAsioWatcherProbe_" + std::to_wstring(GetCurrentProcessId());
    {
        GameWatcher first, second;
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ULONGLONG start = GetTickCount64();
        check(first.start(L"LazerAsio-NoSuchGame-55117", [wake] { SetEvent(wake); }, mutexName, 1), "watcher starts with a unique mutex");
        check(!second.start(L"LazerAsio-NoSuchGame-55117", {}, mutexName, 1), "a second watcher cannot run beside the first");
        while (!first.finished() && GetTickCount64() - start < 5000) WaitForSingleObject(wake, 100);
        auto snapshot = first.snapshot();
        check(first.finished() && first.timedOut() && first.result() == 1 && !snapshot.backendRunning, "nonexistent client times out without starting a backend");
        auto log = first.takeLog();
        check(log.size() >= 2 && log[0].find("LazerAsio-NoSuchGame-55117.exe") != std::string::npos, "waiting message names the target executable");
        first.stop();
        check(second.start(L"LazerAsio-NoSuchGame-55117", {}, mutexName, 1), "mutex is released after stop");
        second.stop();
        // No name filter: every process on this machine is checked by its
        // files. A machine without a lazer client must time out, not attach.
        GameWatcher automatic;
        start = GetTickCount64();
        check(automatic.start(L"", [wake] { SetEvent(wake); }, mutexName, 2), "automatic detection starts without an executable name");
        while (!automatic.finished() && GetTickCount64() - start < 8000) WaitForSingleObject(wake, 100);
        auto automaticLog = automatic.takeLog();
        bool attached = false;
        for (auto &line : automaticLog) attached |= line.find("PID=") != std::string::npos;
        check(automatic.finished() && automatic.timedOut() && !attached && !automatic.snapshot().backendRunning,
            "automatic detection ignores non-lazer processes and never starts a backend");
        automatic.stop();
        CloseHandle(wake);
    }

    for (const wchar_t *name : {L"osu!.exe", L"osu!.dll", L"coreclr.dll", L"osu.Game.dll", L"osu.Framework.dll", L"atomic.ini"})
        DeleteFileW((fixture + name).c_str());
    RemoveDirectoryW(fixture.c_str());
    printf("WatcherProbe: checks=%d failures=%d %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
