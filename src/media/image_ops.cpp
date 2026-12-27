#include "media/image_ops.hpp"
#include "media/wic_codec.hpp"
#include "base/error.hpp"
#include "base/utf8.hpp"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace meme::media {

using Microsoft::WRL::ComPtr;

bool NormalizedRect::isFullImage() const noexcept {
    return std::abs(x) <= kTolerance &&
           std::abs(y) <= kTolerance &&
           std::abs(width - 1.0) <= kTolerance &&
           std::abs(height - 1.0) <= kTolerance;
}

void NormalizedRect::validate(std::string_view fieldLabel) const {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) || !std::isfinite(height) ||
        x < -kTolerance || y < -kTolerance || width <= 0.0 || height <= 0.0 ||
        x + width > 1.0 + kTolerance || y + height > 1.0 + kTolerance) {
        throw Error(std::string(fieldLabel) + "超出有效归一化范围 [0, 1]");
    }
}

Image allocateImage(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0 || width > 16384 || height > 16384 ||
        static_cast<uint64_t>(width) * height > 32ull * 1024 * 1024) {
        throw Error("图像尺寸超出安全上限（最大 16384px / 3200 万像素）");
    }
    return Image{width, height, base::Bytes(static_cast<size_t>(width) * height * 4)};
}

Image resizeImage(const Image& src, uint32_t targetWidth, uint32_t targetHeight) {
    if (src.empty()) {
        throw Error("无法缩放空图像");
    }
    if (src.width == targetWidth && src.height == targetHeight) {
        return src;
    }
    // Single allocation — fixes the legacy double-128MB guard buffer waste!
    Image dst = allocateImage(targetWidth, targetHeight);

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (hr == CO_E_NOTINITIALIZED) {
        checkHr(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "初始化线程 COM");
        hr = CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    }
    checkHr(hr, "创建 WIC 缩放工厂");

    ComPtr<IWICBitmap> srcBmp;
    checkHr(factory->CreateBitmapFromMemory(
        src.width, src.height, GUID_WICPixelFormat32bppBGRA,
        src.stride(), static_cast<UINT>(src.pixels.size()),
        const_cast<BYTE*>(src.pixels.data()), &srcBmp), "创建源位图");

    ComPtr<IWICBitmapScaler> scaler;
    checkHr(factory->CreateBitmapScaler(&scaler), "创建图像缩放器");
    checkHr(scaler->Initialize(srcBmp.Get(), targetWidth, targetHeight, WICBitmapInterpolationModeFant), "初始化图像缩放");

    ComPtr<IWICFormatConverter> converter;
    checkHr(factory->CreateFormatConverter(&converter), "创建像素格式转换器");
    checkHr(converter->Initialize(
        scaler.Get(), GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom), "缩放像素转换");
    checkHr(converter->CopyPixels(
        nullptr, dst.stride(), static_cast<UINT>(dst.pixels.size()), dst.pixels.data()), "拷贝缩放像素");
    return dst;
}

Image fitImageToSizeProportional(const Image& src, uint32_t targetWidth, uint32_t targetHeight) {
    if (src.empty()) {
        throw Error("无法等比适配空图像");
    }
    if (targetWidth == 0 || targetHeight == 0) {
        throw Error("目标尺寸宽高必须大于 0");
    }
    if (src.width == targetWidth && src.height == targetHeight) {
        return src;
    }

    const double srcAspect = static_cast<double>(src.width) / static_cast<double>(src.height);
    const double dstAspect = static_cast<double>(targetWidth) / static_cast<double>(targetHeight);
    const double relDiff = std::abs(srcAspect - dstAspect) / std::max(srcAspect, dstAspect);

    // Within 2% rounding tolerance (e.g., 16px/32px latent alignment), direct scale is already visually proportional.
    if (relDiff <= 0.02) {
        return resizeImage(src, targetWidth, targetHeight);
    }

    // Aspect ratios differ significantly: center-crop uniformly to match target aspect, NEVER stretch non-proportionally!
    uint32_t cropX = 0;
    uint32_t cropY = 0;
    uint32_t cropW = src.width;
    uint32_t cropH = src.height;
    if (srcAspect > dstAspect) {
        cropW = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::lround(static_cast<double>(src.height) * dstAspect)),
            1u, src.width);
        cropX = (src.width - cropW) / 2;
    } else {
        cropH = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::lround(static_cast<double>(src.width) / dstAspect)),
            1u, src.height);
        cropY = (src.height - cropH) / 2;
    }

    Image cropped = allocateImage(cropW, cropH);
    for (uint32_t row = 0; row < cropH; ++row) {
        std::memcpy(
            cropped.pixels.data() + static_cast<size_t>(row) * cropW * 4,
            src.pixels.data() + (static_cast<size_t>(cropY + row) * src.width + cropX) * 4,
            static_cast<size_t>(cropW) * 4);
    }
    return resizeImage(cropped, targetWidth, targetHeight);
}

