// Tests the injector's ini writer: test_ini <scratch dir>. It writes a small ini
// shaped like the game's Engine.ini, sets keys twice, and checks nothing else moved.
#define wmain InjectorMain
#include "../inject/inject.cpp"
#undef wmain

static std::string ReadAll(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        wprintf(L"usage: test_ini <scratch dir>\n");
        return 2;
    }
    const std::wstring engine = std::wstring(argv[1]) + L"\\Engine.ini", user = std::wstring(argv[1]) + L"\\UserEngine.ini";
    DeleteFileW(user.c_str());
    {
        std::ofstream f(engine, std::ios::binary | std::ios::trunc);
        f << "[Core.System]\r\nPaths=a\r\nPaths=b\r\n\r\n[/Script/Engine.RendererSettings]\r\nr.MaxAnisotropy=1\r\n\r\n";
    }
    SetIniValues(engine, "SystemSettings", {{"r.TextureStreaming", "1"}, {"r.MipMapLODBias", "-1"}});
    SetIniValues(engine, "SystemSettings", {{"r.MipMapLODBias", "-2"}});
    SetIniValues(engine, "/Script/Engine.RendererSettings", {{"r.MaxAnisotropy", "16"}});
    SetIniValues(user, "ConsoleVariables", {{"r.Kuro.SkeletalMesh.DistanceLODBaseFOV", "165"}});

    const std::string want =
        "[Core.System]\r\nPaths=a\r\nPaths=b\r\n\r\n[/Script/Engine.RendererSettings]\r\nr.MaxAnisotropy=16\r\n\r\n"
        "[SystemSettings]\r\nr.TextureStreaming=1\r\nr.MipMapLODBias=-2\r\n";
    const std::string wantUser = "[ConsoleVariables]\r\nr.Kuro.SkeletalMesh.DistanceLODBaseFOV=165\r\n";
    const std::string got = ReadAll(engine), gotUser = ReadAll(user);
    int failed = 0;
    if (got != want) {
        printf("Engine.ini FAIL, got:\n%s\n", got.c_str());
        ++failed;
    }
    if (gotUser != wantUser) {
        printf("UserEngine.ini FAIL, got:\n%s\n", gotUser.c_str());
        ++failed;
    }
    printf(failed ? "%d FAILED\n" : "all passed\n", failed);
    return failed ? 1 : 0;
}
