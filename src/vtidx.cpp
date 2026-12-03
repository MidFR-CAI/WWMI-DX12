// CINTERFACE exposes the COM vtables as C structs, so slot numbers can be derived
// by the compiler instead of being hand-counted. It is why this is its own file.
#define CINTERFACE
#include <cstddef>

#include <d3d12.h>
#include <dxgi1_4.h>

#include "vtidx.h"

#define SLOT(iface, method) static_cast<int>(offsetof(iface##Vtbl, method) / sizeof(void*))

namespace wwmi12::vt {

const int DevCreateDescriptorHeap = SLOT(ID3D12Device, CreateDescriptorHeap);
const int DevCreateShaderResourceView = SLOT(ID3D12Device, CreateShaderResourceView);
const int DevCopyDescriptors = SLOT(ID3D12Device, CopyDescriptors);
const int DevCopyDescriptorsSimple = SLOT(ID3D12Device, CopyDescriptorsSimple);
const int DevCreateConstantBufferView = SLOT(ID3D12Device, CreateConstantBufferView);
const int DevCreateUnorderedAccessView = SLOT(ID3D12Device, CreateUnorderedAccessView);
const int DevCreateRootSignature = SLOT(ID3D12Device, CreateRootSignature);
const int DevCreateCommandQueue = SLOT(ID3D12Device, CreateCommandQueue);
const int DevCreateCommandList = SLOT(ID3D12Device, CreateCommandList);
const int DevCreateGraphicsPipelineState = SLOT(ID3D12Device, CreateGraphicsPipelineState);
const int DevCreateComputePipelineState = SLOT(ID3D12Device, CreateComputePipelineState);
const int DevCreateCommittedResource = SLOT(ID3D12Device, CreateCommittedResource);
const int DevCreatePlacedResource = SLOT(ID3D12Device, CreatePlacedResource);
const int Dev2CreatePipelineState = SLOT(ID3D12Device2, CreatePipelineState);
const int LibLoadGraphicsPipeline = SLOT(ID3D12PipelineLibrary, LoadGraphicsPipeline);
const int LibLoadComputePipeline = SLOT(ID3D12PipelineLibrary, LoadComputePipeline);
const int Lib1LoadPipeline = SLOT(ID3D12PipelineLibrary1, LoadPipeline);
const int Dev4CreateCommandList1 = SLOT(ID3D12Device4, CreateCommandList1);
const int Dev4CreateCommittedResource1 = SLOT(ID3D12Device4, CreateCommittedResource1);
const int Dev8CreateCommittedResource2 = SLOT(ID3D12Device8, CreateCommittedResource2);
const int Dev8CreatePlacedResource1 = SLOT(ID3D12Device8, CreatePlacedResource1);

const int ResMap = SLOT(ID3D12Resource, Map);

const int ListReset = SLOT(ID3D12GraphicsCommandList, Reset);
const int ListCopyBufferRegion = SLOT(ID3D12GraphicsCommandList, CopyBufferRegion);
const int ListCopyResource = SLOT(ID3D12GraphicsCommandList, CopyResource);
const int ListCopyTextureRegion = SLOT(ID3D12GraphicsCommandList, CopyTextureRegion);
const int ListIASetIndexBuffer = SLOT(ID3D12GraphicsCommandList, IASetIndexBuffer);
const int ListIASetVertexBuffers = SLOT(ID3D12GraphicsCommandList, IASetVertexBuffers);
const int ListDrawIndexedInstanced = SLOT(ID3D12GraphicsCommandList, DrawIndexedInstanced);
const int ListDrawInstanced = SLOT(ID3D12GraphicsCommandList, DrawInstanced);
const int ListSetPipelineState = SLOT(ID3D12GraphicsCommandList, SetPipelineState);
const int ListExecuteIndirect = SLOT(ID3D12GraphicsCommandList, ExecuteIndirect);
const int ListSetGraphicsRootSignature = SLOT(ID3D12GraphicsCommandList, SetGraphicsRootSignature);
const int ListSetGraphicsRootConstantBufferView = SLOT(ID3D12GraphicsCommandList, SetGraphicsRootConstantBufferView);
const int ListSetComputeRootConstantBufferView = SLOT(ID3D12GraphicsCommandList, SetComputeRootConstantBufferView);
const int ListSetGraphicsRootDescriptorTable = SLOT(ID3D12GraphicsCommandList, SetGraphicsRootDescriptorTable);
const int ListSetDescriptorHeaps = SLOT(ID3D12GraphicsCommandList, SetDescriptorHeaps);

const int QueueExecuteCommandLists = SLOT(ID3D12CommandQueue, ExecuteCommandLists);

const int SwapPresent = SLOT(IDXGISwapChain, Present);
const int SwapPresent1 = SLOT(IDXGISwapChain1, Present1);

}  // namespace wwmi12::vt
