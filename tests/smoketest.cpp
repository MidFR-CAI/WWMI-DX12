// End-to-end check without the game. Loads wwmi12.dll, then renders like UE does:
// meshes suballocated from one default-heap buffer, filled through an upload heap
// with CopyBufferRegion. A generated mod ini holds the hashes 3DMigoto would give
// those buffers, and crossref.log has to report them.
//
// usage: smoketest <path to wwmi12.dll> <scratch dir>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "hash.h"

using namespace wwmi12;

#define CHECK(x)                                                         \
    do {                                                                 \
        HRESULT hr_ = (x);                                               \
        if (FAILED(hr_)) {                                               \
            printf("FAILED 0x%08lx: %s\n", (unsigned long)hr_, #x);      \
            exit(2);                                                     \
        }                                                                \
    } while (0)


static ID3D12Resource* MakeBuffer(ID3D12Device* device, D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&r)));
    return r;
}

static std::string ReadAll(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        printf("usage: smoketest <wwmi12.dll> <scratch dir>\n");
        return 2;
    }
    const std::wstring scratch = argv[2];
    const std::wstring modsDir = scratch + L"\\Mods";
    CreateDirectoryW(scratch.c_str(), nullptr);
    CreateDirectoryW(modsDir.c_str(), nullptr);
    DeleteFileW((scratch + L"\\crossref.log").c_str());
    DeleteFileW((scratch + L"\\toggles.ini").c_str());
    SetEnvironmentVariableW(L"WWMI12_LOG_DIR", scratch.c_str());
    SetEnvironmentVariableW(L"WWMI12_MODS", modsDir.c_str());

    // Two triangles' worth of vertices, large enough to pass the size filter.
    constexpr UINT kVertices = 300;
    std::vector<float> vertices(kVertices * 3);
    for (UINT i = 0; i < kVertices; ++i) {
        vertices[i * 3 + 0] = (i % 3 == 0) ? -0.5f : (i % 3 == 1 ? 0.5f : 0.0f);
        vertices[i * 3 + 1] = (i % 3 == 2) ? 0.5f : -0.5f;
        vertices[i * 3 + 2] = i * 0.001f;
    }
    std::vector<uint32_t> indices(kVertices);
    for (UINT i = 0; i < kVertices; ++i) indices[i] = i;
    const UINT vbBytes = static_cast<UINT>(vertices.size() * sizeof(float));
    const UINT ibBytes = static_cast<UINT>(indices.size() * sizeof(uint32_t));

    // Hashes as 3DMigoto would compute them under DX11.
    const uint32_t vbHash = BufferHash(Crc32c(0, vertices.data(), vbBytes), BufferDesc11{vbBytes, 0, 0x9, 0, 0, 0});
    // A 1024x1024 BC7 texture, hashed the way the offline solver proved against mods.
    std::vector<uint8_t> bc7(256 * 256 * 16);
    for (size_t i = 0; i < bc7.size(); ++i) bc7[i] = static_cast<uint8_t>((i * 2654435761u) >> 13);
    std::fill(bc7.begin(), bc7.end(), uint8_t(0));  // Decodes to black: only a mod texture draws red.
    const TextureDesc11 textureDesc{1024, 1024, 11, 1, DXGI_FORMAT_BC7_TYPELESS, 1, 0, 0, 0x8, 0, 0};
    const uint32_t textureHash = Crc32c(Crc32c(0, bc7.data(), bc7.size()), &textureDesc, sizeof(textureDesc));
    const uint32_t dynamicHash = BufferHash(0, BufferDesc11{4096, 0, 0x89, 0, 0, 0});  // Like a shape key buffer: desc only.
    {
        std::ofstream ini(modsDir + L"\\test.ini");
        char text[2048];
        snprintf(text, sizeof(text),
                 "[Constants]\nglobal persist $look = 0\nglobal $draw_other = 0\n[KeyLook]\nkey = vk_up\ntype = cycle\n$look = 0,1\n\n"
                 // Like Lucy's and Galbrena's inis: the draw tests a variable [Present] derives from the toggle.
                 "[Present]\nrun = CommandListProcessToggles\n"
                 "[CommandListProcessToggles]\n$draw_other = ($look == 1) && !($look == 0)\n\n"
                 "[CommandListOverrideSharedResources]\nib = ResourceIB\nvb0 = ResourcePos\nvb1 = ResourceVec\n\n"
                 "[ResourceIB]\nfilename = Meshes/Index.buf\n[ResourcePos]\nstride = 12\nfilename = Meshes/Position.buf\n"
                 "[ResourceVec]\nstride = 4\nfilename = Meshes/Vector.buf\n"
                 "[ResourceModTexture]\nfilename = Textures/red.dds\n\n"
                                  "[ResourceShaped]\nfilename = Textures/Components-0 t=12345678.dds\n\n"
                 "[TextureOverrideComponent0]\nhash = %08x\nmatch_first_index = 0\nmatch_index_count = 150\n"
                 "$\\WWMIv1\\vg_offset = 1\n$\\WWMIv1\\vg_count = 1\n"
                 "Resource\\RabbitFX\\Diffuse = ref ResourceModTexture\nrun = CommandList\\RabbitFX\\SetTextures\n"
                 "if $draw_other\n drawindexed = 3, 3, 0\nelse\n drawindexed = 3, 0, 0\nendif\n\n"
                 "[TextureOverrideComponent1]\nhash = %08x\nmatch_first_index = 150\nmatch_index_count = 150\n\n" // Hidden.

                 "[TextureOverrideShapeKeyScale]\nhash = %08x\n\n[TextureOverrideTexture9]\nhash = %08x\nthis = ResourceShaped\n",
                 vbHash, vbHash, dynamicHash, textureHash);
        ini << text;
    }
    // Mod mesh: one triangle in the top left corner, and one elsewhere that the
    // toggle does not select. The game's triangles are around the screen centre.
    CreateDirectoryW((modsDir + L"\\Meshes").c_str(), nullptr);
    // The first triangle starts off screen: the shader shifts it by the x translation of
    // bone 1, which is only set once the game's bone 0 is merged to vg_offset 1.
    const float modVertices[] = {-2, 1, 0, -1.5f, 1, 0, -2, 0.5f, 0, 0, -1, 0, -0.5f, -1, 0, 0, -0.5f, 0};
    const uint32_t modIndices[] = {0, 1, 2, 3, 4, 5};
    const uint32_t modVectors[6] = {};
    const auto writeFile = [&](const wchar_t* name, const void* data, size_t size) {
        std::ofstream f(modsDir + L"\\Meshes\\" + name, std::ios::binary);
        f.write(static_cast<const char*>(data), size);
    };
    // A solid red BC1 texture: both end colors are RGB565 red.
    {
        CreateDirectoryW((modsDir + L"\\Textures").c_str(), nullptr);
        uint8_t dds[136] = {};
        const uint32_t header[] = {0x20534444, 124, 0x1007, 4, 4, 8, 0, 1};
        memcpy(dds, header, sizeof(header));
        const uint32_t pixelFormatSize = 32, flags = 4, fourcc = 0x31545844;
        memcpy(dds + 76, &pixelFormatSize, 4);
        memcpy(dds + 80, &flags, 4);
        memcpy(dds + 84, &fourcc, 4);
        const uint8_t block[8] = {0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0};
        memcpy(dds + 128, block, 8);
        std::ofstream f(modsDir + L"\\Textures\\red.dds", std::ios::binary);
        f.write(reinterpret_cast<const char*>(dds), sizeof(dds));
    }
    // A texture with the same shape as the game's: it must be placed in its slot.
    {
        std::vector<uint8_t> dds(148);
        const uint32_t header[] = {0x20534444, 124, 0x1007, 1024, 1024, 4096, 0, 11};
        memcpy(dds.data(), header, sizeof(header));
        const uint32_t pixelFormatSize = 32, flags = 4, fourcc = 0x30315844, dxgi = 98, dimension = 3, arraySize = 1;
        memcpy(&dds[76], &pixelFormatSize, 4);
        memcpy(&dds[80], &flags, 4);
        memcpy(&dds[84], &fourcc, 4);
        memcpy(&dds[128], &dxgi, 4);
        memcpy(&dds[132], &dimension, 4);
        memcpy(&dds[140], &arraySize, 4);
        size_t bytes = 0;
        for (uint32_t size = 1024; size; size /= 2) bytes += size_t((size + 3) / 4) * ((size + 3) / 4) * 16;
        dds.resize(dds.size() + bytes);
        std::ofstream f(modsDir + L"\\Textures\\Components-0 t=12345678.dds", std::ios::binary);
        f.write(reinterpret_cast<const char*>(dds.data()), dds.size());
    }
    writeFile(L"Position.buf", modVertices, sizeof(modVertices));
    writeFile(L"Index.buf", modIndices, sizeof(modIndices));
    writeFile(L"Vector.buf", modVectors, sizeof(modVectors));

    // A second mod for the same mesh, like a face mod next to a body mod: it draws the
    // component the first one hides, as a triangle in the bottom left corner.
    {
        CreateDirectoryW((modsDir + L"\\Face").c_str(), nullptr);
        const float faceVertices[] = {-1, -1, 0, -1, -0.6f, 0, -0.6f, -1, 0};
        const uint32_t faceIndices[] = {0, 1, 2};
        std::ofstream(modsDir + L"\\Face\\Position.buf", std::ios::binary).write(reinterpret_cast<const char*>(faceVertices), sizeof(faceVertices));
        std::ofstream(modsDir + L"\\Face\\Index.buf", std::ios::binary).write(reinterpret_cast<const char*>(faceIndices), sizeof(faceIndices));
        std::ofstream(modsDir + L"\\Face\\Vector.buf", std::ios::binary).write(reinterpret_cast<const char*>(modVectors), 3 * 4);
        std::ofstream ini(modsDir + L"\\Face\\face.ini");
        char text[1024];
        snprintf(text, sizeof(text),
                 "[CommandListOverrideSharedResources]\nib = ResourceIB\nvb0 = ResourcePos\nvb1 = ResourceVec\n\n"
                 "[ResourceIB]\nfilename = Index.buf\n[ResourcePos]\nstride = 12\nfilename = Position.buf\n"
                 "[ResourceVec]\nstride = 4\nfilename = Vector.buf\n[ResourceRed]\nfilename = ../Textures/red.dds\n\n"
                 "[TextureOverrideFace]\nhash = %08x\nmatch_first_index = 150\nmatch_index_count = 150\n"
                 "Resource\\RabbitFX\\Diffuse = ref ResourceRed\nrun = CommandList\\RabbitFX\\SetTextures\ndrawindexed = 3, 0, 0\n",
                 vbHash);
        ini << text;
    }

    HMODULE dll = LoadLibraryW(argv[1]);
    if (!dll) {
        printf("could not load dll: %lu\n", GetLastError());
        return 2;
    }
    auto requestCapture = reinterpret_cast<void (*)()>(GetProcAddress(dll, "Wwmi12RequestCapture"));
    auto captureIdle = reinterpret_cast<int (*)()>(GetProcAddress(dll, "Wwmi12CaptureIdle"));
    auto pressModKey = reinterpret_cast<void (*)(int)>(GetProcAddress(dll, "Wwmi12PressModKey"));
    auto reloadMods = reinterpret_cast<void (*)()>(GetProcAddress(dll, "Wwmi12ReloadMods"));
    auto evictAll = reinterpret_cast<void (*)()>(GetProcAddress(dll, "Wwmi12EvictAll"));
    std::vector<uint32_t> before(400 * 300);
    Sleep(300);  // Hook setup runs on the DLL's own thread.

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"wwmi12_smoke";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"wwmi12 smoketest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 400, 300,
                                nullptr, nullptr, wc.hInstance, nullptr);

    ID3D12Device* device = nullptr;
    CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    // The DLL must not keep a reference: holding the game's throwaway first device
    // stopped its draw hooks from firing.
    device->AddRef();
    const ULONG deviceRefs = device->Release();
    D3D12_COMMAND_QUEUE_DESC qd{};
    ID3D12CommandQueue* queue = nullptr;
    CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));

    IDXGIFactory4* factory = nullptr;
    CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 400;
    sd.Height = 300;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* swap1 = nullptr;
    CHECK(factory->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &swap1));
    IDXGISwapChain3* swap = nullptr;
    CHECK(swap1->QueryInterface(IID_PPV_ARGS(&swap)));

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = 2;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    CHECK(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)));
    const UINT rtvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ID3D12Resource* backBuffers[2];
    for (UINT i = 0; i < 2; ++i) {
        CHECK(swap->GetBuffer(i, IID_PPV_ARGS(&backBuffers[i])));
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += i * SIZE_T(rtvStep);
        device->CreateRenderTargetView(backBuffers[i], nullptr, h);
    }

    D3D12_ROOT_PARAMETER boneParam{};
    boneParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    boneParam.Descriptor.ShaderRegister = 4;
    boneParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16, 0, 0, 0};
    D3D12_ROOT_PARAMETER rootParams[2] = {boneParam, {}};
    rootParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParams[1].DescriptorTable = {1, &srvRange};
    rootParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = rootParams;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers = &sampler;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* blob = nullptr;
    CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
    ID3D12RootSignature* root = nullptr;
    CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));

    // DXIL, built by dxc at compile time, as the game's shaders are.
    const std::string vsCode = ReadAll(L"" WWMI12_SMOKE_SHADERS L"/smoke_vs.cso");
    const std::string psCode = ReadAll(L"" WWMI12_SMOKE_SHADERS L"/smoke_ps.cso");
    if (vsCode.empty() || psCode.empty()) {
        printf("DXIL test shaders missing\n");
        return 2;
    }

    D3D12_INPUT_ELEMENT_DESC layout{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root;
    pd.VS = {vsCode.data(), vsCode.size()};
    pd.PS = {psCode.data(), psCode.size()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.InputLayout = {&layout, 1};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = nullptr;
    CHECK(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)));

    // Draw with a PSO from a pipeline library, the way UE gets most of them.
    ID3D12Device1* device1 = nullptr;
    CHECK(device->QueryInterface(IID_PPV_ARGS(&device1)));
    ID3D12PipelineLibrary* library = nullptr;
    CHECK(device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library)));
    CHECK(library->StorePipeline(L"smoke", pso));
    ID3D12PipelineState* loaded = nullptr;
    CHECK(library->LoadGraphicsPipeline(L"smoke", &pd, IID_PPV_ARGS(&loaded)));
    pso = loaded;

    // One pooled default buffer, meshes at nonzero offsets, as UE's pool allocator does.
    const UINT64 vbOffset = 0x10000, ibOffset = 0x20000, slot1Offset = 0x30000;
    ID3D12Resource* pool = MakeBuffer(device, D3D12_HEAP_TYPE_DEFAULT, 0x40000, D3D12_RESOURCE_STATE_COMMON);
    ID3D12Resource* upload = MakeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, 0x40000, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* mapped = nullptr;
    CHECK(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)));
    memcpy(mapped + 100, vertices.data(), vbBytes);
    memcpy(mapped + 0x10000, indices.data(), ibBytes);

    ID3D12CommandAllocator* allocator = nullptr;
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    ID3D12GraphicsCommandList* list = nullptr;
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)));

    ID3D12Fence* fence = nullptr;
    CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fenceValue = 0;
    const auto waitIdle = [&] {
        CHECK(queue->Signal(fence, ++fenceValue));
        CHECK(fence->SetEventOnCompletion(fenceValue, event));
        WaitForSingleObject(event, INFINITE);
    };

    D3D12_HEAP_PROPERTIES textureHeap{};
    textureHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC textureRes{};
    textureRes.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    textureRes.Width = 1024;
    textureRes.Height = 1024;
    textureRes.DepthOrArraySize = 1;
    textureRes.MipLevels = 11;
    textureRes.Format = DXGI_FORMAT_BC7_TYPELESS;
    textureRes.SampleDesc.Count = 1;
    ID3D12Resource* gameTexture = nullptr;
    CHECK(device->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &textureRes, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&gameTexture)));
    ID3D12Resource* textureUpload = MakeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, 0x200000, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* textureCpu = nullptr;
    CHECK(textureUpload->Map(0, nullptr, reinterpret_cast<void**>(&textureCpu)));
    memcpy(textureCpu + 0x1000, bc7.data(), bc7.size());
    D3D12_TEXTURE_COPY_LOCATION textureTo{}, textureFrom{};
    textureTo.pResource = gameTexture;
    textureTo.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    textureFrom.pResource = textureUpload;
    textureFrom.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    textureFrom.PlacedFootprint.Offset = 0x1000;
    textureFrom.PlacedFootprint.Footprint = {DXGI_FORMAT_BC7_TYPELESS, 1024, 1024, 1, 4096};
    list->CopyTextureRegion(&textureTo, 0, 0, 0, &textureFrom, nullptr);
    D3D12_RESOURCE_BARRIER textureBarrier{};
    textureBarrier.Transition.pResource = gameTexture;
    textureBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    textureBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    textureBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &textureBarrier);
    // As UE does: a view in a CPU-only heap, copied into a visible heap, bound as a table.
    D3D12_DESCRIPTOR_HEAP_DESC offlineDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC onlineDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ID3D12DescriptorHeap* offlineHeap = nullptr;
    ID3D12DescriptorHeap* onlineHeap = nullptr;
    CHECK(device->CreateDescriptorHeap(&offlineDesc, IID_PPV_ARGS(&offlineHeap)));
    CHECK(device->CreateDescriptorHeap(&onlineDesc, IID_PPV_ARGS(&onlineHeap)));
    const UINT srvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_BC7_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 11;
    D3D12_CPU_DESCRIPTOR_HANDLE offlineSrv = offlineHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(gameTexture, &srv, offlineSrv);
    D3D12_CPU_DESCRIPTOR_HANDLE onlineSrv = onlineHeap->GetCPUDescriptorHandleForHeapStart();
    onlineSrv.ptr += 5 * SIZE_T(srvStep);
    device->CopyDescriptorsSimple(1, onlineSrv, offlineSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    onlineSrv.ptr += SIZE_T(srvStep);  // The same texture in t3, free for the shape match...
    device->CopyDescriptorsSimple(1, onlineSrv, offlineSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    onlineSrv.ptr += SIZE_T(srvStep);  // ...and in t4, which must then follow by identity.
    device->CopyDescriptorsSimple(1, onlineSrv, offlineSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_GPU_DESCRIPTOR_HANDLE srvTable = onlineHeap->GetGPUDescriptorHandleForHeapStart();
    srvTable.ptr += 3 * uint64_t(srvStep);  // The texture lands in slot t2 of this table.

    list->CopyBufferRegion(pool, vbOffset, upload, 100, vbBytes);
    list->CopyBufferRegion(pool, ibOffset, upload, 0x10000, ibBytes);
    D3D12_RESOURCE_BARRIER poolBarrier{};
    poolBarrier.Transition.pResource = pool;
    poolBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    poolBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    poolBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
    list->ResourceBarrier(1, &poolBarrier);
    CHECK(list->Close());
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    waitIdle();

    const D3D12_GPU_VIRTUAL_ADDRESS base = pool->GetGPUVirtualAddress();
    const D3D12_VERTEX_BUFFER_VIEW vbv[2] = {{base + vbOffset, vbBytes, 12}, {base + slot1Offset, 4096, 4}};
    const D3D12_INDEX_BUFFER_VIEW ibv{base + ibOffset, ibBytes, DXGI_FORMAT_R32_UINT};

    D3D12_INPUT_ELEMENT_DESC unused{};
    (void)unused;

    // The game's bones: bone 0 translates by +1 in x, bone 1 is unused.
    const float gameBones[12] = {1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0};
    ID3D12Resource* boneBuffer = MakeBuffer(device, D3D12_HEAP_TYPE_UPLOAD, 65536, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* boneCpu = nullptr;
    CHECK(boneBuffer->Map(0, nullptr, reinterpret_cast<void**>(&boneCpu)));
    memset(boneCpu, 0, 65536);
    memcpy(boneCpu, gameBones, sizeof(gameBones));

    bool requested = false;
    int frame = 0;
    std::vector<uint32_t> pixels(400 * 300);
    ID3D12Resource* readback = MakeBuffer(device, D3D12_HEAP_TYPE_READBACK, 400 * 4 * 300 + 65536, D3D12_RESOURCE_STATE_COPY_DEST);
    for (; frame < 400; ++frame) {
        const UINT index = swap->GetCurrentBackBufferIndex();
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator, pso));

        D3D12_RESOURCE_BARRIER b{};
        b.Transition.pResource = backBuffers[index];
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        list->ResourceBarrier(1, &b);

        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += index * SIZE_T(rtvStep);
        const float clear[4] = {0, 0.1f, 0.2f, 1};
        list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{0, 0, 400, 300, 0, 1};
        D3D12_RECT sc{0, 0, 400, 300};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->SetGraphicsRootSignature(root);
        list->SetDescriptorHeaps(1, &onlineHeap);
        list->SetGraphicsRootConstantBufferView(0, boneBuffer->GetGPUVirtualAddress());
        list->SetGraphicsRootDescriptorTable(1, srvTable);
        list->SetPipelineState(pso);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->IASetIndexBuffer(&ibv);
        list->IASetVertexBuffers(0, 2, vbv);
        list->DrawIndexedInstanced(150, 1, 0, 0, 0);
        list->DrawIndexedInstanced(150, 1, 150, 0, 0);

        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = backBuffers[index];
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = readback;
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 400, 300, 1, 1600};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        list->ResourceBarrier(1, &b);
        CHECK(list->Close());
        queue->ExecuteCommandLists(1, lists);
        CHECK(swap->Present(1, 0));
        waitIdle();

        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);

        if (frame == 20) {
            requestCapture();
            requested = true;
        }
        // The mod's [KeyLook] cycles $look, which picks the other triangle.
        if (frame == 90) {
            void* data = nullptr;
            CHECK(readback->Map(0, nullptr, &data));
            memcpy(before.data(), data, before.size() * 4);
            readback->Unmap(0, nullptr);
            pressModKey(VK_UP);
        }
        // Like F6: the mod is rebuilt and matched to the mesh already uploaded.
        if (frame == 100) reloadMods();
        // Like the VRAM budget scaling down mods off screen: the next draws bring their full
        // textures back, and draw with the small copies meanwhile.
        if (frame == 150) evictAll();
        if (requested && frame > 200 && captureIdle()) break;
    }
    printf("rendered %d frames\n", frame);
    {
        void* data = nullptr;
        CHECK(readback->Map(0, nullptr, &data));
        memcpy(pixels.data(), data, pixels.size() * 4);
        readback->Unmap(0, nullptr);
    }
    const auto red = [&](int x, int y) { return (pixels[y * 400 + x] & 0xff) > 128; };
    const auto redBefore = [&](int x, int y) { return (before[y * 400 + x] & 0xff) > 128; };

    std::string crossref;
    for (int i = 0; i < 100 && crossref.find("== MOD HASHES NOT SEEN") == std::string::npos; ++i) {
        Sleep(50);
        crossref = ReadAll(scratch + L"\\crossref.log");
    }
    Sleep(300);
    crossref = ReadAll(scratch + L"\\crossref.log");
    const std::string frameLog = ReadAll(scratch + L"\\frame.log");

    char vbText[16], dynText[16];
    snprintf(vbText, sizeof(vbText), "%08x", vbHash);
    snprintf(dynText, sizeof(dynText), "%08x", dynamicHash);
    int failed = 0;
    const auto expect = [&](const char* what, bool ok) {
        printf("%-58s %s\n", what, ok ? "ok" : "FAIL");
        if (!ok) ++failed;
    };
    expect("frame.log has both draws", frameLog.find("first=150") != std::string::npos);
    expect("frame.log has DXIL shader hashes", frameLog.find("I ps=") != std::string::npos);
    expect("frame.log has the input layout", frameLog.find("POSITION0@0+0:6") != std::string::npos);
    expect("vb0 hash matched (suballocated, data+desc)",
           crossref.find(std::string(vbText) + " vb0-component") != std::string::npos &&
               crossref.find("data+desc") != std::string::npos);
    expect("desc-only hash matched in vb1", crossref.find(std::string(dynText) + " shapekey") != std::string::npos);
    expect("DLL holds no reference to a created device", deviceRefs == 1);
    expect("mod mesh on screen, moved by merged skeleton, red from mod texture", redBefore(20, 20));
    expect("game mesh is gone", !red(200, 170));
    expect("a second mod for the same mesh draws its component", red(10, 292) && redBefore(10, 292));
    expect("draw not selected by the toggle stays off", !redBefore(385, 285) && redBefore(20, 20));
    expect("mod key switches to the other draw", red(385, 285) && !red(20, 20));
    {
        const std::string log = ReadAll(scratch + L"\\wwmi12.log");
        expect("VRAM: textures scaled down, full ones evicted", log.find("textures scaled down while off screen") != std::string::npos);
        expect("VRAM: full textures back when drawn", log.find("full textures back in VRAM") != std::string::npos);
    }
    expect("reload matched the mesh already uploaded", ReadAll(scratch + L"\\wwmi12.log").find("mods reloaded: 1 meshes") != std::string::npos);
    expect("toggle saved for the next run", ReadAll(scratch + L"\\toggles.ini").find("test.ini|$look=1") != std::string::npos);
    expect("geometry check found every component of both mods", crossref.find("3/3 components") != std::string::npos);
    expect("vb0 counted as read by the PSO", crossref.find("vb0-component    2 draws (2 via") != std::string::npos);
    expect("unused vb1 counted as stale", crossref.find("shapekey         2 draws (0 via") != std::string::npos);
    expect("numbered copy of the capture", !ReadAll(scratch + L"\\crossref.1.log").empty());

    const std::string log = ReadAll(scratch + L"\\wwmi12.log");
    expect("bound table traced back to the texture", ReadAll(scratch + L"\\wwmi12.log").find("t2 1024x1024 mips=11 arr=1 fmt=97 view=98") != std::string::npos);
    expect("pixel shader analysed as RabbitFX transparent", ReadAll(scratch + L"\\wwmi12.log").find("RabbitFX transparent, 1 outputs, samples t3,t4,t2") != std::string::npos);
    expect("RabbitFX diffuse placed in the register its sample reads", ReadAll(scratch + L"\\wwmi12.log").find("RabbitFX diffuse, component 0 t2") != std::string::npos);
    expect("this= replaced in one slot by hash", ReadAll(scratch + L"\\wwmi12.log").find("component 0 t3") != std::string::npos);
    expect("this= replaced wherever the texture is bound", ReadAll(scratch + L"\\wwmi12.log").find("component 0 t4") != std::string::npos);
    expect("BC7 upload produces the mod texture hash", ReadAll(scratch + L"\\wwmi12.log").find("texture MATCH") != std::string::npos);
    expect("log confirms the mod loaded", ReadAll(scratch + L"\\wwmi12.log").find("mod loaded: test.ini") != std::string::npos);
    expect("no errors in wwmi12.log", log.find("[ERROR]") == std::string::npos);
    if (failed) {
        printf("--- crossref.log\n%s\n--- wwmi12.log\n%s\n", crossref.c_str(), log.c_str());
    }
    printf(failed ? "%d FAILED\n" : "smoke test passed\n", failed);
    return failed ? 1 : 0;
}
