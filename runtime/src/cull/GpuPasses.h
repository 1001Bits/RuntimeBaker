// Faster Objects FO4: the culler's D3D11 passes, on any device and context (so an offline test runs them on a software device). Everything
// here is called on the thread that owns the immediate context, except VertexReads::Queue. Each pass leaves the engine's pipeline bindings
// exactly as found. Nothing here knows the game.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "cull/BoxMath.h"
#include "cull/HiZ.h"
#include "cull/Shaders.h"

#include <d3d11.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fobj::cull {

inline constexpr std::uint32_t kReadbackSlots = 3;

// D3DCompile from d3dcompiler_47.dll, loaded on first use. False with a message when it fails.
bool CompileShader(const char* source, std::size_t size, const char* name, const char* entry, const char* target, ID3DBlob** code, std::string& error);

template <class T>
void Drop(T*& object) noexcept {
    if (object) {
        object->Release();
        object = nullptr;
    }
}

// Depth format helpers (the engine's depth texture may be another plugin's replacement: anything else is refused).
DXGI_FORMAT DepthViewFormat(DXGI_FORMAT textureFormat) noexcept;

// The graphics pipeline state a pass changes, put back as found.
class PipelineGuard {
public:
    explicit PipelineGuard(ID3D11DeviceContext* context);
    ~PipelineGuard();
    PipelineGuard(const PipelineGuard&) = delete;
    PipelineGuard& operator=(const PipelineGuard&) = delete;

private:
    ID3D11DeviceContext* c;
    ID3D11InputLayout* layout{};
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ID3D11Buffer* vertexBuffer{};
    UINT stride{0}, offset{0};
    ID3D11Buffer* indexBuffer{};
    DXGI_FORMAT indexFormat{};
    UINT indexOffset{0};
    ID3D11VertexShader* vs{};
    ID3D11ShaderResourceView* vsView{};
    ID3D11Buffer* vsParams{};
    ID3D11HullShader* hs{};
    ID3D11DomainShader* ds{};
    ID3D11GeometryShader* gs{};
    ID3D11PixelShader* ps{};
    ID3D11ShaderResourceView* psView{};
    ID3D11Buffer* psParams{};
    ID3D11RasterizerState* raster{};
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT viewportCount{D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE};
    D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT scissorCount{D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE};
    ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* depth{};
    ID3D11UnorderedAccessView* uavs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilState* depthState{};
    UINT stencilRef{0};
    ID3D11BlendState* blend{};
    float blendFactor[4]{};
    UINT sampleMask{0};
};

// The compute bindings a pass changes (slot 0 of each), put back as found.
class ComputeGuard {
public:
    explicit ComputeGuard(ID3D11DeviceContext* context);
    ~ComputeGuard();
    ComputeGuard(const ComputeGuard&) = delete;
    ComputeGuard& operator=(const ComputeGuard&) = delete;

private:
    ID3D11DeviceContext* c;
    ID3D11ComputeShader* shader{};
    ID3D11ShaderResourceView* view{};
    ID3D11UnorderedAccessView* target{};
    ID3D11Buffer* params{};
};

// Output-merger targets unbound for the length of a read of the depth, then put back as found: the main depth is still bound for output when
// the world pass returns, and reading it needs it unbound.
class OutputGuard {
public:
    explicit OutputGuard(ID3D11DeviceContext* context);
    ~OutputGuard();
    OutputGuard(const OutputGuard&) = delete;
    OutputGuard& operator=(const OutputGuard&) = delete;

private:
    ID3D11DeviceContext* c;
    ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* depth{};
};

enum class ReadResult : std::uint8_t { Ready, NotYet, Failed };

