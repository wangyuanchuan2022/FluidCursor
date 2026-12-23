#include "gpu_tiles.h"
#include "sdf_rasterizer.h"
#include "../build/gpu_tiles_cs.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace fc {

namespace {
constexpr UINT kTileBytes = 16 * 16 * 4;
static_assert(sizeof(TileWork) == 16);

struct Runtime {
    HMODULE dll = nullptr;
    ~Runtime() { if (dll) FreeLibrary(dll); }
};
} // namespace

struct GpuTiles::Device {
    Runtime runtime; // released after all COM objects
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11ComputeShader> shader;
    ComPtr<ID3D11Buffer> constants, jobs, output, readback;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    UINT capacity = 0;
    bool pending = false;

    bool Initialize() {
        runtime.dll = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!runtime.dll) return false;
        auto create = std::bit_cast<decltype(&D3D11CreateDevice)>(
            GetProcAddress(runtime.dll, "D3D11CreateDevice"));
        constexpr D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        if (!create || FAILED(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                                      D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return false;
        if (FAILED(dev->CreateComputeShader(kTileShader, sizeof(kTileShader), nullptr, &shader))) return false;
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(TileFrame);
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(dev->CreateBuffer(&cb, nullptr, &constants))) return false;
        ctx->CSSetShader(shader.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, constants.GetAddressOf());
        return true;
    }

    void DropBuffers() {
        ID3D11ShaderResourceView* noSrv = nullptr;
        ID3D11UnorderedAccessView* noUav = nullptr;
        ctx->CSSetShaderResources(0, 1, &noSrv);
        ctx->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        srv.Reset();
        uav.Reset();
        jobs.Reset();
        output.Reset();
        readback.Reset();
        capacity = 0;
    }

    bool Reserve(UINT count) {
        if (count <= capacity) return true;
        DropBuffers();
        const UINT n = std::bit_ceil(std::max(64u, count));
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = n * sizeof(TileWork);
        desc.StructureByteStride = sizeof(TileWork);
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateBuffer(&desc, nullptr, &jobs)) ||
            FAILED(dev->CreateShaderResourceView(jobs.Get(), nullptr, &srv))) return false;
        desc.ByteWidth = n * kTileBytes;
        desc.StructureByteStride = sizeof(uint32_t);
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(dev->CreateBuffer(&desc, nullptr, &output)) ||
            FAILED(dev->CreateUnorderedAccessView(output.Get(), nullptr, &uav))) return false;
        desc = {};
        desc.ByteWidth = n * kTileBytes;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateBuffer(&desc, nullptr, &readback))) return false;
        ctx->CSSetShaderResources(0, 1, srv.GetAddressOf());
        ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
        capacity = n;
        return true;
    }

    // No blocking Map: even in GPU-preferred mode put a deadline on waiting.
    HRESULT Poll(D3D11_MAPPED_SUBRESOURCE& data) {
        return ctx->Map(readback.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data);
    }
};

GpuTiles::GpuTiles() = default;
GpuTiles::~GpuTiles() = default;

void GpuTiles::Fail() {
    device_.reset();
    retryAt_ = GetTickCount64() + 30000;
}

bool GpuTiles::Ready() {
    try {
        if (!starting_.valid()) {
            if (device_) return true;
            if (GetTickCount64() < retryAt_) return false;
            device_ = std::make_shared<Device>();
            starting_ = std::async(std::launch::async, [pending = device_]() mutable {
                // The future may outlive the job. Drop the worker's reference
                // on return even when the renderer went idle after Disable().
                auto d = std::move(pending);
                return d->Initialize();
            });
            return false;
        }
        if (starting_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        const bool ok = starting_.get();
        if (!device_) return false; // cancelled during initialization
        if (!ok) Fail();
    } catch (const std::exception&) {
        Fail();
    }
    return device_ != nullptr;
}

void GpuTiles::Disable() {
    device_.reset();
    retryAt_ = 0;
    // Do not block the cursor on a driver still starting up.
    if (starting_.valid() && starting_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        starting_ = {};
}

void GpuTiles::Trim() {
    if (starting_.valid() || !device_ || device_->capacity <= 256) return;
    // An idle trim never needs a late result. D3D keeps in-flight resources alive.
    device_->pending = false;
    device_->DropBuffers();
}

bool GpuTiles::Submit(const TileFrame& frame, std::span<const TileWork> work) {
    if (work.empty() || work.size() > kMaxTiles || !Ready()) return false;
    Device& d = *device_;
    if (d.pending) {
        // A previous frame was completed by the CPU. Discard its stale transfer.
        D3D11_MAPPED_SUBRESOURCE old{};
        HRESULT hr = d.Poll(old);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
        if (FAILED(hr)) { Fail(); return false; }
        d.ctx->Unmap(d.readback.Get(), 0);
        d.pending = false;
    }
    const UINT count = static_cast<UINT>(work.size());
    if (!d.Reserve(count)) { Fail(); return false; }
    D3D11_BOX box{0, 0, 0, static_cast<UINT>(work.size_bytes()), 1, 1};
    d.ctx->UpdateSubresource(d.constants.Get(), 0, nullptr, &frame, 0, 0);
    d.ctx->UpdateSubresource(d.jobs.Get(), 0, &box, work.data(), 0, 0);
    d.ctx->Dispatch(count, 4, 1);
    box.right = count * kTileBytes;
    d.ctx->CopySubresourceRegion(d.readback.Get(), 0, 0, 0, 0, d.output.Get(), 0, &box);
    d.ctx->Flush();
    d.pending = true;
    return true;
}

bool GpuTiles::Collect(const RasterTarget& target, std::span<const TileWork> work, size_t skip, bool gpuOnly) {
    if (!device_ || !device_->pending) return false;
    Device& d = *device_;
    D3D11_MAPPED_SUBRESOURCE data{};
    HRESULT hr = d.Poll(data);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING && gpuOnly) {
        using Clock = std::chrono::steady_clock;
        auto deadline = Clock::now() + std::chrono::milliseconds(1);
        do {
            SwitchToThread();
            hr = d.Poll(data);
        } while (hr == DXGI_ERROR_WAS_STILL_DRAWING && Clock::now() < deadline);
    }
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
    if (FAILED(hr)) { Fail(); return false; }
    const auto* src = static_cast<const uint8_t*>(data.pData);
    for (size_t i = skip; i < work.size(); ++i) {
        const auto& tile = work[i];
        const int w = std::min(16, target.width - static_cast<int>(tile.x));
        const int h = std::min(16, target.height - static_cast<int>(tile.y));
        auto* dst = target.bgra + size_t(tile.y) * target.strideBytes + size_t(tile.x) * 4;
        for (int y = 0; y < h; ++y)
            std::memcpy(dst + size_t(y) * target.strideBytes, src + i * kTileBytes + y * 64, w * 4);
    }
    d.ctx->Unmap(d.readback.Get(), 0);
    d.pending = false;
    return true;
}

} // namespace fc
