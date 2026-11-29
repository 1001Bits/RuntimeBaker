// Faster Objects FO4: the culler's D3D11 passes (see GpuPasses.h), ported from our Skyrim plugin (src/Occlusion.cpp).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/GpuPasses.h"

#include <Windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <format>
#include <initializer_list>

namespace fobj::cull {
namespace {
template <class Fn>
bool MakeShader(const char* source, std::size_t size, const char* name, const char* entry, const char* target, std::string& error, Fn&& create) {
    ID3DBlob* code{};
    if (!CompileShader(source, size, name, entry, target, &code, error)) return false;
    const HRESULT hr = create(code);
    code->Release();
    if (FAILED(hr)) {
        error = std::format("creating shader {} of {}: 0x{:08X}", entry, name, static_cast<std::uint32_t>(hr));
        return false;
    }
    return true;
}
bool Failed(HRESULT hr, const char* what, std::string& error) {
    if (SUCCEEDED(hr)) return false;
    error = std::format("{}: 0x{:08X}", what, static_cast<std::uint32_t>(hr));
    return true;
}
}  // namespace

bool CompileShader(const char* source, std::size_t size, const char* name, const char* entry, const char* target, ID3DBlob** code, std::string& error) {
    static const HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    static const auto compile = compiler ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile"))) : nullptr;
    if (!compile) {
        error = "d3dcompiler_47.dll unavailable";
        return false;
    }
    ID3DBlob* errors{};
    const HRESULT hr = compile(source, size, name, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code, &errors);
    if (FAILED(hr)) {
        error = std::format("shader {} of {}: {}", entry, name, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no message");
        if (errors) errors->Release();
        return false;
    }
    if (errors) errors->Release();
    return true;
}

DXGI_FORMAT DepthViewFormat(DXGI_FORMAT textureFormat) noexcept {
    switch (textureFormat) {
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// ---- guards -----------------------------------------------------------------------------------------------------------------------------

PipelineGuard::PipelineGuard(ID3D11DeviceContext* context) : c(context) {
    c->IAGetInputLayout(&layout);
    c->IAGetPrimitiveTopology(&topology);
    c->IAGetVertexBuffers(0, 1, &vertexBuffer, &stride, &offset);
    c->IAGetIndexBuffer(&indexBuffer, &indexFormat, &indexOffset);
    c->VSGetShader(&vs, nullptr, nullptr);
    c->VSGetShaderResources(0, 1, &vsView);
    c->VSGetConstantBuffers(0, 1, &vsParams);
    c->HSGetShader(&hs, nullptr, nullptr);
    c->DSGetShader(&ds, nullptr, nullptr);
    c->GSGetShader(&gs, nullptr, nullptr);
    c->PSGetShader(&ps, nullptr, nullptr);
    c->PSGetShaderResources(0, 1, &psView);
    c->PSGetConstantBuffers(0, 1, &psParams);
    c->RSGetState(&raster);
    c->RSGetViewports(&viewportCount, viewports);
    c->RSGetScissorRects(&scissorCount, scissors);
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, &depth);
    c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, uavs);
    c->OMGetDepthStencilState(&depthState, &stencilRef);
    c->OMGetBlendState(&blend, blendFactor, &sampleMask);
}

PipelineGuard::~PipelineGuard() {
    c->IASetInputLayout(layout);
    c->IASetPrimitiveTopology(topology);
    c->IASetVertexBuffers(0, 1, &vertexBuffer, &stride, &offset);
    c->IASetIndexBuffer(indexBuffer, indexFormat, indexOffset);
    c->VSSetShader(vs, nullptr, 0);
    c->VSSetShaderResources(0, 1, &vsView);
    c->VSSetConstantBuffers(0, 1, &vsParams);
    c->HSSetShader(hs, nullptr, 0);
    c->DSSetShader(ds, nullptr, 0);
    c->GSSetShader(gs, nullptr, 0);
    c->PSSetShader(ps, nullptr, 0);
    c->PSSetShaderResources(0, 1, &psView);
    c->PSSetConstantBuffers(0, 1, &psParams);
    c->RSSetState(raster);
    c->RSSetViewports(viewportCount, viewports);
    c->RSSetScissorRects(scissorCount, scissors);
    // Render targets below their highest bound slot, unordered access views from there (the engine binds none).
    UINT used = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    while (used && !targets[used - 1]) --used;
    const UINT keep[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
    if (used == D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) c->OMSetRenderTargets(used, targets, depth);
    else c->OMSetRenderTargetsAndUnorderedAccessViews(used, targets, depth, used, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT - used, uavs + used, keep);
    c->OMSetDepthStencilState(depthState, stencilRef);
    c->OMSetBlendState(blend, blendFactor, sampleMask);
    for (IUnknown* held : std::initializer_list<IUnknown*>{layout, vertexBuffer, indexBuffer, vs, vsView, vsParams, hs, ds, gs, ps, psView, psParams, raster, depth, depthState, blend})
        if (held) held->Release();
    for (auto* view : targets)
        if (view) view->Release();
    for (auto* view : uavs)
        if (view) view->Release();
}

ComputeGuard::ComputeGuard(ID3D11DeviceContext* context) : c(context) {
    c->CSGetShader(&shader, nullptr, nullptr);
    c->CSGetShaderResources(0, 1, &view);
    c->CSGetUnorderedAccessViews(0, 1, &target);
    c->CSGetConstantBuffers(0, 1, &params);
}

ComputeGuard::~ComputeGuard() {
    const UINT keep = ~0u;
    c->CSSetShader(shader, nullptr, 0);
    c->CSSetShaderResources(0, 1, &view);
    c->CSSetUnorderedAccessViews(0, 1, &target, &keep);
    c->CSSetConstantBuffers(0, 1, &params);
    if (shader) shader->Release();
    if (view) view->Release();
    if (target) target->Release();
    if (params) params->Release();
}

OutputGuard::OutputGuard(ID3D11DeviceContext* context) : c(context) {
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, &depth);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}

OutputGuard::~OutputGuard() {
    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, depth);
    for (auto* view : targets)
        if (view) view->Release();
    if (depth) depth->Release();
}

// ---- reduce -----------------------------------------------------------------------------------------------------------------------------

bool ReducePass::Init(ID3D11Device* device, ID3D11DeviceContext* context, std::uint32_t width, std::uint32_t height, std::string& error) {
    ready_ = false;
    device_ = device;
    context_ = context;
    width_ = width;
    height_ = height;
    if (!MakeShader(reduce::kShader, sizeof(reduce::kShader) - 1, "FObjCullReduce", "main", "cs_5_0", error,
                    [&](ID3DBlob* code) { return device_->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader_); }))
        return false;
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(reduce::Params);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &params_), "CreateBuffer (reduce parameters)", error)) return false;
    D3D11_TEXTURE2D_DESC texture{};
    texture.Width = width;
    texture.Height = height;
    texture.MipLevels = 1;
    texture.ArraySize = 1;
    texture.Format = DXGI_FORMAT_R32_FLOAT;
    texture.SampleDesc.Count = 1;
    texture.Usage = D3D11_USAGE_DEFAULT;
    texture.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (Failed(device_->CreateTexture2D(&texture, nullptr, &grid_), "CreateTexture2D (grid)", error)) return false;
    if (Failed(device_->CreateUnorderedAccessView(grid_, nullptr, &gridView_), "CreateUnorderedAccessView (grid)", error)) return false;
    texture.Usage = D3D11_USAGE_STAGING;
    texture.BindFlags = 0;
    texture.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& staging : staging_)
        if (Failed(device_->CreateTexture2D(&texture, nullptr, &staging), "CreateTexture2D (grid readback)", error)) return false;
    // Last: Ready() asks for this one. A failure above leaves the pass not ready, whatever it had made by then.
    ready_ = true;
    return true;
}