// Reduce: the depth to a small grid of farthest depths, copied to a readback ring.
class ReducePass {
public:
    bool Init(ID3D11Device* device, ID3D11DeviceContext* context, std::uint32_t width, std::uint32_t height, std::string& error);
    bool Ready() const noexcept { return ready_; }  // everything Init makes exists (its shader comes first, so the shader alone says nothing)
    void Run(ID3D11ShaderResourceView* depth, const reduce::Params& params, std::uint32_t slot);
    // Never waits. Ready: `out` holds the grid (width x height, row 0 at the top).
    ReadResult TryRead(std::uint32_t slot, std::vector<float>& out);
    std::uint32_t Width() const noexcept { return width_; }
    std::uint32_t Height() const noexcept { return height_; }

private:
    ID3D11Device* device_{};
    ID3D11DeviceContext* context_{};
    ID3D11ComputeShader* shader_{};
    ID3D11Buffer* params_{};
    ID3D11Texture2D* grid_{};
    ID3D11UnorderedAccessView* gridView_{};
    ID3D11Texture2D* staging_[kReadbackSlots]{};
    std::uint32_t width_{0}, height_{0};
    bool ready_{false};
};

// The box test: fill a depth target, erode it for the eye's motion, draw the boxes against it, copy the results to a readback ring.
class BoxPass {
public:
    bool Init(ID3D11Device* device, ID3D11DeviceContext* context, std::string& error);
    bool Ready() const noexcept { return boxVertex_ != nullptr; }
    // The depth target and what the erosion needs at that size, (re)created when the size changes.
    bool Target(std::uint32_t width, std::uint32_t height);
    std::uint32_t TargetWidth() const noexcept { return targetWidth_; }
    std::uint32_t TargetHeight() const noexcept { return targetHeight_; }
    boxes::Box* BeginUpload();  // kMaxBoxes slots; null when the buffer cannot be mapped
    void EndUpload();
    // erode: null, or a shift of 0, draws against the plain target. A target too small for a level 1 refuses (false). sample: also keep what says why a frame's boxes passed: the boxes
    // against the target before erosion, the target itself, and the texels erosion exposed. Ignored while an earlier sample has not been read.
    bool Draw(ID3D11ShaderResourceView* depth, const reduce::Params& fill, const boxes::ErodeParams& erode, const Mat4& toClip, std::uint32_t count, std::uint32_t slot, bool sample = false);
    // Never waits. Ready: visible points at `count` words, valid until EndRead.
    ReadResult TryRead(std::uint32_t slot, const std::uint32_t*& visible);
    void EndRead(std::uint32_t slot);
    // One sampled frame. plainVisible: of its `count` slots, those with a fragment passing before erosion. Shares of the target: far before erosion, and exposed by it.
    struct Sample {
        std::uint32_t plainVisible{0};
        float farShare{0.f}, exposedShare{0.f};
    };
    bool SamplePending() const noexcept { return samplePending_; }
    // Never waits. Ready: `out` holds the sample, and the next one can be taken.
    ReadResult TryReadSample(std::uint32_t count, Sample& out);

private:
    void DropTarget();
    void ErodeCliffs(const boxes::ErodeParams& erode);
    bool MakeSampleBuffers();
    ID3D11Buffer* plainStaging_{};
    ID3D11Texture2D* farStaging_{};
    ID3D11Texture2D* exposedStaging_{};
    bool samplePending_{false}, sampleEroded_{false};
    ID3D11Device* device_{};
    ID3D11DeviceContext* context_{};
    ID3D11VertexShader* fillVertex_{};
    ID3D11PixelShader* fillPixel_{};
    ID3D11VertexShader* boxVertex_{};
    ID3D11PixelShader* boxPixel_{};
    ID3D11Buffer* fillParams_{};
    ID3D11Buffer* boxParams_{};
    ID3D11Buffer* erodeParams_{};
    ID3D11Buffer* boxBuffer_{};
    ID3D11ShaderResourceView* boxView_{};
    ID3D11Buffer* results_{};
    ID3D11UnorderedAccessView* resultsView_{};
    ID3D11Buffer* staging_[kReadbackSlots]{};
    ID3D11DepthStencilState* fillState_{};
    ID3D11DepthStencilState* boxState_{};
    ID3D11RasterizerState* raster_{};
    ID3D11Texture2D* depth_{};
    ID3D11DepthStencilView* depthView_{};
    ID3D11ShaderResourceView* depthRead_{};
    ID3D11ComputeShader* erodeEdges_{};
    ID3D11ComputeShader* erodeDown_{};
    ID3D11ComputeShader* erodeExpose_{};
    ID3D11PixelShader* erodeApply_{};
    ID3D11Texture2D* cliffs_{};
    ID3D11ShaderResourceView* cliffChain_{};
    std::vector<ID3D11ShaderResourceView*> cliffRead_;
    std::vector<ID3D11UnorderedAccessView*> cliffWrite_;
    ID3D11Texture2D* exposed_{};
    ID3D11ShaderResourceView* exposedRead_{};
    ID3D11UnorderedAccessView* exposedWrite_{};
    std::uint32_t targetWidth_{0}, targetHeight_{0};
};

