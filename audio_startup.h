#pragma once
#include <windows.h>
#include <TlHelp32.h>
#include <cwchar>

namespace asio {

// The CLR may start well before the game creates its audio mixer on a cold
// boot. Require both libraries used by initDLL, even on a precompiled client.
struct ClientAudioModules {
    bool clr = false, jit = false, bass = false, mixer = false, hook = false;

    void observe(const MODULEENTRY32W &module, const wchar_t *expectedHook)
    {
        clr |= !_wcsicmp(module.szModule, L"coreclr.dll");
        jit |= !_wcsicmp(module.szModule, L"clrjit.dll");
        bass |= !_wcsicmp(module.szModule, L"bass.dll");
        mixer |= !_wcsicmp(module.szModule, L"bassmix.dll");
        if (expectedHook && !_wcsicmp(module.szExePath, expectedHook)) hook = true;
    }

    bool ready(ULONGLONG ageMs) const
    {
        return ageMs >= 2000 && clr && (jit || ageMs >= 8000) && bass && mixer;
    }
};

inline DWORD readAudioModules(DWORD pid, const wchar_t *expectedHook, ClientAudioModules &result)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) return GetLastError();
    MODULEENTRY32W module = {};
    module.dwSize = sizeof(module);
    for (BOOL more = Module32FirstW(snapshot, &module); more; more = Module32NextW(snapshot, &module))
        result.observe(module, expectedHook);
    const DWORD error = GetLastError();
    CloseHandle(snapshot);
    return error == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : error;
}

// A changing module list can invalidate a snapshot. Repeat just the read,
// never the attachment. Never merge observations from incomplete snapshots.
template<class Read>
DWORD audioModuleSnapshot(ClientAudioModules &result, Read read)
{
    for (int attempt = 0; ; ++attempt) {
        result = {};
        const DWORD error = read(result);
        if (error == ERROR_SUCCESS) return ERROR_SUCCESS;
        result = {};
        if (error != ERROR_BAD_LENGTH || attempt == 2) return error;
        Sleep(20);
    }
}

} // namespace asio
