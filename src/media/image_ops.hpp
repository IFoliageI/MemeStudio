#pragma once
#include "media/image_types.hpp"
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace meme::media {

Image resizeImage(const Image& src, uint32_t targetWidth, uint32_t targetHeight);

// Fits src into targetWidth x targetHeight WITHOUT non-proportional stretching:
// when aspect ratios differ beyond rounding tolerance, center-crops uniformly to the target aspect first, then scales uniformly.
Image fitImageToSizeProportional(const Image& src, uint32_t targetWidth, uint32_t targetHeight);

// Auto-matches "auto" / empty generation size to the source image aspect ratio:
// - Local / loopback endpoints receive exact 32px-aligned WxH (~1 MP, divisible by both 16 and 32)
// - Remote cloud endpoints receive the closest standard aspect preset (1536x1024 / 1024x1536 / 1024x1024)
// Explicit user-configured WxH values are preserved verbatim.
std::string resolveAutoSizeForAspect(
    std::string_view configuredSize,
    uint32_t refWidth,
    uint32_t refHeight,
    bool isLocalEndpoint);

// Sprite-sheet grid layout & slicing for single-pass multi-frame GIF conversion
struct SpriteSheetLayout {
    uint32_t cols = 1;
    uint32_t rows = 1;
    uint32_t cellWidth = 0;
    uint32_t cellHeight = 0;
    uint32_t gutterPx = 0;
    uint32_t canvasWidth = 0;
    uint32_t canvasHeight = 0;
    size_t activeCells = 0;
};

SpriteSheetLayout computeSpriteSheetLayout(
    size_t frameCount,
    uint32_t frameWidth,
    uint32_t frameHeight,
    uint32_t maxCanvasEdge = 2048);

Image composeSpriteSheet(
    std::span<const Image> frames,
    const SpriteSheetLayout& layout);

std::vector<Image> sliceSpriteSheet(
    const Image& sheet,
    const SpriteSheetLayout& layout,
    uint32_t outputFrameWidth,
    uint32_t outputFrameHeight);

// Perceptual near-duplicate frame deduplication for animated GIFs (saves API calls & eliminates hold-frame flicker)
struct FrameDedupPlan {
    std::vector<int> uniqueIndices;       // Indices of representative frames to convert
    std::vector<int> frameToUniqueSlot;   // Maps each input frame index -> slot in uniqueIndices
};

FrameDedupPlan deduplicateNearIdenticalFrames(
    std::span<const Frame> frames,
    double madThreshold = 2.5);

Image limitImageEdge(const Image& src, uint32_t maxEdge = 2048);
Image cropImage(const Image& src, const NormalizedRect& crop);
Image preserveRegionOutside(const Image& original, const Image& edited, const NormalizedRect& editableRegion);

// Converts straight-alpha BGRA8 into premultiplied PARGB32 (native GPU/UI surface format for WinUI 3, Win2D, GDI AlphaBlend, Qt, and WebCanvas).
void premultiplyBgraToPargb32(const Image& src, uint8_t* dstBuffer, size_t dstStrideBytes) noexcept;

} // namespace meme::media