std::string resolveAutoSizeForAspect(
    std::string_view configuredSize,
    uint32_t refWidth,
    uint32_t refHeight,
    bool isLocalEndpoint) {
    std::string trimmed = base::trimAscii(configuredSize);
    std::string lower = trimmed;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (!lower.empty() && lower != "auto") {
        return trimmed;
    }
    if (refWidth == 0 || refHeight == 0) {
        return trimmed.empty() ? "auto" : trimmed;
    }

    const double aspect = static_cast<double>(refWidth) / static_cast<double>(refHeight);
    if (!isLocalEndpoint) {
        if (aspect >= 1.18) return "1536x1024";
        if (aspect <= (1.0 / 1.18)) return "1024x1536";
        return "1024x1024";
    }

    // Local inference backends support arbitrary 32px-aligned dimensions (divisible by both 16 and 32).
    constexpr double kTargetArea = 1024.0 * 1024.0;
    constexpr double kMinEdge = 512.0;
    constexpr double kMaxEdge = 1536.0;

    double w = std::sqrt(kTargetArea * aspect);
    double h = std::sqrt(kTargetArea / aspect);
    if (w > kMaxEdge) {
        double s = kMaxEdge / w;
        w *= s;
        h *= s;
    }
    if (h > kMaxEdge) {
        double s = kMaxEdge / h;
        w *= s;
        h *= s;
    }
    if (w < kMinEdge) {
        double s = kMinEdge / w;
        w *= s;
        h = std::min(kMaxEdge, h * s);
    }
    if (h < kMinEdge) {
        double s = kMinEdge / h;
        h *= s;
        w = std::min(kMaxEdge, w * s);
    }

    auto snap32 = [](double v) -> uint32_t {
        int snapped = static_cast<int>(std::lround(v / 32.0)) * 32;
        return static_cast<uint32_t>(std::clamp(snapped, 256, 2048));
    };
    uint32_t outW = snap32(w);
    uint32_t outH = snap32(h);
    return std::to_string(outW) + "x" + std::to_string(outH);
}

SpriteSheetLayout computeSpriteSheetLayout(
    size_t frameCount,
    uint32_t frameWidth,
    uint32_t frameHeight,
    uint32_t maxCanvasEdge) {
    if (frameCount == 0 || frameWidth == 0 || frameHeight == 0) {
        throw Error("无效的精灵图拼图参数");
    }
    uint32_t bestCols = 1;
    uint32_t bestRows = static_cast<uint32_t>(frameCount);
    double bestScore = 1e18;
    const double cellAspect = static_cast<double>(frameWidth) / static_cast<double>(frameHeight);

    for (uint32_t c = 1; c <= static_cast<uint32_t>(frameCount); ++c) {
        uint32_t r = static_cast<uint32_t>((frameCount + c - 1) / c);
        double gridAspect = (static_cast<double>(c) * cellAspect) / static_cast<double>(r);
        double aspectPenalty = std::abs(std::log(std::max(gridAspect, 1e-6)));
        uint32_t emptySlots = c * r - static_cast<uint32_t>(frameCount);
        double score = aspectPenalty + 0.08 * static_cast<double>(emptySlots);
        if (score < bestScore) {
            bestScore = score;
            bestCols = c;
            bestRows = r;
        }
    }

    // Pick crisp cell dimensions keeping exact frame aspect ratio inside maxCanvasEdge
    uint32_t gutter = 8;
    uint32_t availW = (maxCanvasEdge > (bestCols + 1) * gutter) ? (maxCanvasEdge - (bestCols + 1) * gutter) : maxCanvasEdge;
    uint32_t availH = (maxCanvasEdge > (bestRows + 1) * gutter) ? (maxCanvasEdge - (bestRows + 1) * gutter) : maxCanvasEdge;
    double maxScaleW = static_cast<double>(availW) / static_cast<double>(bestCols * frameWidth);
    double maxScaleH = static_cast<double>(availH) / static_cast<double>(bestRows * frameHeight);
    // Do not needlessly blow up tiny memes beyond 2x per cell; keep rich resolution (~384-512px per cell) when possible
    double desiredMinCell = 384.0;
    double scaleToDesired = desiredMinCell / static_cast<double>(std::max(frameWidth, frameHeight));
    double scale = std::min({maxScaleW, maxScaleH, std::max(1.0, scaleToDesired)});
    scale = std::min(scale, std::min(maxScaleW, maxScaleH));

    uint32_t cellW = std::max<uint32_t>(32u, static_cast<uint32_t>(std::lround(frameWidth * scale)));
    uint32_t cellH = std::max<uint32_t>(32u, static_cast<uint32_t>(std::lround(frameHeight * scale)));
    // Make gutter proportional (~2% of shorter cell side, even, clamped to 4..16 px)
    uint32_t minCellSide = std::min(cellW, cellH);
    gutter = std::clamp<uint32_t>((minCellSide / 48u) * 2u, 4u, 16u);

    uint32_t canvasW = bestCols * cellW + (bestCols + 1) * gutter;
    uint32_t canvasH = bestRows * cellH + (bestRows + 1) * gutter;
    if (std::max(canvasW, canvasH) > maxCanvasEdge) {
        double shrink = static_cast<double>(maxCanvasEdge - (std::max(bestCols, bestRows) + 1) * gutter) /
                        static_cast<double>(std::max(bestCols * cellW, bestRows * cellH));
        cellW = std::max<uint32_t>(16u, static_cast<uint32_t>(std::floor(cellW * shrink)));
        cellH = std::max<uint32_t>(16u, static_cast<uint32_t>(std::floor(cellH * shrink)));
        canvasW = bestCols * cellW + (bestCols + 1) * gutter;
        canvasH = bestRows * cellH + (bestRows + 1) * gutter;
    }

    return SpriteSheetLayout{bestCols, bestRows, cellW, cellH, gutter, canvasW, canvasH, frameCount};
}