void ReducePass::Run(ID3D11ShaderResourceView* depth, const reduce::Params& params, std::uint32_t slot) {
    context_->UpdateSubresource(params_, 0, nullptr, &params, 0, 0);
    {
        OutputGuard output(context_);
        ComputeGuard compute(context_);
        const UINT keep = ~0u;
        context_->CSSetShader(shader_, nullptr, 0);
        context_->CSSetShaderResources(0, 1, &depth);
        context_->CSSetUnorderedAccessViews(0, 1, &gridView_, &keep);
        context_->CSSetConstantBuffers(0, 1, &params_);
        context_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
        // The depth view must not stay bound when the output guard puts the depth target back.
        ID3D11ShaderResourceView* const none = nullptr;
        context_->CSSetShaderResources(0, 1, &none);
    }
    context_->CopyResource(staging_[slot % kReadbackSlots], grid_);
}

ReadResult ReducePass::TryRead(std::uint32_t slot, std::vector<float>& out) {
    auto* staging = staging_[slot % kReadbackSlots];
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return ReadResult::NotYet;
    if (FAILED(hr)) return ReadResult::Failed;
    out.resize(std::size_t(width_) * height_);
    for (std::uint32_t y = 0; y < height_; ++y)
        std::memcpy(out.data() + std::size_t(y) * width_, static_cast<const std::uint8_t*>(mapped.pData) + std::size_t(y) * mapped.RowPitch, width_ * sizeof(float));
    context_->Unmap(staging, 0);
    return ReadResult::Ready;
}

// ---- boxes ------------------------------------------------------------------------------------------------------------------------------

bool BoxPass::Init(ID3D11Device* device, ID3D11DeviceContext* context, std::string& error) {
    device_ = device;
    context_ = context;
    const auto vertex = [&](const char* source, std::size_t size, const char* entry, ID3D11VertexShader** out) {
        return MakeShader(source, size, "FObjCullBoxes", entry, "vs_5_0", error,
                          [&](ID3DBlob* code) { return device_->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out); });
    };
    const auto pixel = [&](const char* source, std::size_t size, const char* entry, ID3D11PixelShader** out) {
        return MakeShader(source, size, "FObjCullBoxes", entry, "ps_5_0", error,
                          [&](ID3DBlob* code) { return device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out); });
    };
    const auto computeShader = [&](const char* entry, ID3D11ComputeShader** out) {
        return MakeShader(boxes::kErodeShader, sizeof(boxes::kErodeShader) - 1, "FObjCullErode", entry, "cs_5_0", error,
                          [&](ID3DBlob* code) { return device_->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out); });
    };
    ID3D11VertexShader* boxVertex{};
    if (!vertex(boxes::kFillShader, sizeof(boxes::kFillShader) - 1, "vs", &fillVertex_)) return false;
    if (!pixel(boxes::kFillShader, sizeof(boxes::kFillShader) - 1, "ps", &fillPixel_)) return false;
    if (!pixel(boxes::kBoxShader, sizeof(boxes::kBoxShader) - 1, "ps", &boxPixel_)) return false;
    if (!computeShader("edges", &erodeEdges_) || !computeShader("down", &erodeDown_) || !computeShader("expose", &erodeExpose_)) return false;
    if (!pixel(boxes::kErodeShader, sizeof(boxes::kErodeShader) - 1, "apply", &erodeApply_)) return false;
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(reduce::Params);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &fillParams_), "CreateBuffer (fill parameters)", error)) return false;
    buffer.ByteWidth = sizeof(boxes::BoxParams);
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &boxParams_), "CreateBuffer (box parameters)", error)) return false;
    buffer.ByteWidth = sizeof(boxes::ErodeParams);
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &erodeParams_), "CreateBuffer (erosion parameters)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = sizeof(boxes::Box) * boxes::kMaxBoxes;
    buffer.Usage = D3D11_USAGE_DYNAMIC;
    buffer.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    buffer.StructureByteStride = sizeof(boxes::Box);
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &boxBuffer_), "CreateBuffer (boxes)", error)) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_UNKNOWN;
    view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    view.Buffer.FirstElement = 0;
    view.Buffer.NumElements = boxes::kMaxBoxes;
    if (Failed(device_->CreateShaderResourceView(boxBuffer_, &view, &boxView_), "CreateShaderResourceView (boxes)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = 4 * boxes::kMaxBoxes;
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &results_), "CreateBuffer (results)", error)) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC access{};
    access.Format = DXGI_FORMAT_R32_TYPELESS;
    access.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    access.Buffer.NumElements = boxes::kMaxBoxes;
    access.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (Failed(device_->CreateUnorderedAccessView(results_, &access, &resultsView_), "CreateUnorderedAccessView (results)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = 4 * boxes::kMaxBoxes;
    buffer.Usage = D3D11_USAGE_STAGING;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& staging : staging_)
        if (Failed(device_->CreateBuffer(&buffer, nullptr, &staging), "CreateBuffer (box readback)", error)) return false;
    D3D11_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable = TRUE;
    depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (Failed(device_->CreateDepthStencilState(&depth, &fillState_), "CreateDepthStencilState (fill)", error)) return false;
    depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    if (Failed(device_->CreateDepthStencilState(&depth, &boxState_), "CreateDepthStencilState (boxes)", error)) return false;
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    if (Failed(device_->CreateRasterizerState(&raster, &raster_), "CreateRasterizerState (boxes)", error)) return false;
    // Last: Ready() asks for this one.
    if (!vertex(boxes::kBoxShader, sizeof(boxes::kBoxShader) - 1, "vs", &boxVertex)) return false;
    boxVertex_ = boxVertex;
    return true;
}