// The false-cull self-check (Shaders.h audit).
class AuditPass {
public:
    bool Init(ID3D11Device* device, ID3D11DeviceContext* context, std::string& error);
    bool Ready() const noexcept { return vertex_ != nullptr; }
    float* BeginSpheres();  // audit::kMaxSpheres x 4 floats; null when the buffer cannot be mapped
    void EndSpheres();
    void Draw(ID3D11ShaderResourceView* depth, const audit::Params& params, std::uint32_t width, std::uint32_t height, std::uint32_t count, std::uint32_t slot);
    ReadResult TryRead(std::uint32_t slot, const std::uint32_t*& counts);
    void EndRead(std::uint32_t slot);

private:
    ID3D11Device* device_{};
    ID3D11DeviceContext* context_{};
    ID3D11VertexShader* vertex_{};
    ID3D11PixelShader* pixel_{};
    ID3D11Buffer* params_{};
    ID3D11Buffer* spheres_{};
    ID3D11ShaderResourceView* sphereView_{};
    ID3D11Buffer* counts_{};
    ID3D11UnorderedAccessView* countView_{};
    ID3D11Buffer* staging_[kReadbackSlots]{};
    ID3D11RasterizerState* raster_{};
};

// The exact check (audit::kExactShader): keeps a copy of a frame's depth, then compares a later frame's against it. Never waits for the GPU.
class ExactPass {
public:
    bool Init(ID3D11Device* device, ID3D11DeviceContext* context, std::string& error);
    bool Ready() const noexcept { return sphereVertex_ != nullptr; }
    // Keeps a copy of this depth, sized to it. False when the copy cannot be made.
    bool Keep(ID3D11Texture2D* depth, const D3D11_TEXTURE2D_DESC& desc);
    bool Holds(const D3D11_TEXTURE2D_DESC& desc) const noexcept;  // the kept copy is of a depth of this shape
    float* BeginSpheres();  // audit::kMaxSpheres x 4 floats; null when the buffer cannot be mapped
    void EndSpheres();
    void Compare(ID3D11ShaderResourceView* now, const audit::Params& params, std::uint32_t width, std::uint32_t height, std::uint32_t count, std::uint32_t slot);
    // Ready: audit::kExactCounts values.
    ReadResult TryRead(std::uint32_t slot, const std::uint32_t*& counts);
    void EndRead(std::uint32_t slot);

private:
    ID3D11Device* device_{};
    ID3D11DeviceContext* context_{};
    ID3D11VertexShader* allVertex_{};
    ID3D11PixelShader* markPixel_{};
    ID3D11VertexShader* sphereVertex_{};
    ID3D11PixelShader* spherePixel_{};
    ID3D11Buffer* params_{};
    ID3D11Buffer* spheres_{};
    ID3D11ShaderResourceView* sphereView_{};
    ID3D11Buffer* counts_{};
    ID3D11UnorderedAccessView* countView_{};
    ID3D11Buffer* staging_[kReadbackSlots]{};
    ID3D11RasterizerState* raster_{};
    D3D11_TEXTURE2D_DESC keptDesc_{};
    ID3D11Texture2D* kept_{};
    ID3D11ShaderResourceView* keptView_{};
    ID3D11Texture2D* changed_{};
    ID3D11UnorderedAccessView* changedView_{};
};

