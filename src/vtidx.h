// Vtable slots, taken from the SDK's C interface definitions (see vtidx.cpp).
#pragma once

namespace wwmi12::vt {

extern const int DevCreateDescriptorHeap, DevCreateShaderResourceView, DevCopyDescriptors, DevCopyDescriptorsSimple;
extern const int DevCreateConstantBufferView, DevCreateUnorderedAccessView;
extern const int DevCreateRootSignature, DevCreateCommandQueue, DevCreateCommandList, DevCreateGraphicsPipelineState,
    DevCreateComputePipelineState, DevCreateCommittedResource, DevCreatePlacedResource;
extern const int Dev2CreatePipelineState;
extern const int LibLoadGraphicsPipeline, LibLoadComputePipeline, Lib1LoadPipeline;
extern const int Dev4CreateCommandList1, Dev4CreateCommittedResource1;
extern const int Dev8CreateCommittedResource2, Dev8CreatePlacedResource1;

extern const int ResMap;

extern const int ListReset, ListCopyBufferRegion, ListCopyResource, ListCopyTextureRegion, ListIASetIndexBuffer, ListIASetVertexBuffers,
    ListDrawIndexedInstanced, ListDrawInstanced, ListSetPipelineState, ListExecuteIndirect,
    ListSetGraphicsRootSignature, ListSetGraphicsRootConstantBufferView, ListSetComputeRootConstantBufferView, ListSetGraphicsRootDescriptorTable, ListSetDescriptorHeaps;

extern const int QueueExecuteCommandLists;

extern const int SwapPresent, SwapPresent1;

}  // namespace wwmi12::vt