void BoxPass::DropTarget() {
    Drop(depthRead_);
    Drop(depthView_);
    Drop(depth_);
    Drop(exposedRead_);
    Drop(exposedWrite_);
    Drop(exposed_);
    Drop(cliffChain_);
    for (auto*& view : cliffRead_) Drop(view);
    for (auto*& view : cliffWrite_) Drop(view);
    cliffRead_.clear();
    cliffWrite_.clear();
    Drop(cliffs_);
    Drop(farStaging_);
    Drop(exposedStaging_);
    samplePending_ = false;
    targetWidth_ = targetHeight_ = 0;
}

bool BoxPass::MakeSampleBuffers() {
    if (!plainStaging_) {
        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = 4 * boxes::kMaxBoxes;
        buffer.Usage = D3D11_USAGE_STAGING;
        buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateBuffer(&buffer, nullptr, &plainStaging_))) {
            plainStaging_ = nullptr;
            return false;
        }
    }
    const auto staging = [&](ID3D11Texture2D* source, ID3D11Texture2D*& out) {
        if (out) return true;
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        if (SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &out))) return true;
        out = nullptr;
        return false;
    };
    return staging(depth_, farStaging_) && staging(exposed_, exposedStaging_);
}

bool BoxPass::Target(std::uint32_t width, std::uint32_t height) {
    if (depth_ && targetWidth_ == width && targetHeight_ == height) return true;
    DropTarget();
    const std::uint32_t levels = boxes::Levels(width, height);
    D3D11_TEXTURE2D_DESC texture{};
    texture.Width = width;
    texture.Height = height;
    texture.MipLevels = 1;
    texture.ArraySize = 1;
    texture.Format = DXGI_FORMAT_R32_TYPELESS;
    texture.SampleDesc.Count = 1;
    texture.Usage = D3D11_USAGE_DEFAULT;
    texture.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    D3D11_DEPTH_STENCIL_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_D32_FLOAT;
    view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    D3D11_SHADER_RESOURCE_VIEW_DESC read{};
    read.Format = DXGI_FORMAT_R32_FLOAT;
    read.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    read.Texture2D.MostDetailedMip = 0;
    read.Texture2D.MipLevels = 1;
    bool ok = SUCCEEDED(device_->CreateTexture2D(&texture, nullptr, &depth_)) && SUCCEEDED(device_->CreateDepthStencilView(depth_, &view, &depthView_)) &&
              SUCCEEDED(device_->CreateShaderResourceView(depth_, &read, &depthRead_));
    texture.MipLevels = levels;
    texture.Format = DXGI_FORMAT_R32_FLOAT;
    texture.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ok = ok && SUCCEEDED(device_->CreateTexture2D(&texture, nullptr, &cliffs_));
    read.Texture2D.MipLevels = levels;
    ok = ok && SUCCEEDED(device_->CreateShaderResourceView(cliffs_, &read, &cliffChain_));
    cliffRead_.assign(levels, nullptr);
    cliffWrite_.assign(levels, nullptr);
    D3D11_UNORDERED_ACCESS_VIEW_DESC write{};
    write.Format = DXGI_FORMAT_R32_FLOAT;
    write.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    read.Texture2D.MipLevels = 1;
    for (std::uint32_t level = 0; ok && level < levels; ++level) {
        read.Texture2D.MostDetailedMip = level;
        write.Texture2D.MipSlice = level;
        ok = SUCCEEDED(device_->CreateShaderResourceView(cliffs_, &read, &cliffRead_[level])) && SUCCEEDED(device_->CreateUnorderedAccessView(cliffs_, &write, &cliffWrite_[level]));
    }
    texture.Width = std::max(1u, width / 2);
    texture.Height = std::max(1u, height / 2);
    texture.MipLevels = 1;
    read.Texture2D.MostDetailedMip = 0;
    write.Texture2D.MipSlice = 0;
    ok = ok && SUCCEEDED(device_->CreateTexture2D(&texture, nullptr, &exposed_)) && SUCCEEDED(device_->CreateShaderResourceView(exposed_, &read, &exposedRead_)) &&
         SUCCEEDED(device_->CreateUnorderedAccessView(exposed_, &write, &exposedWrite_));
    if (!ok) {
        DropTarget();
        return false;
    }
    targetWidth_ = width;
    targetHeight_ = height;
    return true;
}

