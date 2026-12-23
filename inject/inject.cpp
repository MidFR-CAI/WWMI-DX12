// Starts the game the way XXMI Launcher does, then loads wwmi12.dll into it the same
// way as its DIRECT mode. Needs admin rights.
//
// -krqlv=hd matters: mods hash the HD texture set, and the official launcher can
// select the UHD pack, whose textures have different pixels and so no mod matches.
//
// A tier that is not installed crashes the game on loading, so UHD is used when it is
// the only one on disk.
//
//   wwmi12_inject             start the game on the installed tier
//   wwmi12_inject --hd        start it on HD, whatever is installed
//   wwmi12_inject --uhd       start it on UHD
//   wwmi12_inject --wait      wait for a game started some other way
//
// When it starts the game, it also writes WWMI-DX12's Engine.ini and UserEngine.ini
// settings (see WriteEngineSettings) and starts it with -dx12.
#include <windows.h>
#include <tlhelp32.h>

#include "../src/settings.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")

#include <cstdio>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

static const wchar_t kProcess[] = L"Client-Win64-Shipping.exe";
static const DWORD kLoadTimeoutMs = 15000;
static const wchar_t kGameExe[] = L"Wuthering Waves.exe";
static std::wstring g_gameDir;  // From config.ini, asked for once.

static DWORD FindProcess() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    DWORD pid = 0;
    if (Process32FirstW(snap, &e)) {
        do {
            if (_wcsicmp(e.szExeFile, kProcess) == 0) {
                pid = e.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &e));
    }
    CloseHandle(snap);
    return pid;
}

static bool Inject(DWORD pid, const std::wstring& dll) {
    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                     PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
    if (!process) {
        wprintf(L"OpenProcess failed: %lu\n", GetLastError());
        return false;
    }
    bool ok = false;
    const SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remote && WriteProcessMemory(process, remote, dll.c_str(), bytes, nullptr)) {
        auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remote, 0, nullptr);
        if (thread) {
            if (WaitForSingleObject(thread, kLoadTimeoutMs) == WAIT_OBJECT_0) {
                DWORD result = 0;
                GetExitCodeThread(thread, &result);
                ok = result != 0;
                if (!ok) wprintf(L"LoadLibraryW returned NULL inside the game\n");
            } else {
                wprintf(L"timed out waiting for the DLL to load\n");
            }
            CloseHandle(thread);
        } else {
            wprintf(L"CreateRemoteThread failed: %lu\n", GetLastError());
        }
    } else {
        wprintf(L"could not write to the game process: %lu\n", GetLastError());
    }
    if (remote) VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    CloseHandle(process);
    return ok;
}

static bool FolderExists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static const wchar_t* InstalledTier() {
    const std::wstring content = g_gameDir + L"\\Client\\Content\\";
    return FolderExists(content + L"UHD") && !FolderExists(content + L"HD") ? L"uhd" : L"hd";
}