Image composeSpriteSheet(std::span<const Image> frames, const SpriteSheetLayout& layout) {
    if (frames.empty() || frames.size() != layout.activeCells || layout.canvasWidth == 0 || layout.canvasHeight == 0) {
        throw Error("精灵图拼图输入帧数与布局不匹配");
    }
    Image canvas = allocateImage(layout.canvasWidth, layout.canvasHeight);

    // Fill neutral light-gray gutter background (BGRA: 242, 242, 242, 255)
    for (size_t i = 0; i < canvas.pixels.size(); i += 4) {
        canvas.pixels[i + 0] = 242;
        canvas.pixels[i + 1] = 242;
        canvas.pixels[i + 2] = 242;
        canvas.pixels[i + 3] = 255;
    }

    auto drawLinePixel = [&](uint32_t x, uint32_t y) {
        if (x >= canvas.width || y >= canvas.height) return;
        uint8_t* p = canvas.pixels.data() + (static_cast<size_t>(y) * canvas.width + x) * 4;
        p[0] = 176; p[1] = 176; p[2] = 176; p[3] = 255;
    };

    // Draw crisp 2px grid divider lines centered inside gutters so models strictly respect cell boundaries
    for (uint32_t c = 1; c < layout.cols; ++c) {
        uint32_t gx = c * (layout.cellWidth + layout.gutterPx) + layout.gutterPx / 2;
        for (uint32_t y = 0; y < canvas.height; ++y) {
            drawLinePixel(gx > 0 ? gx - 1 : 0, y);
            drawLinePixel(gx, y);
        }
    }
    for (uint32_t r = 1; r < layout.rows; ++r) {
        uint32_t gy = r * (layout.cellHeight + layout.gutterPx) + layout.gutterPx / 2;
        for (uint32_t x = 0; x < canvas.width; ++x) {
            drawLinePixel(x, gy > 0 ? gy - 1 : 0);
            drawLinePixel(x, gy);
        }
    }

    for (size_t idx = 0; idx < frames.size(); ++idx) {
        uint32_t col = static_cast<uint32_t>(idx % layout.cols);
        uint32_t row = static_cast<uint32_t>(idx / layout.cols);
        uint32_t dstX = layout.gutterPx + col * (layout.cellWidth + layout.gutterPx);
        uint32_t dstY = layout.gutterPx + row * (layout.cellHeight + layout.gutterPx);

        Image cellImg = fitImageToSizeProportional(frames[idx], layout.cellWidth, layout.cellHeight);
        for (uint32_t y = 0; y < layout.cellHeight; ++y) {
            std::memcpy(
                canvas.pixels.data() + (static_cast<size_t>(dstY + y) * canvas.width + dstX) * 4,
                cellImg.pixels.data() + static_cast<size_t>(y) * cellImg.stride(),
                static_cast<size_t>(layout.cellWidth) * 4);
        }
    }
    return canvas;
}