boxes::Box* BoxPass::BeginUpload() {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(boxBuffer_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return nullptr;
    return static_cast<boxes::Box*>(mapped.pData);
}

void BoxPass::EndUpload() { context_->Unmap(boxBuffer_, 0); }

void BoxPass::ErodeCliffs(const boxes::ErodeParams& erode) {
    ComputeGuard guard(context_);
    const UINT keep = ~0u;
    ID3D11ShaderResourceView* const noView = nullptr;
    ID3D11UnorderedAccessView* const noTarget = nullptr;
    const auto pass = [&](ID3D11ComputeShader* shader, ID3D11ShaderResourceView* input, ID3D11UnorderedAccessView* output, std::uint32_t width, std::uint32_t height) {
        context_->CSSetShader(shader, nullptr, 0);
        context_->CSSetShaderResources(0, 1, &input);
        context_->CSSetUnorderedAccessViews(0, 1, &output, &keep);
        context_->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        context_->CSSetUnorderedAccessViews(0, 1, &noTarget, &keep);
        context_->CSSetShaderResources(0, 1, &noView);
    };
    context_->CSSetConstantBuffers(0, 1, &erodeParams_);
    const std::uint32_t width = erode.sizes[0], height = erode.sizes[1], levels = erode.sizes[2];
    pass(erodeEdges_, depthRead_, cliffWrite_[0], width, height);
    for (std::uint32_t level = 1; level < levels; ++level) pass(erodeDown_, cliffRead_[level - 1], cliffWrite_[level], std::max(1u, width >> level), std::max(1u, height >> level));
    pass(erodeExpose_, cliffChain_, exposedWrite_, std::max(1u, width / 2), std::max(1u, height / 2));
}

bool BoxPass::Draw(ID3D11ShaderResourceView* depth, const reduce::Params& fill, const boxes::ErodeParams& erode, const Mat4& toClip, std::uint32_t count, std::uint32_t slot, bool sample) {
    const bool eroding = erode.reach[1] > 0.f;
    if (eroding && erode.sizes[2] < 2) return false;
    const bool sampling = sample && !samplePending_ && MakeSampleBuffers();
    boxes::BoxParams params{};
    std::memcpy(params.toClip, toClip.m, sizeof(params.toClip));
    params.count[0] = count;
    context_->UpdateSubresource(fillParams_, 0, nullptr, &fill, 0, 0);
    context_->UpdateSubresource(boxParams_, 0, nullptr, &params, 0, 0);
    if (eroding) context_->UpdateSubresource(erodeParams_, 0, nullptr, &erode, 0, 0);
    {
        PipelineGuard guard(context_);
        const D3D11_VIEWPORT viewport{0.f, 0.f, float(targetWidth_), float(targetHeight_), 0.f, 1.f};
        ID3D11ShaderResourceView* const noView = nullptr;
        ID3D11UnorderedAccessView* const noAccess = nullptr;
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->HSSetShader(nullptr, nullptr, 0);
        context_->DSSetShader(nullptr, nullptr, 0);
        context_->GSSetShader(nullptr, nullptr, 0);
        context_->RSSetState(raster_);
        context_->RSSetViewports(1, &viewport);
        context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        // The depth target from the main depth.
        context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, depthView_, 0, 0, nullptr, nullptr);
        context_->OMSetDepthStencilState(fillState_, 0);
        context_->VSSetShader(fillVertex_, nullptr, 0);
        context_->PSSetShader(fillPixel_, nullptr, 0);
        context_->PSSetShaderResources(0, 1, &depth);
        context_->PSSetConstantBuffers(0, 1, &fillParams_);
        context_->Draw(3, 0);
        context_->PSSetShaderResources(0, 1, &noView);
        const UINT zeros[4]{};
        const D3D11_BOX range{0, 0, 0, count * 4u, 1, 1};
        const auto drawBoxes = [&] {
            context_->ClearUnorderedAccessViewUint(resultsView_, zeros);
            context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, depthView_, 0, 1, &resultsView_, nullptr);
            context_->OMSetDepthStencilState(boxState_, 0);
            context_->VSSetShader(boxVertex_, nullptr, 0);
            context_->VSSetShaderResources(0, 1, &boxView_);
            context_->VSSetConstantBuffers(0, 1, &boxParams_);
            context_->PSSetShader(boxPixel_, nullptr, 0);
            context_->DrawInstanced(36, count, 0, 0);
            context_->VSSetShaderResources(0, 1, &noView);
            context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &noAccess, nullptr);
        };
        if (sampling) {
            // What the boxes and the target look like before erosion, then back to what the steps below expect.
            context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 0, nullptr, nullptr);
            context_->CopyResource(farStaging_, depth_);
            drawBoxes();
            context_->CopySubresourceRegion(plainStaging_, 0, 0, 0, 0, results_, 0, &range);
            context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, depthView_, 0, 0, nullptr, nullptr);
            context_->OMSetDepthStencilState(fillState_, 0);
            context_->VSSetShader(fillVertex_, nullptr, 0);
            samplePending_ = true;
            sampleEroded_ = eroding;
        }
        if (eroding) {
            // Its cliffs on the compute pipeline (the target unbound to be read), then the exposed texels written far.
            context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 0, nullptr, nullptr);
            ErodeCliffs(erode);
            if (sampling) context_->CopyResource(exposedStaging_, exposed_);
            context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, depthView_, 0, 0, nullptr, nullptr);
            context_->PSSetShader(erodeApply_, nullptr, 0);
            context_->PSSetShaderResources(0, 1, &exposedRead_);
            context_->Draw(3, 0);
            context_->PSSetShaderResources(0, 1, &noView);
        }
        // The boxes against it.
        drawBoxes();
        context_->CopySubresourceRegion(staging_[slot % kReadbackSlots], 0, 0, 0, 0, results_, 0, &range);
    }
    return true;
}

