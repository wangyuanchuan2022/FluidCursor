#pragma once

#include "motion_engine.h"
#include <cstdint>
#include <future>
#include <memory>
#include <span>

namespace fc {

struct RasterTarget;

// Matches FrameCB under FC_COMPUTE. Sparks are composited once by the CPU.
struct alignas(16) TileFrame {
    struct Float4 { float x, y, z, w; };
    Float4 viewport, corners01, corners23, trailBounds;
    Float4 head, geometry, click, style, shape, variant;
    ColorRGBA fill, rim, shadow, core, edge;
    Float4 slash, animation;
    Float4 nodes[MotionEngine::kMaxShaderTrailPoints];
};
static_assert(sizeof(TileFrame) == (17 + 128) * 16);

struct TileWork {
    uint32_t x, y, first, end;
};

// Render-thread owned. Device creation alone runs on a worker. There is at
// most one outstanding transfer; late pixels never carry into another frame.
class GpuTiles {
public:
    GpuTiles();
    ~GpuTiles();
    bool Ready();
    void Disable();
    void Trim();
private:
    friend class SdfRasterizer;
    bool Submit(const TileFrame& frame, std::span<const TileWork> work);
    bool Collect(const RasterTarget& target, std::span<const TileWork> work, size_t skip, bool gpuOnly);
    static constexpr size_t kMaxTiles = 4096;
    struct Device;
    std::shared_ptr<Device> device_;
    std::future<bool> starting_;
    ULONGLONG retryAt_ = 0;
    void Fail();
};

} // namespace fc
