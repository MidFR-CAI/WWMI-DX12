#include "capture.h"
#include "common.h"
#include "hooks.h"
#include "replace.h"
#include "report.h"
#include "tracker.h"

using namespace wwmi12;

namespace {

constexpr int kHotkey = VK_F10;
constexpr int kToggleKey = VK_F9;
constexpr int kDiffuseKey = VK_F8;
// The debug keys below only work with Alt held, so normal play cannot set them off.
constexpr int kHideKey = VK_F7;
constexpr int kHideKeyAlternate = VK_OEM_4;  // [ for when something else owns F7.
constexpr int kReloadKey = VK_F6;            // Like XXMI's F10: read the Mods folder again.
constexpr int kVariantKey = VK_OEM_5;        // \: the hidden component drawn with one change.
constexpr int kPassKey = VK_OEM_6;           // ]: one pass of the hidden component with the game's mesh.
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
    bool wasDown = false, toggleWasDown = false, diffuseWasDown = false, hideWasDown = false, passWasDown = false, reloadWasDown = false, variantWasDown = false, failSafeReported = false, triedLate = false;
    for (;;) {
        Sleep(kPollMs);
        Guard("PollModKeys", [] { replace::PollModKeys(); });
        const bool down = (GetAsyncKeyState(kHotkey) & 0x8000) != 0;
        if (down && !wasDown) {
            capture::Request();
            replace::RefreshTextureReport();
            MessageBeep(MB_ICONASTERISK);
        }
        wasDown = down;

        const bool toggleDown = (GetAsyncKeyState(kToggleKey) & 0x8000) != 0;
        if (toggleDown && !toggleWasDown && g_failSafe.load()) {
            g_faultsSinceReset.store(0);
            g_failSafe.store(false);
            failSafeReported = false;
            LogInfo("fail-safe reset with F9: mods on again");
            MessageBeep(MB_OK);
        } else if (toggleDown && !toggleWasDown) {
            const bool on = replace::ToggleEnabled();
            LogInfo("mods %s", on ? "on" : "off");
            MessageBeep(on ? MB_OK : MB_ICONHAND);
        }
        toggleWasDown = toggleDown;

        if (g_failSafe.load() && !failSafeReported) {
            failSafeReported = true;
            LogError("%llu faults: mods switched off to keep the game safe. Press F9 to try again; please send wwmi12.log",
                     (unsigned long long)kFailSafeFaults);
            MessageBeep(MB_ICONHAND);
        }

        const bool diffuseDown = (GetAsyncKeyState(kDiffuseKey) & 0x8000) != 0;
        if (diffuseDown && !diffuseWasDown) {
            const bool on = replace::ToggleRabbitTextures();
            LogInfo("RabbitFX textures %s", on ? "on" : "off");
            MessageBeep(on ? MB_OK : MB_ICONHAND);
        }
        diffuseWasDown = diffuseDown;

        const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        const bool hideDown = alt && ((GetAsyncKeyState(kHideKey) | GetAsyncKeyState(kHideKeyAlternate)) & 0x8000) != 0;
        if (hideDown && !hideWasDown) {
            const int hidden = replace::CycleHiddenComponent();
            LogInfo("hiding component %d", hidden);
            MessageBeep(hidden < 0 ? MB_ICONHAND : MB_OK);
        }
        hideWasDown = hideDown;

        const bool reloadDown = (GetAsyncKeyState(kReloadKey) & 0x8000) != 0;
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

        const bool variantDown = alt && (GetAsyncKeyState(kVariantKey) & 0x8000) != 0;
        if (variantDown && !variantWasDown) {
            static const char* const kNames[] = {"hidden", "no shape keys", "triangles turned round", "opaque vertex colours"};
            const int variant = replace::CycleVariant();
            if (variant < 0) {
                LogInfo("Alt+\\ does nothing until Alt+[ has picked a component");
            } else {
                LogInfo("hidden component variant %d: %s", variant, kNames[variant]);
            }
            MessageBeep(variant <= 0 ? MB_ICONHAND : MB_OK);
        }
        variantWasDown = variantDown;

        const bool passDown = alt && (GetAsyncKeyState(kPassKey) & 0x8000) != 0;
        if (passDown && !passWasDown) {
            const int pass = replace::CycleOriginalPass();
            if (pass == -2) {
                LogInfo("Alt+] does nothing until Alt+[ has picked a component");
            } else {
                if (pass < 0) {
                    LogInfo("hidden component hidden again");
                } else if (pass >= 200) {
                    LogInfo("hidden component: every pass but pass %d drawn with the game mesh", pass - 200);
                } else if (pass >= 100) {
                    LogInfo("hidden component: every pass drawn with the game mesh");
                } else {
                    LogInfo("hidden component: pass %d drawn with the game mesh", pass);
                }
            }
            MessageBeep(pass < 0 ? MB_ICONHAND : MB_OK);
        }
        passWasDown = passDown;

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