ReadResult BoxPass::TryReadSample(std::uint32_t count, Sample& out) {
    if (!samplePending_) return ReadResult::NotYet;
    const auto map = [&](ID3D11Resource* resource, D3D11_MAPPED_SUBRESOURCE& mapped) { return context_->Map(resource, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped); };
    D3D11_MAPPED_SUBRESOURCE plain{}, target{}, exposed{};
    const HRESULT plainResult = map(plainStaging_, plain);
    if (FAILED(plainResult)) {
        if (plainResult != DXGI_ERROR_WAS_STILL_DRAWING) samplePending_ = false;
        return plainResult == DXGI_ERROR_WAS_STILL_DRAWING ? ReadResult::NotYet : ReadResult::Failed;
    }
    const HRESULT targetResult = map(farStaging_, target);
    const HRESULT exposedResult = sampleEroded_ && SUCCEEDED(targetResult) ? map(exposedStaging_, exposed) : S_OK;
    ReadResult result = ReadResult::Ready;
    if (targetResult == DXGI_ERROR_WAS_STILL_DRAWING || exposedResult == DXGI_ERROR_WAS_STILL_DRAWING) result = ReadResult::NotYet;
    else if (FAILED(targetResult) || FAILED(exposedResult)) result = ReadResult::Failed;
    if (result == ReadResult::Ready) {
        const auto* flags = static_cast<const std::uint32_t*>(plain.pData);
        out = Sample{};
        for (std::uint32_t i = 0; i < count; ++i) out.plainVisible += flags[i] != 0;
        // A texel of a target is a float, the far ones exactly 1; a texel of the exposed texture is 1 or 0.
        const auto share = [](const D3D11_MAPPED_SUBRESOURCE& mapped, std::uint32_t width, std::uint32_t height, auto&& counts) {
            std::uint64_t hits = 0;
            for (std::uint32_t y = 0; y < height; ++y) {
                const auto* row = reinterpret_cast<const float*>(static_cast<const std::byte*>(mapped.pData) + std::size_t(y) * mapped.RowPitch);
                for (std::uint32_t x = 0; x < width; ++x) hits += counts(row[x]) ? 1u : 0u;
            }
            return width && height ? static_cast<float>(hits) / (static_cast<float>(width) * static_cast<float>(height)) : 0.f;
        };
        D3D11_TEXTURE2D_DESC desc{};
        farStaging_->GetDesc(&desc);
        out.farShare = share(target, desc.Width, desc.Height, [](float z) { return z >= 1.f; });
        if (sampleEroded_) {
            exposedStaging_->GetDesc(&desc);
            out.exposedShare = share(exposed, desc.Width, desc.Height, [](float e) { return e >= 0.5f; });
        }
    }
    context_->Unmap(plainStaging_, 0);
    if (SUCCEEDED(targetResult)) context_->Unmap(farStaging_, 0);
    if (sampleEroded_ && SUCCEEDED(targetResult) && SUCCEEDED(exposedResult)) context_->Unmap(exposedStaging_, 0);
    if (result != ReadResult::NotYet) samplePending_ = false;
    return result;
}

ReadResult BoxPass::TryRead(std::uint32_t slot, const std::uint32_t*& visible) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(staging_[slot % kReadbackSlots], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return ReadResult::NotYet;
    if (FAILED(hr)) return ReadResult::Failed;
    visible = static_cast<const std::uint32_t*>(mapped.pData);
    return ReadResult::Ready;
}

void BoxPass::EndRead(std::uint32_t slot) { context_->Unmap(staging_[slot % kReadbackSlots], 0); }

// ---- audit ------------------------------------------------------------------------------------------------------------------------------

bool AuditPass::Init(ID3D11Device* device, ID3D11DeviceContext* context, std::string& error) {
    device_ = device;
    context_ = context;
    ID3D11VertexShader* vertex{};
    if (!MakeShader(audit::kShader, sizeof(audit::kShader) - 1, "FObjCullAudit", "ps", "ps_5_0", error,
                    [&](ID3DBlob* code) { return device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &pixel_); }))
        return false;
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(audit::Params);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &params_), "CreateBuffer (audit parameters)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = 16 * audit::kMaxSpheres;
    buffer.Usage = D3D11_USAGE_DYNAMIC;
    buffer.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    buffer.StructureByteStride = 16;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &spheres_), "CreateBuffer (audit spheres)", error)) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_UNKNOWN;
    view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    view.Buffer.NumElements = audit::kMaxSpheres;
    if (Failed(device_->CreateShaderResourceView(spheres_, &view, &sphereView_), "CreateShaderResourceView (audit spheres)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = 4 * audit::kMaxSpheres;
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &counts_), "CreateBuffer (audit counts)", error)) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC access{};
    access.Format = DXGI_FORMAT_R32_TYPELESS;
    access.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    access.Buffer.NumElements = audit::kMaxSpheres;
    access.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (Failed(device_->CreateUnorderedAccessView(counts_, &access, &countView_), "CreateUnorderedAccessView (audit counts)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = 4 * audit::kMaxSpheres;
    buffer.Usage = D3D11_USAGE_STAGING;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& staging : staging_)
        if (Failed(device_->CreateBuffer(&buffer, nullptr, &staging), "CreateBuffer (audit readback)", error)) return false;
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    if (Failed(device_->CreateRasterizerState(&raster, &raster_), "CreateRasterizerState (audit)", error)) return false;
    // Last: Ready() asks for this one.
    if (!MakeShader(audit::kShader, sizeof(audit::kShader) - 1, "FObjCullAudit", "vs", "vs_5_0", error,
                    [&](ID3DBlob* code) { return device_->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vertex); }))
        return false;
    vertex_ = vertex;
    return true;
}

