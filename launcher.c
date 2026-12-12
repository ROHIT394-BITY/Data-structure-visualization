#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
#include <stdlib.h>

static const wchar_t* skip_arg0(const wchar_t *cmd) {
    if (!cmd) return L"";
    if (*cmd == L'"') {
        cmd++;
        while (*cmd && *cmd != L'"') cmd++;
        if (*cmd == L'"') cmd++;
    } else {
        while (*cmd && *cmd != L' ' && *cmd != L'\t') cmd++;
    }
    while (*cmd == L' ' || *cmd == L'\t') cmd++;
    return cmd;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmd, int nShow) {
    (void)hInst; (void)hPrev; (void)lpCmd; (void)nShow;

    wchar_t exePath[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return 1;

    wchar_t *lastSlash = wcsrchr(exePath, L'\\');
    if (!lastSlash) return 1;
    *lastSlash = L'\0';

    wchar_t targetExe[MAX_PATH];
    _snwprintf(targetExe, MAX_PATH, L"%s\\visualizer_core.exe", exePath);

    // Prepend executable dir and MSYS2 UCRT64 bin dir to PATH so GTK3 DLLs are always found
    DWORD pathLen = GetEnvironmentVariableW(L"PATH", NULL, 0);
    wchar_t *oldPath = (wchar_t*)malloc((pathLen + 1) * sizeof(wchar_t));
    if (oldPath) {
        if (pathLen > 0) GetEnvironmentVariableW(L"PATH", oldPath, pathLen);
        else oldPath[0] = L'\0';

        const wchar_t *msysBin = L"C:\\msys64\\ucrt64\\bin";
        size_t newLen = wcslen(exePath) + wcslen(msysBin) + wcslen(oldPath) + 16;
        wchar_t *newPath = (wchar_t*)malloc(newLen * sizeof(wchar_t));
        if (newPath) {
            _snwprintf(newPath, newLen, L"%s;%s;%s", exePath, msysBin, oldPath);
            SetEnvironmentVariableW(L"PATH", newPath);
            free(newPath);
        }
        free(oldPath);
    }

    const wchar_t *args = skip_arg0(GetCommandLineW());
    size_t cmdLen = wcslen(targetExe) + wcslen(args) + 8;
    wchar_t *cmdLine = (wchar_t*)malloc(cmdLen * sizeof(wchar_t));
    if (!cmdLine) return 1;

    if (*args) {
        _snwprintf(cmdLine, cmdLen, L"\"%s\" %s", targetExe, args);
    } else {
        _snwprintf(cmdLine, cmdLen, L"\"%s\"", targetExe);
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);

    if (!CreateProcessW(targetExe, cmdLine, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        MessageBoxW(NULL,
            L"Failed to start visualizer_core.exe.\nRun build.bat to rebuild the project, and ensure MSYS2 UCRT64 is installed at C:\\msys64\\ucrt64.",
            L"DataStellar Visualizer - Startup Error",
            MB_OK | MB_ICONERROR);
        free(cmdLine);
        return 1;
    }

    free(cmdLine);
    WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)exitCode;
}
