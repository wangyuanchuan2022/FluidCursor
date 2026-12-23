#pragma once

#include "config.h"
#include "motion_engine.h"
#include "gpu_tiles.h"

#include <cstdint>
#include <string>
#include <vector>

namespace fc {

struct RasterTarget {
    uint8_t* bgra = nullptr; // 32bpp top-down premultiplied BGRA buffer
    int width = 0;           // Logical target width (px)
    int height = 0;          // Logical target height (px)
    int strideBytes = 0;     // Row stride in bytes (>= width * 4)
    float originX = 0.0f;    // Virtual screen X mapped to pixel 0
    float originY = 0.0f;    // Virtual screen Y mapped to pixel 0
    // Optional sub-rect clip inside [0..width, 0..height] (if clipW > 0 && clipH > 0)
    int clipX = 0;
    int clipY = 0;
    int clipW = 0;
    int clipH = 0;
    bool clearBeforeDraw = true;
};

// The CPU owns binning and the final sparks pass. Live overlays may lend
// occupied cells to a GPU; previews and hardware cursor baking stay on CPU.
class SdfRasterizer {
public:
    SdfRasterizer() = default;

    void RenderToBuffer(
        const RasterTarget& target,
        const MotionSnapshot& snap,
        const AppConfig& cfg,
        bool showArrow,
        GpuTiles* gpu = nullptr);

    size_t LastGpuTiles() const { return lastGpuTiles_; }
    size_t LastCpuTiles() const { return lastCpuTiles_; }

    const ThemeColors& ResolveThemeCached(const AppConfig& cfg);

private:
    struct TileCell {
        uint64_t segLo = 0;
        uint64_t segHi = 0;
        uint8_t flags = 0;
    };

    struct PreparedSeg {
        float ax = 0.0f, ay = 0.0f, ar = 0.0f, aa = 0.0f;
        float bx = 0.0f, by = 0.0f, br = 0.0f, ba = 0.0f;
        float bax = 0.0f, bay = 0.0f, invBaLenSq = 0.0f;
        float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;
    };

    struct ThemeCacheKey {
        ThemePreset preset = ThemePreset::Mist;
        TrailStyle trailStyle = TrailStyle::Comet;
        float arrowOpacity = -1.0f;
        float glowStrength = -1.0f;
        std::string customColorHex;
        std::string customAccentHex;
        std::string customTrailHex;

        bool Matches(const AppConfig& cfg) const {
            return preset == cfg.preset &&
                   trailStyle == cfg.trailStyle &&
                   arrowOpacity == cfg.arrowOpacity &&
                   glowStrength == cfg.glowStrength &&
                   customColorHex == cfg.customColorHex &&
                   customAccentHex == cfg.customAccentHex &&
                   customTrailHex == cfg.customTrailHex;
        }
    };

    std::vector<TileCell> tiles_;
    std::vector<TileWork> work_;
    size_t lastGpuTiles_ = 0;
    size_t lastCpuTiles_ = 0;
    PreparedSeg segs_[MotionEngine::kMaxShaderTrailPoints]{};

    bool hasCachedTheme_ = false;
    ThemeCacheKey cachedThemeKey_{};
    ThemeColors cachedTheme_{};
};

} // namespace fc