float* AuditPass::BeginSpheres() {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(spheres_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return nullptr;
    return static_cast<float*>(mapped.pData);
}

void AuditPass::EndSpheres() { context_->Unmap(spheres_, 0); }

void AuditPass::Draw(ID3D11ShaderResourceView* depth, const audit::Params& params, std::uint32_t width, std::uint32_t height, std::uint32_t count, std::uint32_t slot) {
    context_->UpdateSubresource(params_, 0, nullptr, &params, 0, 0);
    {
        PipelineGuard guard(context_);
        const D3D11_VIEWPORT viewport{0.f, 0.f, float(width), float(height), 0.f, 1.f};
        ID3D11ShaderResourceView* const noView = nullptr;
        ID3D11UnorderedAccessView* const noAccess = nullptr;
        const UINT zeros[4]{};
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->HSSetShader(nullptr, nullptr, 0);
        context_->DSSetShader(nullptr, nullptr, 0);
        context_->GSSetShader(nullptr, nullptr, 0);
        context_->RSSetState(raster_);
        context_->RSSetViewports(1, &viewport);
        context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        context_->OMSetDepthStencilState(nullptr, 0);
        context_->ClearUnorderedAccessViewUint(countView_, zeros);
        // No render target and no depth target: the pixel shader only counts.
        context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &countView_, nullptr);
        context_->VSSetShader(vertex_, nullptr, 0);
        context_->VSSetShaderResources(0, 1, &sphereView_);
        context_->VSSetConstantBuffers(0, 1, &params_);
        context_->PSSetShader(pixel_, nullptr, 0);
        context_->PSSetShaderResources(0, 1, &depth);
        context_->PSSetConstantBuffers(0, 1, &params_);
        context_->DrawInstanced(36, count, 0, 0);
        context_->VSSetShaderResources(0, 1, &noView);
        context_->PSSetShaderResources(0, 1, &noView);
        context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &noAccess, nullptr);
    }
    const D3D11_BOX range{0, 0, 0, count * 4u, 1, 1};
    context_->CopySubresourceRegion(staging_[slot % kReadbackSlots], 0, 0, 0, 0, counts_, 0, &range);
}

ReadResult AuditPass::TryRead(std::uint32_t slot, const std::uint32_t*& counts) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(staging_[slot % kReadbackSlots], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return ReadResult::NotYet;
    if (FAILED(hr)) return ReadResult::Failed;
    counts = static_cast<const std::uint32_t*>(mapped.pData);
    return ReadResult::Ready;
}

void AuditPass::EndRead(std::uint32_t slot) { context_->Unmap(staging_[slot % kReadbackSlots], 0); }

// ---- the exact check --------------------------------------------------------------------------------------------------------------------

bool ExactPass::Init(ID3D11Device* device, ID3D11DeviceContext* context, std::string& error) {
    device_ = device;
    context_ = context;
    const auto pixel = [&](const char* entry, ID3D11PixelShader** out) {
        return MakeShader(audit::kExactShader, sizeof(audit::kExactShader) - 1, "FObjCullExact", entry, "ps_5_0", error,
                          [&](ID3DBlob* code) { return device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out); });
    };
    const auto vertex = [&](const char* entry, ID3D11VertexShader** out) {
        return MakeShader(audit::kExactShader, sizeof(audit::kExactShader) - 1, "FObjCullExact", entry, "vs_5_0", error,
                          [&](ID3DBlob* code) { return device_->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out); });
    };
    if (!pixel("psMark", &markPixel_) || !pixel("ps", &spherePixel_) || !vertex("vsAll", &allVertex_)) return false;
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(audit::Params);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &params_), "CreateBuffer (exact parameters)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = 16 * audit::kMaxSpheres;
    buffer.Usage = D3D11_USAGE_DYNAMIC;
    buffer.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    buffer.StructureByteStride = 16;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &spheres_), "CreateBuffer (exact spheres)", error)) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_UNKNOWN;
    view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    view.Buffer.NumElements = audit::kMaxSpheres;
    if (Failed(device_->CreateShaderResourceView(spheres_, &view, &sphereView_), "CreateShaderResourceView (exact spheres)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = 4 * audit::kExactCounts;
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (Failed(device_->CreateBuffer(&buffer, nullptr, &counts_), "CreateBuffer (exact counts)", error)) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC access{};
    access.Format = DXGI_FORMAT_R32_TYPELESS;
    access.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    access.Buffer.NumElements = audit::kExactCounts;
    access.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (Failed(device_->CreateUnorderedAccessView(counts_, &access, &countView_), "CreateUnorderedAccessView (exact counts)", error)) return false;
    buffer = D3D11_BUFFER_DESC{};
    buffer.ByteWidth = 4 * audit::kExactCounts;
    buffer.Usage = D3D11_USAGE_STAGING;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& staging : staging_)
        if (Failed(device_->CreateBuffer(&buffer, nullptr, &staging), "CreateBuffer (exact readback)", error)) return false;
    // Far faces only: with the world's handedness a cube's outward faces wind counter-clockwise on screen, which D3D calls back, so its far faces are the ones kept. No depth clip:
    // a far face past the far plane still counts.
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_BACK;
    raster.DepthClipEnable = FALSE;
    if (Failed(device_->CreateRasterizerState(&raster, &raster_), "CreateRasterizerState (exact)", error)) return false;
    // Last: Ready() asks for this one.
    return vertex("vs", &sphereVertex_);
}

bool ExactPass::Holds(const D3D11_TEXTURE2D_DESC& desc) const noexcept {
    return kept_ && keptDesc_.Width == desc.Width && keptDesc_.Height == desc.Height && keptDesc_.Format == desc.Format && keptDesc_.MipLevels == desc.MipLevels;
}

bool ExactPass::Keep(ID3D11Texture2D* depth, const D3D11_TEXTURE2D_DESC& desc) {
    if (!Holds(desc)) {
        Drop(keptView_);
        Drop(kept_);
        Drop(changedView_);
        Drop(changed_);
        const auto format = DepthViewFormat(desc.Format);
        if (format == DXGI_FORMAT_UNKNOWN) return false;
        D3D11_TEXTURE2D_DESC copy = desc;
        copy.Usage = D3D11_USAGE_DEFAULT;
        copy.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
        copy.CPUAccessFlags = 0;
        copy.MiscFlags = 0;
        ID3D11Texture2D* kept{};
        if (FAILED(device_->CreateTexture2D(&copy, nullptr, &kept))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = format;
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MostDetailedMip = 0;
        view.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(kept, &view, &keptView_))) {
            keptView_ = nullptr;
            kept->Release();
            return false;
        }
        D3D11_TEXTURE2D_DESC marks{};
        marks.Width = desc.Width;
        marks.Height = desc.Height;
        marks.MipLevels = 1;
        marks.ArraySize = 1;
        marks.Format = DXGI_FORMAT_R32_UINT;
        marks.SampleDesc.Count = 1;
        marks.Usage = D3D11_USAGE_DEFAULT;
        marks.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device_->CreateTexture2D(&marks, nullptr, &changed_)) || FAILED(device_->CreateUnorderedAccessView(changed_, nullptr, &changedView_))) {
            Drop(changed_);
            changedView_ = nullptr;
            Drop(keptView_);
            kept->Release();
            return false;
        }
        kept_ = kept;
        keptDesc_ = desc;
    }
    // The main depth is still bound for output here; a copy may read it.
    context_->CopyResource(kept_, depth);
    return true;
}

