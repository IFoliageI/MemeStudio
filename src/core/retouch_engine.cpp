#include "core/retouch_engine.hpp"
#include "media/image_ops.hpp"
#include "media/wic_codec.hpp"
#include "net/endpoint.hpp"
#include "base/error.hpp"
#include "base/fs_io.hpp"
#include "base/utf8.hpp"
#include <algorithm>
#include <cmath>

namespace meme::core {

namespace {

media::Animation sampleRetouchFrames(const media::Animation& src, int stride, int maxFrames) {
    if (!src.animated || src.frames.size() <= 1 || (stride <= 1 && maxFrames <= 0)) {
        return src;
    }
    stride = std::max(1, stride);
    media::Animation sampled;
    sampled.animated = src.animated;
    sampled.loopCount = src.loopCount;

    for (size_t i = 0; i < src.frames.size(); i += static_cast<size_t>(stride)) {
        if (maxFrames > 0 && static_cast<int>(sampled.frames.size()) >= maxFrames) break;
        uint32_t accDelay = 0;
        for (size_t j = i; j < std::min(src.frames.size(), i + static_cast<size_t>(stride)); ++j) {
            accDelay += src.frames[j].delayMs;
        }
        sampled.frames.push_back(media::Frame{src.frames[i].image, std::max<uint32_t>(20u, accDelay)});
    }
    sampled.animated = sampled.frames.size() > 1;
    return sampled;
}

std::vector<int> pickCompletedNeighbors(int targetIdx, const std::vector<bool>& done) {
    int prev = -1, next = -1;
    for (int i = targetIdx - 1; i >= 0; --i) {
        if (done[static_cast<size_t>(i)]) { prev = i; break; }
    }
    for (size_t i = static_cast<size_t>(targetIdx) + 1; i < done.size(); ++i) {
        if (done[i]) { next = static_cast<int>(i); break; }
    }
    std::vector<int> out;
    if (prev >= 0) out.push_back(prev);
    if (next >= 0 && next != prev) out.push_back(next);
    return out;
}

} // namespace

std::vector<fs::path> runImageRetouchJob(
    const RetouchTaskConfig& job,
    net::OpenAiImageClient& apiClient,
    const PluginHost* plugins,
    net::CancelToken& cancel,
    const ReplaceProgressFn& onProgress) {
    if (job.sourcePath.empty()) {
        throw Error("请选择需要修图的原始图片或 GIF");
    }
    std::string cleanInstruction = base::trimAscii(job.instruction);
    if (cleanInstruction.empty()) {
        throw Error("请输入修图提示词（如：加上一副墨镜、修复手部手指、把背景换成纯白贴纸等）");
    }
    if (job.outputPath.empty()) {
        throw Error("请指定修图结果的保存路径");
    }
    if (job.stylePaths.size() > 8) {
        throw Error("附加画风参考图最多支持 8 张");
    }
    if (job.mode == RetouchMode::RegionRedraw) {
        job.region.validate("局部精修选区");
    }

    int copyCount = std::clamp(job.copyCount, 1, 10);
    auto outPaths = resolveCopyOutputPaths(job.outputPath, copyCount);
    for (const auto& dest : outPaths) {
        if (base::isSameFilePath(dest, job.sourcePath)) {
            throw Error("修图保存路径不能直接覆盖原图，请另存为新文件名");
        }
        for (const auto& st : job.stylePaths) {
            if (base::isSameFilePath(dest, st)) {
                throw Error("修图保存路径不能覆盖参考图");
            }
        }
    }

    media::Animation sourceAnim = sampleRetouchFrames(
        media::decodeAnimation(job.sourcePath), job.frameStride, job.maxFrames);
    if (sourceAnim.frames.empty()) {
        throw Error("无法读取待修图素材像素帧");
    }

    bool isLocalEndpoint = (plugins && plugins->sessionEndpointOverride().has_value());
    if (!isLocalEndpoint) {
        try {
            isLocalEndpoint = net::parseAndValidateUrl(job.provider.baseUrl, true).isLoopback;
        } catch (...) {
            isLocalEndpoint = false;
        }
    }
    net::ProviderConfig effectiveProvider = job.provider;
    effectiveProvider.size = media::resolveAutoSizeForAspect(
        job.provider.size,
        sourceAnim.frames.front().image.width,
        sourceAnim.frames.front().image.height,
        isLocalEndpoint);

    std::vector<net::UploadPart> styleUploads;
    if (!job.stylePaths.empty()) {
        std::vector<media::Frame> styleFrames;
        styleFrames.reserve(job.stylePaths.size());
        for (const auto& sp : job.stylePaths) {
            cancel.verify();
            styleFrames.push_back(media::Frame{media::limitImageEdge(media::decodeFirstFrame(sp), 2048), 100});
        }
        if (plugins) {
            plugins->processFramesBatch("input", nlohmann::json{{"role", "retouch_styles"}}, styleFrames, cancel);
        }
        for (size_t i = 0; i < styleFrames.size(); ++i) {
            styleUploads.push_back(net::UploadPart{
                "style_" + std::to_string(i + 1) + ".png",
                media::encodePng(styleFrames[i].image)
            });
        }
    }

    const int frameCount = static_cast<int>(sourceAnim.frames.size());
    media::FrameDedupPlan dedupPlan;
    if (sourceAnim.animated && job.gifDedupFrames && frameCount >= 2) {
        dedupPlan = media::deduplicateNearIdenticalFrames(sourceAnim.frames);
    } else {
        dedupPlan.uniqueIndices.reserve(static_cast<size_t>(frameCount));
        dedupPlan.frameToUniqueSlot.reserve(static_cast<size_t>(frameCount));
        for (int i = 0; i < frameCount; ++i) {
            dedupPlan.uniqueIndices.push_back(i);
            dedupPlan.frameToUniqueSlot.push_back(i);
        }
    }
    const int uniqueCount = static_cast<int>(dedupPlan.uniqueIndices.size());
    const int grandTotalFrames = uniqueCount * copyCount;
    const auto schedule = computeMidpointFrameSchedule(uniqueCount, sourceAnim.animated && job.temporalConsistency);
    int completedGlobal = 0;
    const bool useSpriteSheet =
        sourceAnim.animated && job.gifSpriteSheet && uniqueCount >= 2 &&
        !(job.mode == RetouchMode::RegionRedraw && !job.region.isFullImage());

    for (int copyIdx = 0; copyIdx < copyCount; ++copyIdx) {
        std::vector<media::Image> uniqueOut(static_cast<size_t>(uniqueCount));
        std::vector<bool> doneFlags(static_cast<size_t>(uniqueCount), false);

        if (useSpriteSheet) {
            const int maxPerSheet = std::clamp(job.gifSheetMaxCells, 2, 16);
            const int totalSheets = (uniqueCount + maxPerSheet - 1) / maxPerSheet;
            const auto& refImg = sourceAnim.frames.front().image;
            base::Bytes anchorPng, lastTailPng;

            for (int sheetIdx = 0; sheetIdx < totalSheets; ++sheetIdx) {
                cancel.verify();
                const int slotStart = sheetIdx * maxPerSheet;
                const int slotEnd = std::min(uniqueCount, slotStart + maxPerSheet);
                const int sheetCellCount = slotEnd - slotStart;

                std::vector<media::Image> sheetInputs;
                sheetInputs.reserve(static_cast<size_t>(sheetCellCount));
                for (int u = slotStart; u < slotEnd; ++u) {
                    int fIdx = dedupPlan.uniqueIndices[static_cast<size_t>(u)];
                    sheetInputs.push_back(media::limitImageEdge(sourceAnim.frames[static_cast<size_t>(fIdx)].image, 2048));
                }
                media::SpriteSheetLayout layout = media::computeSpriteSheetLayout(
                    sheetInputs.size(), refImg.width, refImg.height, 2048);
                media::Image spriteInput = media::composeSpriteSheet(sheetInputs, layout);

                std::vector<net::UploadPart> uploads;
                uploads.push_back(net::UploadPart{"source_sheet.png", media::encodePng(spriteInput)});
                uploads.insert(uploads.end(), styleUploads.begin(), styleUploads.end());

                size_t anchorRefCount = 0;
                if (job.temporalConsistency && sheetIdx > 0) {
                    if (!anchorPng.empty()) {
                        uploads.push_back(net::UploadPart{"retouched_anchor_1.png", anchorPng});
                        ++anchorRefCount;
                    }
                    if (!lastTailPng.empty() && lastTailPng != anchorPng) {
                        uploads.push_back(net::UploadPart{"retouched_prev.png", lastTailPng});
                        ++anchorRefCount;
                    }
                }

                SpriteSheetRetouchPromptSpec spSpec;
                spSpec.cols = layout.cols;
                spSpec.rows = layout.rows;
                spSpec.activeCells = layout.activeCells;
                spSpec.sheetIndex = sheetIdx;
                spSpec.totalSheets = totalSheets;
                spSpec.styleCount = styleUploads.size();
                spSpec.anchorRefCount = anchorRefCount;
                spSpec.preserveText = job.preserveText;
                spSpec.userInstruction = cleanInstruction;
                std::string prompt = buildSpriteSheetRetouchPrompt(spSpec);
                if (plugins) {
                    prompt = plugins->transformPrompt(
                        nlohmann::json{{"workflow", "retouch_sprite_sheet"}, {"sheet_index", sheetIdx}}, prompt);
                }

                net::ProviderConfig sheetProvider = job.provider;
                sheetProvider.size = media::resolveAutoSizeForAspect(
                    job.provider.size, layout.canvasWidth, layout.canvasHeight, isLocalEndpoint);

                if (onProgress) {
                    ReplaceProgress prog;
                    prog.completedFrames = completedGlobal;
                    prog.totalFrames = grandTotalFrames;
                    prog.currentCopyIndex = copyIdx;
                    prog.totalCopies = copyCount;
                    prog.activeFrameIndex = slotStart;
                    prog.messageUtf8 = "动图拼图修图：正在一次处理第 " + std::to_string(sheetIdx + 1) +
                                       " / " + std::to_string(totalSheets) + " 页（" +
                                       std::to_string(sheetCellCount) + " 帧）…";
                    onProgress(prog);
                }

                auto previewCb = [&](const media::Image& previewImg, int partialIdx) {
                    if (!onProgress) return;
                    ReplaceProgress prog;
                    prog.completedFrames = completedGlobal;
                    prog.totalFrames = grandTotalFrames;
                    prog.currentCopyIndex = copyIdx;
                    prog.totalCopies = copyCount;
                    prog.activeFrameIndex = slotStart;
                    prog.partialPreviewIndex = partialIdx;
                    prog.previewImage = std::make_shared<media::Image>(previewImg);
                    prog.messageUtf8 = "正在接收动图精灵图实时预览…";
                    onProgress(prog);
                };

                media::Image editedSheet = apiClient.editImage(sheetProvider, prompt, uploads, cancel, previewCb);
                auto sliced = media::sliceSpriteSheet(editedSheet, layout, refImg.width, refImg.height);
                for (int k = 0; k < sheetCellCount; ++k) {
                    uniqueOut[static_cast<size_t>(slotStart + k)] = std::move(sliced[static_cast<size_t>(k)]);
                    doneFlags[static_cast<size_t>(slotStart + k)] = true;
                }
                if (sheetIdx == 0 && !uniqueOut[0].empty()) {
                    anchorPng = media::encodePng(media::limitImageEdge(uniqueOut[0], 1024));
                }
                if (slotEnd > slotStart && !uniqueOut[static_cast<size_t>(slotEnd - 1)].empty()) {
                    lastTailPng = media::encodePng(media::limitImageEdge(uniqueOut[static_cast<size_t>(slotEnd - 1)], 1024));
                }
                completedGlobal += sheetCellCount;
            }
        } else {
            for (int uniqueSlot : schedule) {
                cancel.verify();
                int frameIdx = dedupPlan.uniqueIndices[static_cast<size_t>(uniqueSlot)];
                const auto& origFrame = sourceAnim.frames[static_cast<size_t>(frameIdx)];

                if (onProgress) {
                    ReplaceProgress prog;
                    prog.completedFrames = completedGlobal;
                    prog.totalFrames = grandTotalFrames;
                    prog.currentCopyIndex = copyIdx;
                    prog.totalCopies = copyCount;
                    prog.activeFrameIndex = frameIdx;
                    prog.messageUtf8 = sourceAnim.animated
                        ? ("正在修图第 " + std::to_string(uniqueSlot + 1) + " / " + std::to_string(uniqueCount) + " 关键帧…")
                        : (job.mode == RetouchMode::RegionRedraw ? "正在执行局部区域精修…" : "正在按提示词执行智能修图…");
                    onProgress(prog);
                }

                std::vector<net::UploadPart> uploads;
                uploads.push_back(net::UploadPart{
                    "source_frame.png",
                    media::encodePng(media::limitImageEdge(origFrame.image, 2048))
                });
                uploads.insert(uploads.end(), styleUploads.begin(), styleUploads.end());

                std::vector<int> neighbors;
                bool includeFirstAnchor = false;
                if (sourceAnim.animated && job.temporalConsistency) {
                    neighbors = pickCompletedNeighbors(uniqueSlot, doneFlags);
                    for (int nb : neighbors) {
                        uploads.push_back(net::UploadPart{
                            "retouched_neighbor_" + std::to_string(nb + 1) + ".png",
                            media::encodePng(media::limitImageEdge(uniqueOut[static_cast<size_t>(nb)], 1024))
                        });
                    }
                    if (uniqueSlot != 0 && doneFlags[0] &&
                        std::find(neighbors.begin(), neighbors.end(), 0) == neighbors.end()) {
                        includeFirstAnchor = true;
                        uploads.push_back(net::UploadPart{
                            "retouched_anchor_1.png",
                            media::encodePng(media::limitImageEdge(uniqueOut[0], 1024))
                        });
                    }
                }

                RetouchPromptSpec pspec;
                pspec.mode = job.mode;
                pspec.region = job.region;
                pspec.styleCount = styleUploads.size();
                pspec.preserveText = job.preserveText;
                pspec.animated = sourceAnim.animated;
                pspec.frameIndex = uniqueSlot;
                pspec.totalFrames = uniqueCount;
                pspec.hasFirstFrameAnchor = includeFirstAnchor;
                pspec.temporalNeighbors = neighbors;
                pspec.userInstruction = cleanInstruction;

                std::string prompt = buildImageRetouchPrompt(pspec);
                if (plugins) {
                    prompt = plugins->transformPrompt(
                        nlohmann::json{{"workflow", "retouch"}, {"frame_index", frameIdx}}, prompt);
                }

                auto previewCb = [&](const media::Image& previewImg, int partialIdx) {
                    if (!onProgress) return;
                    ReplaceProgress prog;
                    prog.completedFrames = completedGlobal;
                    prog.totalFrames = grandTotalFrames;
                    prog.currentCopyIndex = copyIdx;
                    prog.totalCopies = copyCount;
                    prog.activeFrameIndex = frameIdx;
                    prog.partialPreviewIndex = partialIdx;
                    prog.previewImage = std::make_shared<media::Image>(previewImg);
                    prog.messageUtf8 = "正在接收实时修图预览…";
                    onProgress(prog);
                };

                media::Image editedImg = apiClient.editImage(effectiveProvider, prompt, uploads, cancel, previewCb);
                const bool needsExactOriginalDims =
                    sourceAnim.animated || (job.mode == RetouchMode::RegionRedraw && !job.region.isFullImage());
                if (needsExactOriginalDims &&
                    (editedImg.width != origFrame.image.width || editedImg.height != origFrame.image.height)) {
                    // Proportional aspect-preserving fit (NEVER non-proportional stretch!)
                    editedImg = media::fitImageToSizeProportional(editedImg, origFrame.image.width, origFrame.image.height);
                }

                if (job.mode == RetouchMode::RegionRedraw && !job.region.isFullImage()) {
                    editedImg = media::preserveRegionOutside(origFrame.image, editedImg, job.region);
                }

                uniqueOut[static_cast<size_t>(uniqueSlot)] = std::move(editedImg);
                doneFlags[static_cast<size_t>(uniqueSlot)] = true;
                ++completedGlobal;
            }
        }

        std::vector<media::Frame> outFrames(static_cast<size_t>(frameCount));
        for (int fIdx = 0; fIdx < frameCount; ++fIdx) {
            int slot = dedupPlan.frameToUniqueSlot[static_cast<size_t>(fIdx)];
            outFrames[static_cast<size_t>(fIdx)] = media::Frame{
                uniqueOut[static_cast<size_t>(slot)],
                sourceAnim.frames[static_cast<size_t>(fIdx)].delayMs
            };
        }

        std::string postProcessWarning;
        if (plugins) {
            plugins->tryProcessFramesBatch("output", nlohmann::json{{"workflow", "retouch"}}, outFrames, cancel, postProcessWarning);
        }

        const auto& targetOut = outPaths[static_cast<size_t>(copyIdx)];
        if (sourceAnim.animated) {
            media::saveGifFile(targetOut, outFrames, sourceAnim.loopCount);
        } else {
            media::savePngFile(targetOut, outFrames[0].image);
        }
        if (!postProcessWarning.empty() && onProgress) {
            ReplaceProgress prog;
            prog.completedFrames = completedGlobal;
            prog.totalFrames = grandTotalFrames;
            prog.currentCopyIndex = copyIdx;
            prog.totalCopies = copyCount;
            prog.previewImage = std::make_shared<media::Image>(media::limitImageEdge(outFrames[0].image, 1024));
            prog.messageUtf8 = "后处理失败，已保留并保存前一步生成结果：" + postProcessWarning;
            onProgress(prog);
        }
    }

    return outPaths;
}

} // namespace meme::core
