#include "capture.h"
#include "common.h"
#include "hooks.h"
#include "replace.h"
#include "report.h"
#include "tracker.h"

using namespace wwmi12;

namespace {

// Both keys need Alt held, so normal play cannot set them off.
constexpr int kToggleKey = VK_F9;   // Alt+F9: mods on or off (also resets the fail-safe).
constexpr int kReloadKey = VK_F10;  // Alt+F10: read the Mods folder again, like XXMI's F10.
constexpr int kHashFixKey = VK_F8;  // Alt+F8: update the hashes of the on-screen character's mod (hashfix.h).
constexpr DWORD kPollMs = 30;
constexpr ULONGLONG kStatsMs = 15000;
constexpr ULONGLONG kVramMs = 2000;
constexpr ULONGLONG kLateAttachMs = 45000;

bool ProcessHasVisibleWindow() {
    struct Ctx {
        DWORD pid;
        bool found;
    } ctx{GetCurrentProcessId(), false};
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto c = reinterpret_cast<Ctx*>(param);
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == c->pid && IsWindowVisible(hwnd)) {
                c->found = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

void LogStats() {
    const auto& s = g_stats;
    LogInfo("stats: presents=%llu ecl=%llu copies=%llu hashed=%llu (%llu MB) dynamic=%llu otherheap=%llu buffers=%llu psos=%llu maps=%llu faults=%llu tracked=%zu records=%zu replaced=%llu textured=%llu indexed=%llu instanced=%llu armed=%llu brokenhooks=%d textures=%llu texmatch=%llu",
            (unsigned long long)s.presents.load(), (unsigned long long)s.ecls.load(), (unsigned long long)s.copies.load(),
            (unsigned long long)s.copiesHashed.load(), (unsigned long long)(s.bytesHashed.load() >> 20),
            (unsigned long long)s.copiesSkippedDynamic.load(), (unsigned long long)s.copiesOtherHeap.load(),
            (unsigned long long)s.buffersCreated.load(), (unsigned long long)s.psosCreated.load(),
            (unsigned long long)s.maps.load(), (unsigned long long)s.faults.load(), GetTracker().BufferCount(),
            GetTracker().CopyCount(), (unsigned long long)replace::g_replacedDraws.load(), (unsigned long long)replace::g_texturedDraws.load(),
            (unsigned long long)replace::g_indexedDrawHits.load(), (unsigned long long)replace::g_instancedDrawHits.load(),
            (unsigned long long)replace::g_armedDraws.load(), BrokenDrawHooks(),
            (unsigned long long)TexturesHashed(), (unsigned long long)TexturesMatched());
    LogTextureCounters();
}

DWORD WINAPI MainThread(void*) {
    LogInit();
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    LogInfo("wwmi12 milestone 1, pid %lu, %s", GetCurrentProcessId(), ToUtf8(exe).c_str());
    LogInfo("command line: %s", ToUtf8(GetCommandLineW()).c_str());
    if (wcsstr(GetCommandLineW(), L"-dx11")) LogError("game was started with -dx11: nothing will be captured");
    if (GetModuleHandleW(L"d3d11.dll")) LogInfo("note: d3d11.dll is already loaded");

    if (!InstallCreateDeviceHook()) LogError("startup failed: no hooks installed");
    PostJob([] { Guard("LoadModIndex", [] { LoadModIndex(); }); });

    const ULONGLONG start = GetTickCount64();
    ULONGLONG lastStats = start, lastVram = start;
    bool toggleWasDown = false, reloadWasDown = false, fixWasDown = false, failSafeReported = false, triedLate = false;
    for (;;) {
        Sleep(kPollMs);
        Guard("PollModKeys", [] { replace::PollModKeys(); });
        const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;

        const bool toggleDown = alt && (GetAsyncKeyState(kToggleKey) & 0x8000) != 0;
        if (toggleDown && !toggleWasDown && g_failSafe.load()) {
            g_faultsSinceReset.store(0);
            g_failSafe.store(false);
            failSafeReported = false;
            LogInfo("fail-safe reset with Alt+F9: mods on again");
            MessageBeep(MB_OK);
        } else if (toggleDown && !toggleWasDown) {
            const bool on = replace::ToggleEnabled();
            LogInfo("mods %s", on ? "on" : "off");
            MessageBeep(on ? MB_OK : MB_ICONHAND);
        }
        toggleWasDown = toggleDown;

        if (g_failSafe.load() && !failSafeReported) {
            failSafeReported = true;
            LogError("%llu faults: mods switched off to keep the game safe. Press Alt+F9 to try again; please send wwmi12.log",
                     (unsigned long long)kFailSafeFaults);
            MessageBeep(MB_ICONHAND);
        }

        const bool reloadDown = alt && (GetAsyncKeyState(kReloadKey) & 0x8000) != 0;
        if (reloadDown && !reloadWasDown) {
            LogInfo("reloading mods");
            PostJob([] {
                Guard("ReloadMods", [] {
                    replace::ReloadMods();
                    MessageBeep(MB_OK);
                });
            });
        }
        reloadWasDown = reloadDown;

        const bool plainF10 = !alt && !(GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                              !(GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState(VK_F10) & 0x8000);
        const bool fixDown = plainF10 || (alt && (GetAsyncKeyState(kHashFixKey) & 0x8000));
        if (fixDown && !fixWasDown) {
            replace::RequestHashFix();
        }
        fixWasDown = fixDown;

        const ULONGLONG now = GetTickCount64();
        if (now - lastVram >= kVramMs) {
            lastVram = now;
            Guard("ManageVram", [] { replace::ManageVram(); });
        }
        if (now - lastStats >= kStatsMs) {
            lastStats = now;
            LogStats();
            replace::RefreshTextureReport();
        }
        if (!triedLate && !DeviceSeen() && now - start >= kLateAttachMs && ProcessHasVisibleWindow()) {
            triedLate = true;
            // d3d12.dll proves nothing, we load it ourselves. D3D12Core.dll only
            // appears once a device exists, so a DX11 game is left alone here.
            if (GetModuleHandleW(L"D3D12Core.dll")) {
                LogInfo("no D3D12CreateDevice seen after %llu s, trying late attach", (unsigned long long)((now - start) / 1000));
                Guard("LateAttach", [] { LateAttach(); });
            } else {
                LogError("no D3D12 device after %llu s: the game may be running in DX11 mode", (unsigned long long)((now - start) / 1000));
            }
        }
    }
}

}  // namespace

// For the smoke test, which has no keyboard.
extern "C" __declspec(dllexport) void Wwmi12RequestCapture() { capture::Request(); }
extern "C" __declspec(dllexport) void Wwmi12PressModKey(int vk) { replace::PressModKey(vk); }
extern "C" __declspec(dllexport) void Wwmi12ReloadMods() {
    PostJob([] { Guard("ReloadMods", [] { replace::ReloadMods(); }); });
}
extern "C" __declspec(dllexport) void Wwmi12EvictAll() {
    Guard("ManageVram", [] { replace::ManageVram(true); });
}
extern "C" __declspec(dllexport) int Wwmi12CaptureIdle() { return capture::Idle() ? 1 : 0; }

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        // Pin the DLL: hooks must stay valid until the process exits.
        HMODULE pinned;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
        HANDLE thread = CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
