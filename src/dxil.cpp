#include "dxil.h"

#include <windows.h>
// WIN32_LEAN_AND_MEAN leaves out the COM declarations dxcapi.h builds on.
#include <objidl.h>
#include <unknwn.h>

#include <dxcapi.h>

#include <mutex>

#include "log.h"

namespace wwmi12::dxil {
namespace {

IDxcLibrary* g_library = nullptr;
IDxcCompiler* g_compiler = nullptr;

void Load() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Load), &self);
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring dll = path;
    dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"dxcompiler.dll";
    HMODULE dxc = LoadLibraryW(dll.c_str());
    auto create = dxc ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dxc, "DxcCreateInstance")) : nullptr;
    if (!create || FAILED(create(CLSID_DxcLibrary, IID_PPV_ARGS(&g_library))) ||
        FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&g_compiler)))) {
        LogError("dxcompiler.dll not usable at %s: RabbitFX textures are disabled", ToUtf8(dll).c_str());
        g_library = nullptr;
        g_compiler = nullptr;
    }
}

}  // namespace

std::optional<std::string> Disassemble(const void* code, size_t size) {
    static std::once_flag once;
    std::call_once(once, Load);
    if (!g_compiler) return std::nullopt;
    IDxcBlobEncoding* blob = nullptr;
    IDxcBlobEncoding* text = nullptr;
    std::optional<std::string> out;
    if (SUCCEEDED(g_library->CreateBlobWithEncodingFromPinned(code, static_cast<UINT32>(size), 0, &blob)) &&
        SUCCEEDED(g_compiler->Disassemble(blob, &text)) && text) {
        out.emplace(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
    }
    if (text) text->Release();
    if (blob) blob->Release();
    return out;
}

}  // namespace wwmi12::dxil