// Sets keys in one section of an ini file, keeping everything else as it was.
static bool SetIniValues(const std::wstring& path, const std::string& section,
                         const std::vector<std::pair<std::string, std::string>>& values) {
    std::vector<std::string> lines;
    {
        std::ifstream in(path, std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    const std::string header = "[" + section + "]";
    size_t start = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (_stricmp(lines[i].c_str(), header.c_str()) == 0) start = i;
    }
    if (start == lines.size()) {
        if (!lines.empty() && !lines.back().empty()) lines.push_back("");
        lines.push_back(header);
    }
    size_t end = start + 1;
    while (end < lines.size() && (lines[end].empty() || lines[end][0] != '[')) ++end;
    for (const auto& [key, value] : values) {
        bool found = false;
        for (size_t i = start + 1; i < end; ++i) {
            const size_t eq = lines[i].find('=');
            if (eq != std::string::npos && _stricmp(lines[i].substr(0, eq).c_str(), key.c_str()) == 0) {
                lines[i] = key + "=" + value;
                found = true;
            }
        }
        if (!found) {
            // After the section's last non-empty line.
            size_t at = end;
            while (at > start + 1 && lines[at - 1].empty()) --at;
            lines.insert(lines.begin() + at, key + "=" + value);
            ++end;
        }
    }
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    for (const std::string& line : lines) out << line << "\r\n";
    return static_cast<bool>(out);
}

// What WWMI-DX12's launcher sets, for the same reasons: textures stream in at full
// size, so the HD top mips that mods hash get uploaded, and modded characters keep
// their full model further away. The game rewrites Engine.ini while it starts and
// drops what it does not keep, so the file stays read-only for the first minute.
static const DWORD kEngineIniReadOnlyMs = 60000;

static std::wstring EngineIni() { return g_gameDir + L"\\Client\\Saved\\Config\\WindowsNoEditor\\Engine.ini"; }

static void WriteEngineSettings() {
    // The first time, keep the game's own file to go back to.
    CopyFileW(EngineIni().c_str(), (EngineIni() + L".wwmi12.bak").c_str(), TRUE);
    const bool engine = SetIniValues(EngineIni(), "SystemSettings",
                                     {{"r.TextureStreaming", "1"},
                                      {"r.Streaming.FullyLoadUsedTextures", "1"},
                                      {"r.Streaming.Boost", "30"},
                                      {"r.Streaming.MinBoost", "30"},
                                      {"r.Streaming.HLODStrategy", "2"},
                                      {"r.MipMapLODBias", "-1"}});
    const bool user = SetIniValues(g_gameDir + L"\\Client\\Config\\UserEngine.ini", "ConsoleVariables",
                                   {{"r.Kuro.SkeletalMesh.DistanceLODBaseFOV", "165"}});
    if (engine) SetFileAttributesW(EngineIni().c_str(), FILE_ATTRIBUTE_READONLY);
    wprintf(L"Engine settings: %s, %s\n", engine ? L"Engine.ini written" : L"Engine.ini NOT written",
            user ? L"UserEngine.ini written" : L"UserEngine.ini NOT written");
}

static bool StartGame(const wchar_t* tier) {
    const std::wstring exe = g_gameDir + L"\\" + kGameExe;
    std::wstring command = L"\"" + exe + L"\" -krqlv=" + tier + L" -dx12";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, g_gameDir.c_str(), &si, &pi)) {
        wprintf(L"could not start %s: %lu\n", exe.c_str(), GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

int wmain(int argc, wchar_t** argv) {
    // The folders, asked for once and kept in config.ini (the DLL reads "mods" there too).
    const std::wstring appData = settings::Env(L"APPDATA"), programs = settings::Env(L"ProgramFiles");
    const std::wstring mods = settings::Folder(L"mods", L"WWMI12: select your WWMI Mods folder (XXMI Launcher\\WWMI\\Mods)",
                                               {appData + L"\\XXMI Launcher\\WWMI\\Mods"}, settings::IsDir);
    if (mods.empty()) {
        wprintf(L"No Mods folder chosen; nothing to do.\n");
        return 1;
    }
    g_gameDir = settings::Folder(L"game", L"WWMI12: select the Wuthering Waves game folder (with Wuthering Waves.exe)",
                                 {programs + L"\\Wuthering Waves\\Wuthering Waves Game", L"C:\\Wuthering Waves\\Wuthering Waves Game"},
                                 [](const std::wstring& d) { return settings::IsFile(d + L"\\" + kGameExe); });
    const bool waitOnly = argc > 1 && wcscmp(argv[1], L"--wait") == 0;
    if (g_gameDir.empty() && !waitOnly) {
        wprintf(L"No game folder chosen. Run with --wait and start the game yourself.\n");
        return 1;
    }
    wprintf(L"Mods: %s\nGame: %s\n", mods.c_str(), g_gameDir.c_str());
    const wchar_t* tier = InstalledTier();
    if (argc > 1 && wcscmp(argv[1], L"--hd") == 0) tier = L"hd";
    if (argc > 1 && wcscmp(argv[1], L"--uhd") == 0) tier = L"uhd";
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dll = path;
    dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"wwmi12.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        wprintf(L"not found: %s\n", dll.c_str());
        return 1;
    }
    ULONGLONG started = 0;
    if (FindProcess()) {
        wprintf(L"%s is already running. Injecting late; startup uploads will be missed.\n", kProcess);
    } else if (waitOnly) {
        wprintf(L"Waiting for %s. Start the game now.\n", kProcess);
    } else {
        wprintf(L"Starting the game on the %s tier...\n", tier);
        if (wcscmp(tier, L"hd") != 0) wprintf(L"Mod textures set by hash will not match on this tier.\n");
        WriteEngineSettings();
        started = GetTickCount64();
        if (!StartGame(tier)) {
            SetFileAttributesW(EngineIni().c_str(), FILE_ATTRIBUTE_NORMAL);
            return 1;
        }
    }
    DWORD pid = 0;
    while (!(pid = FindProcess())) Sleep(20);
    wprintf(L"Found pid %lu, injecting...\n", pid);
    const bool injected = Inject(pid, dll);
    if (injected) wprintf(L"Injected. Logs are in %%USERPROFILE%%\\wwmi12. Press F10 in game to update hashes for the character on screen.\n");
    if (started) {
        const ULONGLONG elapsed = GetTickCount64() - started;
        if (elapsed < kEngineIniReadOnlyMs) {
            wprintf(L"Keeping Engine.ini read-only while the game starts...\n");
            Sleep(static_cast<DWORD>(kEngineIniReadOnlyMs - elapsed));
        }
        SetFileAttributesW(EngineIni().c_str(), FILE_ATTRIBUTE_NORMAL);
    } else {
        Sleep(3000);
    }
    return injected ? 0 : 1;
}