// A mesh's box in its own space, cached by renderer data with what identifies its contents: renderer data freed and reallocated for another
// mesh differs in its vertex buffer, layout, size or the model bound the box was checked against (a hit on pointers alone could keep a box that
// does not fit the geometry now drawn). Lock per shard; culling threads ask, the render thread stores.
class MeshBoxCache {
public:
    struct Key {
        const void* shape{nullptr};
        const void* vertexBuffer{nullptr};
        std::uint64_t desc{0};
        std::uint32_t bytes{0};
        float bound[4]{};
    };
    enum class Source : std::uint8_t {
        Have,     // lo, hi filled
        Request,  // first time seen: the caller queues a read (a pending entry now stops the others)
        Waiting,  // its read is queued or in flight
        Invalid,  // its vertices do not fit its model bound
    };
    Source Look(const Key& key, float lo[3], float hi[3]);
    void Store(const Key& key, bool ok, const float lo[3], const float hi[3]);
    void Forget(const Key& key);

private:
    struct Value {
        Key key;
        float lo[3]{}, hi[3]{};
        bool ok{false}, pending{false};
    };
    struct Shard {
        std::mutex mutex;
        std::unordered_map<const void*, Value> values;
    };
    Shard& ShardOf(const void* shape) noexcept { return shards_[(reinterpret_cast<std::uintptr_t>(shape) >> 6) % shards_.size()]; }
    std::array<Shard, 64> shards_;
};

// Vertex buffers copied from the GPU once per mesh, a frame or two ahead of the box they give. Queue from any thread (a reference is taken);
// Step on the render thread once per frame.
class VertexReads {
public:
    struct Request {
        MeshBoxCache::Key key;
        ID3D11Buffer* buffer{nullptr};  // AddRef'd by Queue
        std::uint32_t offset{0};        // of the vertices in the buffer
    };
    static constexpr std::uint32_t kStagingBytes = 8u << 20, kReadsPerFrame = 64, kMaxRequests = 4096;
    bool Init(ID3D11Device* device, ID3D11DeviceContext* context);
    bool Queue(const Request& request);  // false: the queue is full (no reference kept)
    // Finished copies become boxes in `cache`; queued requests are copied into a free staging buffer, at most kReadsPerFrame and kStagingBytes.
    // on=false empties the queue, its meshes asked again when seen.
    void Step(bool on, MeshBoxCache& cache);
    std::uint64_t BoxesMade() const noexcept { return made_.load(std::memory_order_relaxed); }
    std::uint64_t BoxesInvalid() const noexcept { return invalid_.load(std::memory_order_relaxed); }

private:
    struct Slot {
        ID3D11Buffer* staging{nullptr};
        std::vector<std::pair<Request, std::uint32_t>> reads;  // with the offset in staging
        bool pending{false};
    };
    ID3D11Device* device_{};
    ID3D11DeviceContext* context_{};
    std::mutex mutex_;
    std::vector<Request> requests_;
    Slot slots_[kReadbackSlots];
    bool ok_{false};
    std::atomic<std::uint64_t> made_{0}, invalid_{0};
};

// GPU time of a span, from timestamp queries, without ever waiting. Frames whose queries have not come back are left out.
class GpuTimer {
public:
    void Begin(ID3D11Device* device, ID3D11DeviceContext* context);
    void End(ID3D11DeviceContext* context);
    // Sums what has come back since the last call.
    void Take(ID3D11DeviceContext* context, double& ms, std::uint32_t& spans);

private:
    struct Span {
        ID3D11Query* disjoint{}, *begin{}, *end{};
        bool pending{false}, open{false};
    };
    void Harvest(ID3D11DeviceContext* context);
    Span spans_[6];
    std::uint32_t next_{0};
    double doneMs_{0.0};
    std::uint32_t doneSpans_{0};
    Span* current_{nullptr};
};

}  // namespace fobj::cull