std::vector<Image> sliceSpriteSheet(
    const Image& sheet,
    const SpriteSheetLayout& layout,
    uint32_t outputFrameWidth,
    uint32_t outputFrameHeight) {
    if (sheet.empty() || layout.activeCells == 0 || outputFrameWidth == 0 || outputFrameHeight == 0) {
        throw Error("无法切分空的精灵图结果");
    }
    // Align model output to the exact sprite sheet coordinate system WITHOUT non-proportional stretching
    Image aligned = fitImageToSizeProportional(sheet, layout.canvasWidth, layout.canvasHeight);

    // Small safety inset (~1.5% of cell edge) trims any 1-2px gutter bleed along grid borders
    uint32_t insetX = (layout.cellWidth >= 64) ? std::clamp<uint32_t>(layout.cellWidth / 64u, 1u, 4u) : 0u;
    uint32_t insetY = (layout.cellHeight >= 64) ? std::clamp<uint32_t>(layout.cellHeight / 64u, 1u, 4u) : 0u;
    if (layout.cellWidth <= insetX * 2 + 4) insetX = 0;
    if (layout.cellHeight <= insetY * 2 + 4) insetY = 0;

    std::vector<Image> out;
    out.reserve(layout.activeCells);
    for (size_t idx = 0; idx < layout.activeCells; ++idx) {
        uint32_t col = static_cast<uint32_t>(idx % layout.cols);
        uint32_t row = static_cast<uint32_t>(idx / layout.cols);
        uint32_t srcX = layout.gutterPx + col * (layout.cellWidth + layout.gutterPx) + insetX;
        uint32_t srcY = layout.gutterPx + row * (layout.cellHeight + layout.gutterPx) + insetY;
        uint32_t cropW = layout.cellWidth - insetX * 2;
        uint32_t cropH = layout.cellHeight - insetY * 2;

        Image cell = allocateImage(cropW, cropH);
        for (uint32_t y = 0; y < cropH; ++y) {
            std::memcpy(
                cell.pixels.data() + static_cast<size_t>(y) * cropW * 4,
                aligned.pixels.data() + (static_cast<size_t>(srcY + y) * aligned.width + srcX) * 4,
                static_cast<size_t>(cropW) * 4);
        }
        out.push_back(fitImageToSizeProportional(cell, outputFrameWidth, outputFrameHeight));
    }
    return out;
}

FrameDedupPlan deduplicateNearIdenticalFrames(std::span<const Frame> frames, double madThreshold) {
    FrameDedupPlan plan;
    plan.frameToUniqueSlot.resize(frames.size(), 0);
    if (frames.empty()) return plan;

    // 16x16 BGRA thumbnails for fast, sensitive perceptual comparison
    std::vector<Image> uniqueThumbs;
    uniqueThumbs.reserve(frames.size());
    plan.uniqueIndices.reserve(frames.size());

    for (size_t i = 0; i < frames.size(); ++i) {
        Image thumb = resizeImage(frames[i].image, 16, 16);
        int matchedSlot = -1;
        for (size_t u = 0; u < uniqueThumbs.size(); ++u) {
            const auto& ref = uniqueThumbs[u].pixels;
            const auto& cur = thumb.pixels;
            uint64_t sumDiff = 0;
            uint32_t maxChanDiff = 0;
            for (size_t k = 0; k < cur.size(); ++k) {
                uint32_t d = (cur[k] > ref[k]) ? (cur[k] - ref[k]) : (ref[k] - cur[k]);
                sumDiff += d;
                if (d > maxChanDiff) maxChanDiff = d;
            }
            double mad = static_cast<double>(sumDiff) / static_cast<double>(cur.size());
            if (mad <= madThreshold && maxChanDiff <= 18u) {
                matchedSlot = static_cast<int>(u);
                break;
            }
        }
        if (matchedSlot >= 0) {
            plan.frameToUniqueSlot[i] = matchedSlot;
        } else {
            int newSlot = static_cast<int>(plan.uniqueIndices.size());
            plan.uniqueIndices.push_back(static_cast<int>(i));
            uniqueThumbs.push_back(std::move(thumb));
            plan.frameToUniqueSlot[i] = newSlot;
        }
    }
    return plan;
}