float* ExactPass::BeginSpheres() {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(spheres_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return nullptr;
    return static_cast<float*>(mapped.pData);
}

void ExactPass::EndSpheres() { context_->Unmap(spheres_, 0); }

void ExactPass::Compare(ID3D11ShaderResourceView* now, const audit::Params& params, std::uint32_t width, std::uint32_t height, std::uint32_t count, std::uint32_t slot) {
    context_->UpdateSubresource(params_, 0, nullptr, &params, 0, 0);
    {
        PipelineGuard guard(context_);
        // The guard keeps slot 0 of each stage; this pass also uses the pixel stage's slot 1.
        ID3D11ShaderResourceView* slotOne{};
        context_->PSGetShaderResources(1, 1, &slotOne);
        const D3D11_VIEWPORT viewport{0.f, 0.f, float(width), float(height), 0.f, 1.f};
        ID3D11ShaderResourceView* const noView = nullptr;
        ID3D11UnorderedAccessView* const noAccess[2]{};
        const UINT zeros[4]{};
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->HSSetShader(nullptr, nullptr, 0);
        context_->DSSetShader(nullptr, nullptr, 0);
        context_->GSSetShader(nullptr, nullptr, 0);
        context_->RSSetState(raster_);
        context_->RSSetViewports(1, &viewport);
        context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        context_->OMSetDepthStencilState(nullptr, 0);
        context_->ClearUnorderedAccessViewUint(countView_, zeros);
        context_->ClearUnorderedAccessViewUint(changedView_, zeros);
        // No render target and no depth target: the pixel shaders only count.
        ID3D11UnorderedAccessView* const access[2]{countView_, changedView_};
        context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 2, access, nullptr);
        ID3D11ShaderResourceView* const views[2]{now, keptView_};
        context_->PSSetShaderResources(0, 2, views);
        context_->VSSetConstantBuffers(0, 1, &params_);
        context_->PSSetConstantBuffers(0, 1, &params_);
        context_->VSSetShader(allVertex_, nullptr, 0);
        context_->PSSetShader(markPixel_, nullptr, 0);
        context_->Draw(3, 0);
        context_->VSSetShaderResources(0, 1, &sphereView_);
        context_->VSSetShader(sphereVertex_, nullptr, 0);
        context_->PSSetShader(spherePixel_, nullptr, 0);
        context_->DrawInstanced(36, count, 0, 0);
        context_->VSSetShaderResources(0, 1, &noView);
        context_->PSSetShaderResources(0, 1, &noView);
        context_->PSSetShaderResources(1, 1, &slotOne);
        if (slotOne) slotOne->Release();
        context_->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 2, noAccess, nullptr);
    }
    context_->CopyResource(staging_[slot % kReadbackSlots], counts_);
}

ReadResult ExactPass::TryRead(std::uint32_t slot, const std::uint32_t*& counts) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(staging_[slot % kReadbackSlots], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return ReadResult::NotYet;
    if (FAILED(hr)) return ReadResult::Failed;
    counts = static_cast<const std::uint32_t*>(mapped.pData);
    return ReadResult::Ready;
}

void ExactPass::EndRead(std::uint32_t slot) { context_->Unmap(staging_[slot % kReadbackSlots], 0); }

// ---- mesh boxes -------------------------------------------------------------------------------------------------------------------------

namespace {
bool SameKey(const MeshBoxCache::Key& a, const MeshBoxCache::Key& b) noexcept {
    return a.shape == b.shape && a.vertexBuffer == b.vertexBuffer && a.desc == b.desc && a.bytes == b.bytes && std::equal(a.bound, a.bound + 4, b.bound);
}
constexpr std::size_t kShardLimit = 8192;  // freed meshes' entries go when a shard fills; the live ones come back
}  // namespace

MeshBoxCache::Source MeshBoxCache::Look(const Key& key, float lo[3], float hi[3]) {
    auto& shard = ShardOf(key.shape);
    std::scoped_lock guard(shard.mutex);
    const auto it = shard.values.find(key.shape);
    if (it != shard.values.end() && SameKey(it->second.key, key)) {
        const auto& value = it->second;
        if (value.pending) return Source::Waiting;
        if (!value.ok) return Source::Invalid;
        std::memcpy(lo, value.lo, sizeof(value.lo));
        std::memcpy(hi, value.hi, sizeof(value.hi));
        return Source::Have;
    }
    if (shard.values.size() >= kShardLimit) shard.values.clear();
    Value value;
    value.key = key;
    value.pending = true;
    shard.values[key.shape] = value;
    return Source::Request;
}

void MeshBoxCache::Store(const Key& key, bool ok, const float lo[3], const float hi[3]) {
    auto& shard = ShardOf(key.shape);
    std::scoped_lock guard(shard.mutex);
    if (shard.values.size() >= kShardLimit) shard.values.clear();
    Value value;
    value.key = key;
    value.ok = ok;
    if (ok) {
        std::memcpy(value.lo, lo, sizeof(value.lo));
        std::memcpy(value.hi, hi, sizeof(value.hi));
    }
    shard.values[key.shape] = value;
}

void MeshBoxCache::Forget(const Key& key) {
    auto& shard = ShardOf(key.shape);
    std::scoped_lock guard(shard.mutex);
    const auto it = shard.values.find(key.shape);
    if (it != shard.values.end() && it->second.pending) shard.values.erase(it);
}

// ---- vertex reads -----------------------------------------------------------------------------------------------------------------------

bool VertexReads::Init(ID3D11Device* device, ID3D11DeviceContext* context) {
    device_ = device;
    context_ = context;
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = kStagingBytes;
    buffer.Usage = D3D11_USAGE_STAGING;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ok_ = true;
    for (auto& slot : slots_)
        if (FAILED(device_->CreateBuffer(&buffer, nullptr, &slot.staging))) ok_ = false;
    return ok_;
}

