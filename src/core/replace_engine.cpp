#include "core/replace_engine.hpp"
#include "core/prompt_builder.hpp"
#include "media/image_ops.hpp"
#include "media/wic_codec.hpp"
#include "net/endpoint.hpp"
#include "base/app_paths.hpp"
#include "base/crypto.hpp"
#include "base/error.hpp"
#include "base/fs_io.hpp"
#include "base/json_io.hpp"
#include "base/utf8.hpp"
#include <algorithm>
#include <cwctype>
#include <iomanip>
#include <limits>
#include <sstream>

namespace meme::core {

std::vector<fs::path> resolveCopyOutputPaths(const fs::path& baseOutput, int copyCount) {
    if (copyCount < 1 || copyCount > 10) {
        throw Error("生成份数必须在 1 到 10 之间");
    }
    if (baseOutput.empty() || !baseOutput.has_filename()) {
        throw Error("请指定有效的输出文件路径");
    }
    if (copyCount == 1) {
        return {baseOutput};
    }
    std::vector<fs::path> out;
    out.reserve(static_cast<size_t>(copyCount));
    for (int i = 0; i < copyCount; ++i) {
        std::wostringstream stemName;
        stemName << baseOutput.stem().wstring() << L"_"
                 << std::setw(3) << std::setfill(L'0') << (i + 1)
                 << baseOutput.extension().wstring();
        out.push_back(baseOutput.parent_path() / stemName.str());
    }
    return out;
}

namespace {

bool isLocalInferenceTarget(const net::ProviderConfig& provider, const PluginHost* plugins) noexcept {
    if (plugins && plugins->sessionEndpointOverride().has_value()) {
        return true;
    }
    try {
        return net::parseAndValidateUrl(provider.baseUrl, true).isLoopback;
    } catch (...) {
        return false;
    }
}

void runSingleReplaceCopy(
    const ReplaceTaskConfig& job,
    const fs::path& destOutput,
    int copyIndex,
    const base::Bytes& sourceRawBytes,
    const std::string& sourceDigest,
    const media::Animation& sourceAnim,
    const std::vector<net::UploadPart>& staticRefs,
    const std::string& identityDigest,
    const std::vector<std::string>& styleDigests,
    net::OpenAiImageClient& apiClient,
    const PluginHost* plugins,
    net::CancelToken& cancel,
    const ReplaceProgressFn& report) {
    cancel.verify();

    int srcFrameCount = static_cast<int>(sourceAnim.frames.size());
    int stride = job.frameStride;
    if (job.maxFrames > 0) {
        stride = std::max(stride, (srcFrameCount + job.maxFrames - 1) / job.maxFrames);
    }
    int totalOutFrames = (srcFrameCount + stride - 1) / stride;

    std::wstring ext = destOutput.extension().wstring();
    for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
    if (sourceAnim.animated && ext != L".gif") {
        throw Error("动画素材的输出文件扩展名必须为 .gif");
    }
    if (!sourceAnim.animated && ext != L".png") {
        throw Error("静态图片素材的输出文件扩展名必须为 .png");
    }

    // Auto-match "auto" / empty size to the source image aspect ratio to avoid distorted outputs
    net::ProviderConfig effectiveProvider = job.provider;
    if (!sourceAnim.frames.empty()) {
        const auto& firstImg = sourceAnim.frames.front().image;
        effectiveProvider.size = media::resolveAutoSizeForAspect(
            job.provider.size,
            firstImg.width,
            firstImg.height,
            isLocalInferenceTarget(job.provider, plugins));
    }

    // Build deterministic manifest for resume cache inside %LOCALAPPDATA%\MemeStudio\cache\jobs\<hash>
    // (Zero .memestudio companion folders next to user output files!)
    nlohmann::json manifest{
        {"schema", 5},
        {"source_sha256", sourceDigest},
        {"identity_sha256", identityDigest},
        {"style_sha256", styleDigests},
        {"endpoint", net::resolveOpenAiUrl(job.provider.baseUrl, net::EndpointKind::ImageEdits)},
        {"model", base::trimAscii(job.provider.model)},
        {"quality", job.provider.quality},
        {"size", effectiveProvider.size},
        {"complexity", job.provider.complexity},
        {"output_format", job.provider.outputFormat},
        {"output_compression", job.provider.compression},
        {"image_field", job.provider.imageField},
        {"extra", job.provider.extra},
        {"stride", stride},
        {"total_frames", totalOutFrames},
        {"preserve_text", job.preserveText},
        {"consistency", job.temporalConsistency},
        {"sprite_sheet", job.gifSpriteSheet && sourceAnim.animated},
        {"sheet_cells", std::clamp(job.gifSheetMaxCells, 2, 16)},
        {"dedup_frames", job.gifDedupFrames && sourceAnim.animated},
        {"instruction", job.instruction},
        {"copy_index", copyIndex}
    };
    if (plugins) {
        auto fp = plugins->pipelineFingerprint();
        if (!fp.empty()) manifest["plugins"] = std::move(fp);
    }
    std::string signature = base::sha256Hex(manifest.dump());
    fs::path cacheDir = base::jobCacheDir(signature);
    if (job.allowResume) {
        fs::create_directories(cacheDir);
        base::writeJsonFile(cacheDir / L"manifest.json", manifest);
    }

    // Pre-process all target source frames through optional input batch filter plugins ONCE
    std::vector<media::Frame> preparedInputs;
    preparedInputs.reserve(static_cast<size_t>(totalOutFrames));
    for (int fIdx = 0; fIdx < totalOutFrames; ++fIdx) {
        const auto& orig = sourceAnim.frames[static_cast<size_t>(fIdx * stride)].image;
        preparedInputs.push_back(media::Frame{media::limitImageEdge(orig, 2048), 100});
    }
    if (plugins) {
        nlohmann::json inputCtx{
            {"role", "source_frames"},
            {"source", base::wideToUtf8(job.sourcePath.wstring())},
            {"animated", sourceAnim.animated}
        };
        plugins->processFramesBatch("input", inputCtx, preparedInputs, cancel);
    }

    // Deduplicate near-identical frames for animated GIFs (zero redundant API calls + eliminates hold-frame flicker!)
    media::FrameDedupPlan dedupPlan;
    if (sourceAnim.animated && job.gifDedupFrames && totalOutFrames >= 2) {
        dedupPlan = media::deduplicateNearIdenticalFrames(preparedInputs);
        if (static_cast<int>(dedupPlan.uniqueIndices.size()) < totalOutFrames && report) {
            report(ReplaceProgress{
                0, totalOutFrames, copyIndex, job.copyCount, -1, -1,
                "动图智能去重：" + std::to_string(totalOutFrames) + " 帧合并为 " +
                std::to_string(dedupPlan.uniqueIndices.size()) + " 个唯一关键帧",
                nullptr});
        }
    } else {
        dedupPlan.uniqueIndices.reserve(static_cast<size_t>(totalOutFrames));
        dedupPlan.frameToUniqueSlot.reserve(static_cast<size_t>(totalOutFrames));
        for (int i = 0; i < totalOutFrames; ++i) {
            dedupPlan.uniqueIndices.push_back(i);
            dedupPlan.frameToUniqueSlot.push_back(i);
        }
    }

    const int uniqueCount = static_cast<int>(dedupPlan.uniqueIndices.size());
    std::vector<media::Image> uniqueResults(static_cast<size_t>(uniqueCount));
    base::Bytes anchorPng;
    int completedCount = 0;

    const bool useSpriteSheet = sourceAnim.animated && job.gifSpriteSheet && uniqueCount >= 2;
    if (useSpriteSheet) {
        const int maxPerSheet = std::clamp(job.gifSheetMaxCells, 2, 16);
        const int totalSheets = (uniqueCount + maxPerSheet - 1) / maxPerSheet;
        const auto& refOrigImg = sourceAnim.frames.front().image;
        const bool isLocal = isLocalInferenceTarget(job.provider, plugins);
        base::Bytes lastSheetTailPng;

        for (int sheetIdx = 0; sheetIdx < totalSheets; ++sheetIdx) {
            cancel.verify();
            const int slotStart = sheetIdx * maxPerSheet;
            const int slotEnd = std::min(uniqueCount, slotStart + maxPerSheet);
            const int sheetCellCount = slotEnd - slotStart;

            // Check resume cache for all unique slots on this sheet
            bool allCached = job.allowResume;
            if (allCached) {
                for (int u = slotStart; u < slotEnd; ++u) {
                    int logicalIdx = dedupPlan.uniqueIndices[static_cast<size_t>(u)];
                    std::wostringstream frameFile;
                    frameFile << L"frame_" << std::setw(5) << std::setfill(L'0') << logicalIdx << L".png";
                    fs::path cachedPath = cacheDir / frameFile.str();
                    std::error_code ec;
                    if (!fs::exists(cachedPath, ec)) {
                        allCached = false;
                        break;
                    }
                    try {
                        media::Image cImg = media::decodeFirstFrame(cachedPath);
                        if (cImg.width != refOrigImg.width || cImg.height != refOrigImg.height) {
                            allCached = false;
                            break;
                        }
                        uniqueResults[static_cast<size_t>(u)] = std::move(cImg);
                    } catch (...) {
                        allCached = false;
                        break;
                    }
                }
            }

            if (!allCached) {
                std::vector<media::Image> sheetInputs;
                sheetInputs.reserve(static_cast<size_t>(sheetCellCount));
                for (int u = slotStart; u < slotEnd; ++u) {
                    int logicalIdx = dedupPlan.uniqueIndices[static_cast<size_t>(u)];
                    sheetInputs.push_back(preparedInputs[static_cast<size_t>(logicalIdx)].image);
                }
                media::SpriteSheetLayout layout = media::computeSpriteSheetLayout(
                    sheetInputs.size(), refOrigImg.width, refOrigImg.height, 2048);
                media::Image spriteInput = media::composeSpriteSheet(sheetInputs, layout);

                std::vector<net::UploadPart> uploads;
                uploads.push_back(net::UploadPart{"source_sheet", media::encodePng(spriteInput)});
                uploads.insert(uploads.end(), staticRefs.begin(), staticRefs.end());

                size_t anchorRefCount = 0;
                if (job.temporalConsistency && sheetIdx > 0) {
                    if (!anchorPng.empty()) {
                        uploads.push_back(net::UploadPart{"anchor_first", anchorPng});
                        ++anchorRefCount;
                    }
                    if (!lastSheetTailPng.empty() && lastSheetTailPng != anchorPng) {
                        uploads.push_back(net::UploadPart{"anchor_prev", lastSheetTailPng});
                        ++anchorRefCount;
                    }
                }

                SpriteSheetReplacePromptSpec spSpec;
                spSpec.cols = layout.cols;
                spSpec.rows = layout.rows;
                spSpec.activeCells = layout.activeCells;
                spSpec.sheetIndex = sheetIdx;
                spSpec.totalSheets = totalSheets;
                spSpec.styleCount = job.stylePaths.size();
                spSpec.anchorRefCount = anchorRefCount;
                spSpec.preserveText = job.preserveText;
                spSpec.userInstruction = job.instruction;
                std::string promptText = buildSpriteSheetReplacePrompt(spSpec);

                nlohmann::json hookCtx{
                    {"mode", "replace_sprite_sheet"},
                    {"source", base::wideToUtf8(job.sourcePath.wstring())},
                    {"character", base::wideToUtf8(job.characterPath.wstring())},
                    {"output", base::wideToUtf8(destOutput.wstring())},
                    {"sheet_index", sheetIdx},
                    {"sheet_count", totalSheets},
                    {"cell_count", sheetCellCount},
                    {"copy_index", copyIndex},
                    {"instruction", job.instruction}
                };
                if (plugins) {
                    promptText = plugins->transformPrompt(hookCtx, std::move(promptText));
                }

                net::ProviderConfig sheetProvider = job.provider;
                sheetProvider.size = media::resolveAutoSizeForAspect(
                    job.provider.size, layout.canvasWidth, layout.canvasHeight, isLocal);

                if (report) {
                    report(ReplaceProgress{
                        completedCount, uniqueCount, copyIndex, job.copyCount, slotStart, -1,
                        "拼图合并模式：正在一次转换第 " + std::to_string(sheetIdx + 1) + " / " +
                        std::to_string(totalSheets) + " 页（" + std::to_string(layout.cols) + "x" +
                        std::to_string(layout.rows) + " 共 " + std::to_string(sheetCellCount) + " 帧）…",
                        nullptr});
                }

                media::Image sheetOut = apiClient.editImage(
                    sheetProvider,
                    promptText,
                    uploads,
                    cancel,
                    [&](const media::Image& partialImg, int partialIdx) {
                        cancel.verify();
                        if (report) {
                            report(ReplaceProgress{
                                completedCount, uniqueCount, copyIndex, job.copyCount, slotStart, partialIdx,
                                "收到精灵图流式局部预览 " + std::to_string(partialIdx + 1),
                                std::make_shared<media::Image>(media::limitImageEdge(partialImg, 1024))
                            });
                        }
                    });

                cancel.verify();
                auto sliced = media::sliceSpriteSheet(sheetOut, layout, refOrigImg.width, refOrigImg.height);
                for (int k = 0; k < sheetCellCount; ++k) {
                    int u = slotStart + k;
                    uniqueResults[static_cast<size_t>(u)] = std::move(sliced[static_cast<size_t>(k)]);
                    if (job.allowResume) {
                        int logicalIdx = dedupPlan.uniqueIndices[static_cast<size_t>(u)];
                        std::wostringstream frameFile;
                        frameFile << L"frame_" << std::setw(5) << std::setfill(L'0') << logicalIdx << L".png";
                        media::savePngFile(cacheDir / frameFile.str(), uniqueResults[static_cast<size_t>(u)]);
                    }
                }
            } else if (report) {
                report(ReplaceProgress{
                    completedCount, uniqueCount, copyIndex, job.copyCount, slotStart, -1,
                    "已恢复精灵图第 " + std::to_string(sheetIdx + 1) + " 页断点缓存", nullptr
                });
            }

            if (sheetIdx == 0 && !uniqueResults[0].empty()) {
                anchorPng = media::encodePng(media::limitImageEdge(uniqueResults[0], 1024));
            }
            if (slotEnd > slotStart && !uniqueResults[static_cast<size_t>(slotEnd - 1)].empty()) {
                lastSheetTailPng = media::encodePng(media::limitImageEdge(uniqueResults[static_cast<size_t>(slotEnd - 1)], 1024));
            }
            completedCount += sheetCellCount;
            if (report) {
                report(ReplaceProgress{
                    completedCount, uniqueCount, copyIndex, job.copyCount, slotEnd - 1, -1,
                    "已完成精灵图切分 " + std::to_string(completedCount) + " / " + std::to_string(uniqueCount) + " 关键帧",
                    std::make_shared<media::Image>(media::limitImageEdge(uniqueResults[static_cast<size_t>(slotEnd - 1)], 1024))
                });
            }
        }
    } else {
        std::vector<int> schedule = computeMidpointFrameSchedule(
            uniqueCount, sourceAnim.animated && job.temporalConsistency);
        if (sourceAnim.animated && job.temporalConsistency && uniqueCount > 2 && report) {
            report(ReplaceProgress{0, uniqueCount, copyIndex, job.copyCount, -1, -1,
                                   "多帧连贯模式：优先生成首尾与关键帧，再插值中间帧", nullptr});
        }

        for (int uniqueSlot : schedule) {
            cancel.verify();
            int frameIdx = dedupPlan.uniqueIndices[static_cast<size_t>(uniqueSlot)];
            int srcIdx = frameIdx * stride;
            const auto& origFrameImg = sourceAnim.frames[static_cast<size_t>(srcIdx)].image;

            std::wostringstream frameFile;
            frameFile << L"frame_" << std::setw(5) << std::setfill(L'0') << frameIdx << L".png";
            fs::path cachedFramePath = cacheDir / frameFile.str();

            media::Image frameResult;
            if (job.allowResume) {
                std::error_code ec;
                if (fs::exists(cachedFramePath, ec)) {
                    try {
                        media::Image cached = media::decodeFirstFrame(cachedFramePath);
                        if (!cached.empty() &&
                            (!sourceAnim.animated || (cached.width == origFrameImg.width && cached.height == origFrameImg.height))) {
                            frameResult = std::move(cached);
                        }
                    } catch (...) {
                        frameResult = {};
                    }
                }
            }

            if (frameResult.empty()) {
                std::vector<net::UploadPart> uploads;
                uploads.push_back(net::UploadPart{"source", media::encodePng(preparedInputs[static_cast<size_t>(frameIdx)].image)});
                uploads.insert(uploads.end(), staticRefs.begin(), staticRefs.end());

                bool useAnchor = sourceAnim.animated && job.temporalConsistency && !anchorPng.empty() && uniqueSlot != 0;
                std::vector<int> neighbors;
                if (sourceAnim.animated && job.temporalConsistency) {
                    int before = 0;
                    for (int i = uniqueSlot - 1; i >= 0 && before < 2; --i) {
                        if (!uniqueResults[static_cast<size_t>(i)].empty()) {
                            neighbors.push_back(i);
                            ++before;
                        }
                    }
                    std::reverse(neighbors.begin(), neighbors.end());
                    int after = 0;
                    for (int i = uniqueSlot + 1; i < uniqueCount && after < 2; ++i) {
                        if (!uniqueResults[static_cast<size_t>(i)].empty()) {
                            neighbors.push_back(i);
                            ++after;
                        }
                    }
                    if (useAnchor) {
                        std::erase(neighbors, 0);
                    }
                    for (int nbIdx : neighbors) {
                        uploads.push_back(net::UploadPart{
                            "temporal",
                            media::encodePng(media::limitImageEdge(uniqueResults[static_cast<size_t>(nbIdx)], 1024))
                        });
                    }
                }
                if (useAnchor) {
                    uploads.push_back(net::UploadPart{"anchor", anchorPng});
                }

                ReplacePromptSpec pSpec;
                pSpec.styleCount = job.stylePaths.size();
                pSpec.preserveText = job.preserveText;
                pSpec.animated = sourceAnim.animated;
                pSpec.frameIndex = uniqueSlot;
                pSpec.totalFrames = uniqueCount;
                pSpec.hasFirstFrameAnchor = useAnchor;
                pSpec.temporalNeighbors = neighbors;
                pSpec.userInstruction = job.instruction;
                std::string promptText = buildCharacterReplacePrompt(pSpec);

                nlohmann::json hookCtx{
                    {"mode", "replace"},
                    {"source", base::wideToUtf8(job.sourcePath.wstring())},
                    {"character", base::wideToUtf8(job.characterPath.wstring())},
                    {"output", base::wideToUtf8(destOutput.wstring())},
                    {"frame_index", frameIdx},
                    {"frame_count", totalOutFrames},
                    {"copy_index", copyIndex},
                    {"instruction", job.instruction}
                };
                if (plugins) {
                    promptText = plugins->transformPrompt(hookCtx, std::move(promptText));
                }

                if (report) {
                    std::string statusMsg = sourceAnim.animated
                        ? ("正在生成第 " + std::to_string(uniqueSlot + 1) + " / " + std::to_string(uniqueCount) + " 关键帧…")
                        : "正在发送图像生成请求…";
                    report(ReplaceProgress{completedCount, uniqueCount, copyIndex, job.copyCount, frameIdx, -1, statusMsg, nullptr});
                }

                frameResult = apiClient.editImage(
                    effectiveProvider,
                    promptText,
                    uploads,
                    cancel,
                    [&](const media::Image& partialImg, int partialIdx) {
                        cancel.verify();
                        if (report) {
                            report(ReplaceProgress{
                                completedCount,
                                uniqueCount,
                                copyIndex,
                                job.copyCount,
                                frameIdx,
                                partialIdx,
                                "收到流式局部预览 " + std::to_string(partialIdx + 1),
                                std::make_shared<media::Image>(media::limitImageEdge(partialImg, 1024))
                            });
                        }
                    });

                cancel.verify();
                // Animated GIFs require uniform frame dimensions; use proportional fit (NEVER non-proportional stretch!).
                // Static single images preserve the model's true proportions and native resolution without distortion.
                if (sourceAnim.animated) {
                    frameResult = media::fitImageToSizeProportional(frameResult, origFrameImg.width, origFrameImg.height);
                }
                if (job.allowResume) {
                    media::savePngFile(cachedFramePath, frameResult);
                }
            } else if (report) {
                report(ReplaceProgress{
                    completedCount, uniqueCount, copyIndex, job.copyCount, frameIdx, -1,
                    "已恢复断点缓存帧 " + std::to_string(frameIdx + 1), nullptr
                });
            }

            if (uniqueSlot == 0 && sourceAnim.animated && job.temporalConsistency) {
                anchorPng = media::encodePng(media::limitImageEdge(frameResult, 1024));
            }
            uniqueResults[static_cast<size_t>(uniqueSlot)] = std::move(frameResult);
            ++completedCount;

            if (report) {
                report(ReplaceProgress{
                    completedCount,
                    uniqueCount,
                    copyIndex,
                    job.copyCount,
                    frameIdx,
                    -1,
                    sourceAnim.animated
                        ? ("已完成 " + std::to_string(completedCount) + " / " + std::to_string(uniqueCount) + " 关键帧")
                        : "图像生成完成",
                    std::make_shared<media::Image>(media::limitImageEdge(uniqueResults[static_cast<size_t>(uniqueSlot)], 1024))
                });
            }
        }
    }

    // Reconstruct full frame timeline by mapping each logical frame to its converted unique keyframe
    std::vector<media::Frame> generated(static_cast<size_t>(totalOutFrames));
    for (int fIdx = 0; fIdx < totalOutFrames; ++fIdx) {
        int srcIdx = fIdx * stride;
        uint64_t mergedDelay = 0;
        for (int s = srcIdx; s < std::min(srcIdx + stride, srcFrameCount); ++s) {
            mergedDelay += sourceAnim.frames[static_cast<size_t>(s)].delayMs;
        }
        if (mergedDelay > std::numeric_limits<uint32_t>::max()) {
            throw Error("动画帧延迟时长溢出");
        }
        int slot = dedupPlan.frameToUniqueSlot[static_cast<size_t>(fIdx)];
        generated[static_cast<size_t>(fIdx)] = media::Frame{
            uniqueResults[static_cast<size_t>(slot)],
            static_cast<uint32_t>(mergedDelay)
        };
    }

    cancel.verify();
    // Batch post-process ALL generated frames in ONE call (enables single-process Waifu2x batch upscale!)
    // Never discard the already-generated image if a post-processor fails: preserve and save the prior step's product!
    std::string postProcessWarning;
    if (plugins) {
        nlohmann::json outCtx{
            {"mode", "replace"},
            {"output", base::wideToUtf8(destOutput.wstring())},
            {"animated", sourceAnim.animated}
        };
        plugins->tryProcessFramesBatch("output", outCtx, generated, cancel, postProcessWarning);
    }

    cancel.verify();
    if (report) {
        report(ReplaceProgress{totalOutFrames, totalOutFrames, copyIndex, job.copyCount, -1, -1, "正在写入输出文件…", nullptr});
    }
    if (sourceAnim.animated) {
        media::saveGifFile(destOutput, generated, sourceAnim.loopCount);
    } else {
        media::savePngFile(destOutput, generated.front().image);
    }
    if (!postProcessWarning.empty() && report) {
        report(ReplaceProgress{
            totalOutFrames,
            totalOutFrames,
            copyIndex,
            job.copyCount,
            -1,
            -1,
            "后处理失败，已保留并保存前一步生成结果：" + postProcessWarning,
            std::make_shared<media::Image>(media::limitImageEdge(generated.front().image, 1024))
        });
    }

    // Clean up resume cache directory automatically upon successful completion!
    if (job.allowResume) {
        std::error_code ec;
        fs::remove_all(cacheDir, ec);
    }
    (void)sourceRawBytes;
}

} // namespace

std::vector<fs::path> runCharacterReplaceJob(
    const ReplaceTaskConfig& job,
    net::OpenAiImageClient& apiClient,
    const PluginHost* plugins,
    net::CancelToken& cancel,
    const ReplaceProgressFn& onProgress) {
    cancel.verify();
    if (job.frameStride < 1 || job.frameStride > 600 || job.maxFrames < 0 || job.maxFrames > 600) {
        throw Error("无效的 GIF 抽帧参数");
    }
    if (job.stylePaths.size() > 8) {
        throw Error("最多支持 8 张附加画风参考图");
    }
    if (job.sourcePath.empty() || !fs::is_regular_file(job.sourcePath)) {
        throw Error("源表情图片文件不存在");
    }
    if (job.characterPath.empty() || !fs::is_regular_file(job.characterPath)) {
        throw Error("人物参考图文件不存在");
    }
    job.characterCrop.validate("人物参考图裁剪框");

    std::vector<fs::path> outputPaths = resolveCopyOutputPaths(job.outputPath, job.copyCount);
    std::vector<fs::path> allInputs{job.sourcePath, job.characterPath};
    for (const auto& sp : job.stylePaths) {
        if (sp.empty() || !fs::is_regular_file(sp)) {
            throw Error("附加画风参考图不存在：" + base::wideToUtf8(sp.wstring()));
        }
        allInputs.push_back(sp);
    }

    for (const auto& outPath : outputPaths) {
        for (const auto& inPath : allInputs) {
            if (base::isSameFilePath(outPath, inPath)) {
                throw Error("输出文件路径不能覆盖输入原图或参考图");
            }
        }
    }

    if (onProgress) {
        onProgress(ReplaceProgress{0, 0, 0, job.copyCount, -1, -1, "正在读取源素材与参考图…", nullptr});
    }

    // Read source file ONCE for SHA-256 + decode!
    base::Bytes sourceRaw = base::readFileBytes(job.sourcePath);
    std::string sourceDigest = base::sha256Hex(sourceRaw);
    media::Animation sourceAnim = media::decodeAnimation(job.sourcePath);

    // Prepare identity & style references ONCE outside BOTH copy loop and frame loop!
    std::vector<media::Frame> refFrames;
    refFrames.reserve(1 + job.stylePaths.size());
    media::Image croppedIdentity = media::limitImageEdge(
        media::cropImage(media::decodeFirstFrame(job.characterPath), job.characterCrop), 2048);
    refFrames.push_back(media::Frame{std::move(croppedIdentity), 100});
    for (const auto& sp : job.stylePaths) {
        refFrames.push_back(media::Frame{media::limitImageEdge(media::decodeFirstFrame(sp), 2048), 100});
    }

    if (plugins) {
        nlohmann::json refCtx{{"role", "reference_images"}};
        plugins->processFramesBatch("input", refCtx, refFrames, cancel);
    }

    std::vector<net::UploadPart> staticRefs;
    staticRefs.reserve(refFrames.size());
    base::Bytes idPng = media::encodePng(refFrames[0].image);
    std::string identityDigest = base::sha256Hex(idPng);
    staticRefs.push_back(net::UploadPart{"identity", std::move(idPng)});

    std::vector<std::string> styleDigests;
    for (size_t i = 1; i < refFrames.size(); ++i) {
        base::Bytes stPng = media::encodePng(refFrames[i].image);
        styleDigests.push_back(base::sha256Hex(stPng));
        staticRefs.push_back(net::UploadPart{"style", std::move(stPng)});
    }

    for (int copyIdx = 0; copyIdx < job.copyCount; ++copyIdx) {
        cancel.verify();
        runSingleReplaceCopy(
            job,
            outputPaths[static_cast<size_t>(copyIdx)],
            copyIdx,
            sourceRaw,
            sourceDigest,
            sourceAnim,
            staticRefs,
            identityDigest,
            styleDigests,
            apiClient,
            plugins,
            cancel,
            onProgress);
    }
    return outputPaths;
}

std::vector<fs::path> runMultiSourceComposeJob(
    const MultiSourceComposeTaskConfig& job,
    net::OpenAiImageClient& apiClient,
    const PluginHost* plugins,
    net::CancelToken& cancel,
    const ReplaceProgressFn& onProgress) {
    cancel.verify();
    if (job.sources.size() < 2) {
        throw Error("多图共同参考生成需要至少 2 张输入图片");
    }
    if (job.stylePaths.size() > 8) {
        throw Error("最多支持 8 张附加画风参考图");
    }

    std::vector<fs::path> allInputs;
    allInputs.reserve(job.sources.size() + 1 + job.stylePaths.size());
    for (const auto& s : job.sources) {
        if (s.path.empty() || !fs::is_regular_file(s.path)) {
            throw Error("输入参考图不存在：" + base::wideToUtf8(s.path.wstring()));
        }
        allInputs.push_back(s.path);
    }
    const bool hasChar = !job.characterPath.empty();
    if (hasChar) {
        if (!fs::is_regular_file(job.characterPath)) {
            throw Error("人物参考图文件不存在");
        }
        job.characterCrop.validate("人物参考图裁剪框");
        allInputs.push_back(job.characterPath);
    }
    for (const auto& sp : job.stylePaths) {
        if (sp.empty() || !fs::is_regular_file(sp)) {
            throw Error("附加画风参考图不存在：" + base::wideToUtf8(sp.wstring()));
        }
        allInputs.push_back(sp);
    }

    fs::path resolvedBase = job.outputPath;
    if (resolvedBase.empty() || !resolvedBase.has_filename()) {
        throw Error("请指定结果保存文件路径");
    }
    std::wstring ext = resolvedBase.extension().wstring();
    for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
    if (ext != L".png") {
        throw Error("多图共同参考生成的输出文件扩展名必须为 .png");
    }

    std::vector<fs::path> outputPaths = resolveCopyOutputPaths(resolvedBase, job.copyCount);
    for (const auto& outPath : outputPaths) {
        for (const auto& inPath : allInputs) {
            if (base::isSameFilePath(outPath, inPath)) {
                throw Error("输出文件路径不能覆盖输入原图或参考图");
            }
        }
    }

    if (onProgress) {
        onProgress(ReplaceProgress{
            0, job.copyCount, 0, job.copyCount, -1, -1,
            "正在读取 " + std::to_string(job.sources.size()) + " 张共同参考输入图…", nullptr});
    }

    std::vector<media::Frame> preparedInputs;
    preparedInputs.reserve(job.sources.size() + (hasChar ? 1 : 0) + job.stylePaths.size());
    std::vector<std::string> sourceRoles;
    sourceRoles.reserve(job.sources.size());

    for (const auto& s : job.sources) {
        cancel.verify();
        preparedInputs.push_back(media::Frame{media::limitImageEdge(media::decodeFirstFrame(s.path), 2048), 100});
        sourceRoles.push_back(s.rolePrompt);
    }
    if (hasChar) {
        media::Image croppedIdentity = media::limitImageEdge(
            media::cropImage(media::decodeFirstFrame(job.characterPath), job.characterCrop), 2048);
        preparedInputs.push_back(media::Frame{std::move(croppedIdentity), 100});
    }
    for (const auto& sp : job.stylePaths) {
        preparedInputs.push_back(media::Frame{media::limitImageEdge(media::decodeFirstFrame(sp), 2048), 100});
    }

    if (plugins) {
        nlohmann::json refCtx{{"role", "multi_source_inputs"}, {"count", job.sources.size()}};
        plugins->processFramesBatch("input", refCtx, preparedInputs, cancel);
    }

    std::vector<net::UploadPart> uploads;
    uploads.reserve(preparedInputs.size());
    size_t idx = 0;
    for (size_t i = 0; i < job.sources.size(); ++i, ++idx) {
        uploads.push_back(net::UploadPart{"source_" + std::to_string(i + 1), media::encodePng(preparedInputs[idx].image)});
    }
    if (hasChar) {
        uploads.push_back(net::UploadPart{"identity", media::encodePng(preparedInputs[idx].image)});
        ++idx;
    }
    for (size_t i = 0; i < job.stylePaths.size(); ++i, ++idx) {
        uploads.push_back(net::UploadPart{"style", media::encodePng(preparedInputs[idx].image)});
    }

    MultiSourcePromptSpec pSpec;
    pSpec.sourceRoles = sourceRoles;
    pSpec.hasCharacterRef = hasChar;
    pSpec.styleCount = job.stylePaths.size();
    pSpec.preserveText = job.preserveText;
    pSpec.userInstruction = job.instruction;
    std::string basePrompt = buildMultiSourceComposePrompt(pSpec);
    net::ProviderConfig effectiveProvider = job.provider;
    if (!preparedInputs.empty()) {
        effectiveProvider.size = media::resolveAutoSizeForAspect(
            job.provider.size,
            preparedInputs.front().image.width,
            preparedInputs.front().image.height,
            isLocalInferenceTarget(job.provider, plugins));
    }

    for (int copyIdx = 0; copyIdx < job.copyCount; ++copyIdx) {
        cancel.verify();
        const fs::path& destOut = outputPaths[static_cast<size_t>(copyIdx)];
        std::string promptText = basePrompt;

        if (plugins) {
            nlohmann::json hookCtx{
                {"mode", "multi_source_compose"},
                {"source_count", job.sources.size()},
                {"output", base::wideToUtf8(destOut.wstring())},
                {"copy_index", copyIdx},
                {"instruction", job.instruction}
            };
            promptText = plugins->transformPrompt(hookCtx, std::move(promptText));
        }

        if (onProgress) {
            onProgress(ReplaceProgress{
                copyIdx, job.copyCount, copyIdx, job.copyCount, 0, -1,
                "正在基于 " + std::to_string(job.sources.size()) + " 张输入图共同参考生成图像（第 " +
                std::to_string(copyIdx + 1) + "/" + std::to_string(job.copyCount) + " 份）…", nullptr});
        }

        media::Image result = apiClient.editImage(
            effectiveProvider,
            promptText,
            uploads,
            cancel,
            [&](const media::Image& partialImg, int partialIdx) {
                cancel.verify();
                if (onProgress) {
                    onProgress(ReplaceProgress{
                        copyIdx, job.copyCount, copyIdx, job.copyCount, 0, partialIdx,
                        "收到流式局部预览 " + std::to_string(partialIdx + 1),
                        std::make_shared<media::Image>(media::limitImageEdge(partialImg, 1024))
                    });
                }
            });

        cancel.verify();
        std::vector<media::Frame> outFrames{media::Frame{std::move(result), 100}};
        std::string postProcessWarning;
        if (plugins) {
            nlohmann::json outCtx{
                {"mode", "multi_source_compose"},
                {"output", base::wideToUtf8(destOut.wstring())},
                {"animated", false}
            };
            plugins->tryProcessFramesBatch("output", outCtx, outFrames, cancel, postProcessWarning);
        }

        cancel.verify();
        media::savePngFile(destOut, outFrames.front().image);
        if (onProgress) {
            onProgress(ReplaceProgress{
                copyIdx + 1, job.copyCount, copyIdx, job.copyCount, 0, -1,
                postProcessWarning.empty()
                    ? "多图共同参考图像生成完成"
                    : ("后处理失败，已保留并保存前一步生成结果：" + postProcessWarning),
                std::make_shared<media::Image>(media::limitImageEdge(outFrames.front().image, 1024))
            });
        }
    }

    return outputPaths;
}

} // namespace meme::core