Image limitImageEdge(const Image& src, uint32_t maxEdge) {
    if (src.empty()) {
        throw Error("无法限制空图像尺寸");
    }
    uint32_t longest = std::max(src.width, src.height);
    if (longest <= maxEdge || maxEdge == 0) {
        return src;
    }
    double scale = static_cast<double>(maxEdge) / static_cast<double>(longest);
    uint32_t newW = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(src.width * scale)));
    uint32_t newH = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(src.height * scale)));
    return resizeImage(src, newW, newH);
}

Image cropImage(const Image& src, const NormalizedRect& crop) {
    if (src.empty()) {
        throw Error("无法裁剪空图像");
    }
    crop.validate("裁剪区域");
    double clampedX = std::clamp(crop.x, 0.0, 1.0);
    double clampedY = std::clamp(crop.y, 0.0, 1.0);
    uint32_t left = std::min<uint32_t>(
        src.width - 1,
        static_cast<uint32_t>(std::lround(clampedX * src.width)));
    uint32_t top = std::min<uint32_t>(
        src.height - 1,
        static_cast<uint32_t>(std::lround(clampedY * src.height)));
    uint32_t right = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround((clampedX + crop.width) * src.width)),
        left + 1, src.width);
    uint32_t bottom = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround((clampedY + crop.height) * src.height)),
        top + 1, src.height);

    uint32_t outW = right - left;
    uint32_t outH = bottom - top;
    Image out = allocateImage(outW, outH);
    for (uint32_t row = 0; row < outH; ++row) {
        std::memcpy(
            out.pixels.data() + static_cast<size_t>(row) * outW * 4,
            src.pixels.data() + (static_cast<size_t>(top + row) * src.width + left) * 4,
            static_cast<size_t>(outW) * 4);
    }
    return out;
}

Image preserveRegionOutside(const Image& original, const Image& edited, const NormalizedRect& editableRegion) {
    editableRegion.validate("重绘区域");
    if (original.empty() || edited.width != original.width || edited.height != original.height ||
        edited.pixels.size() != original.pixels.size()) {
        throw Error("重绘结果与原图尺寸不匹配");
    }
    if (editableRegion.isFullImage()) {
        return edited;
    }
    Image out = original;
    double cx = std::clamp(editableRegion.x, 0.0, 1.0);
    double cy = std::clamp(editableRegion.y, 0.0, 1.0);
    uint32_t left = std::min<uint32_t>(
        original.width - 1, static_cast<uint32_t>(std::lround(cx * original.width)));
    uint32_t top = std::min<uint32_t>(
        original.height - 1, static_cast<uint32_t>(std::lround(cy * original.height)));
    uint32_t right = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround((cx + editableRegion.width) * original.width)),
        left + 1, original.width);
    uint32_t bottom = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround((cy + editableRegion.height) * original.height)),
        top + 1, original.height);

    size_t rowBytes = static_cast<size_t>(right - left) * 4;
    for (uint32_t y = top; y < bottom; ++y) {
        size_t offset = (static_cast<size_t>(y) * original.width + left) * 4;
        std::memcpy(out.pixels.data() + offset, edited.pixels.data() + offset, rowBytes);
    }
    return out;
}

void premultiplyBgraToPargb32(const Image& src, uint8_t* dstBuffer, size_t dstStrideBytes) noexcept {
    if (src.empty() || !dstBuffer || dstStrideBytes < static_cast<size_t>(src.width) * 4) {
        return;
    }
    const uint8_t* sBase = src.pixels.data();
    size_t sStride = src.stride();
    for (uint32_t y = 0; y < src.height; ++y) {
        const uint8_t* sRow = sBase + static_cast<size_t>(y) * sStride;
        uint8_t* dRow = dstBuffer + static_cast<size_t>(y) * dstStrideBytes;
        for (uint32_t x = 0; x < src.width; ++x) {
            uint32_t a = sRow[x * 4 + 3];
            dRow[x * 4 + 0] = static_cast<uint8_t>((sRow[x * 4 + 0] * a + 127) / 255);
            dRow[x * 4 + 1] = static_cast<uint8_t>((sRow[x * 4 + 1] * a + 127) / 255);
            dRow[x * 4 + 2] = static_cast<uint8_t>((sRow[x * 4 + 2] * a + 127) / 255);
            dRow[x * 4 + 3] = static_cast<uint8_t>(a);
        }
    }
}

} // namespace meme::media