bool VertexReads::Queue(const Request& request) {
    request.buffer->AddRef();  // alive here (the geometry is being drawn); released once the copy is queued
    std::scoped_lock guard(mutex_);
    if (requests_.size() >= kMaxRequests) {
        request.buffer->Release();
        return false;
    }
    requests_.push_back(request);
    return true;
}

void VertexReads::Step(bool on, MeshBoxCache& cache) {
    for (auto& slot : slots_) {
        if (!slot.pending) continue;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = context_->Map(slot.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
        for (const auto& [read, at] : slot.reads) {
            const auto& key = read.key;
            const std::uint32_t stride = boxes::Stride(key.desc);
            const std::uint32_t vertices = stride ? key.bytes / stride : 0;
            float lo[3]{}, hi[3]{};
            const bool ok = SUCCEEDED(hr) && vertices && boxes::BoxFromVertices(static_cast<const std::uint8_t*>(mapped.pData) + at, vertices, key.desc, key.bound, key.bound[3], lo, hi) &&
                            boxes::BoxPlausible(lo, hi, key.bound[3]);
            cache.Store(key, ok, lo, hi);
            (ok ? made_ : invalid_).fetch_add(1, std::memory_order_relaxed);
        }
        if (SUCCEEDED(hr)) context_->Unmap(slot.staging, 0);
        slot.reads.clear();
        slot.pending = false;
    }
    std::vector<Request> taken;
    {
        std::scoped_lock guard(mutex_);
        if (!on || !ok_) {
            taken.swap(requests_);
        } else {
            const std::size_t n = std::min<std::size_t>(requests_.size(), kReadsPerFrame);
            taken.assign(requests_.begin(), requests_.begin() + static_cast<std::ptrdiff_t>(n));
            requests_.erase(requests_.begin(), requests_.begin() + static_cast<std::ptrdiff_t>(n));
        }
    }
    if (taken.empty()) return;
    Slot* free = nullptr;
    for (auto& slot : slots_)
        if (!slot.pending) {
            free = &slot;
            break;
        }
    std::uint32_t offset = 0;
    std::vector<Request> back;
    for (auto& read : taken) {
        D3D11_BUFFER_DESC desc{};
        read.buffer->GetDesc(&desc);
        const std::uint32_t end = read.offset + read.key.bytes;
        const bool fits = read.key.bytes && end >= read.offset && end <= desc.ByteWidth && read.key.bytes <= kStagingBytes;
        if (on && ok_ && free && fits && offset + read.key.bytes <= kStagingBytes) {
            const D3D11_BOX range{read.offset, 0, 0, end, 1, 1};
            context_->CopySubresourceRegion(free->staging, 0, offset, 0, 0, read.buffer, 0, &range);
            free->reads.emplace_back(read, offset);
            offset = (offset + read.key.bytes + 15) & ~15u;
        } else if (on && ok_ && fits) {
            back.push_back(read);  // no room this frame: keeps its reference and waits
            continue;
        } else if (on && ok_ && read.key.bytes && !fits) {
            // Larger than a staging buffer, or a range the buffer does not hold: this mesh gets no box.
            const float none[3]{};
            cache.Store(read.key, false, none, none);
            invalid_.fetch_add(1, std::memory_order_relaxed);
        } else {
            cache.Forget(read.key);  // dropped (box test off, no staging): its mesh is asked again when seen
        }
        read.buffer->Release();  // the runtime keeps a copy's source alive until the GPU has run it
    }
    if (free && !free->reads.empty()) free->pending = true;
    if (!back.empty()) {
        std::scoped_lock guard(mutex_);
        requests_.insert(requests_.begin(), back.begin(), back.end());
    }
}

// ---- GPU timer --------------------------------------------------------------------------------------------------------------------------

void GpuTimer::Harvest(ID3D11DeviceContext* context) {
    for (auto& span : spans_) {
        if (!span.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
        UINT64 begin = 0, end = 0;
        if (context->GetData(span.disjoint, &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (context->GetData(span.begin, &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (context->GetData(span.end, &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        span.pending = false;
        if (!disjoint.Disjoint && disjoint.Frequency && end >= begin) {
            doneMs_ += static_cast<double>(end - begin) * 1000.0 / static_cast<double>(disjoint.Frequency);
            ++doneSpans_;
        }
    }
}

void GpuTimer::Begin(ID3D11Device* device, ID3D11DeviceContext* context) {
    Harvest(context);
    current_ = nullptr;
    for (std::uint32_t k = 0; k < 6; ++k) {
        auto& span = spans_[(next_ + k) % 6];
        if (span.pending) continue;
        if (!span.disjoint) {
            D3D11_QUERY_DESC desc{};
            desc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
            if (FAILED(device->CreateQuery(&desc, &span.disjoint))) {
                span.disjoint = nullptr;
                return;
            }
            desc.Query = D3D11_QUERY_TIMESTAMP;
            if (FAILED(device->CreateQuery(&desc, &span.begin)) || FAILED(device->CreateQuery(&desc, &span.end))) {
                // All three or none: `disjoint` alone would pass for a whole span the next time, and End would be handed a null query.
                Drop(span.end);
                Drop(span.begin);
                Drop(span.disjoint);
                return;
            }
        }
        current_ = &span;
        next_ = (next_ + k + 1) % 6;
        context->Begin(span.disjoint);
        context->End(span.begin);
        return;
    }
}

void GpuTimer::End(ID3D11DeviceContext* context) {
    if (!current_) return;
    context->End(current_->end);
    context->End(current_->disjoint);
    current_->pending = true;
    current_ = nullptr;
}

void GpuTimer::Take(ID3D11DeviceContext* context, double& ms, std::uint32_t& spans) {
    Harvest(context);
    ms = doneMs_;
    spans = doneSpans_;
    doneMs_ = 0.0;
    doneSpans_ = 0;
}

}  // namespace fobj::cull
