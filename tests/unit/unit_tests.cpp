#include "base/app_paths.hpp"
#include "base/crypto.hpp"
#include "base/error.hpp"
#include "base/fs_io.hpp"
#include "base/json_io.hpp"
#include "base/managed_process.hpp"
#include "base/utf8.hpp"
#include "core/config_store.hpp"
#include "core/plugin_host.hpp"
#include "core/prompt_builder.hpp"
#include "core/replace_engine.hpp"
#include "media/image_ops.hpp"
#include "media/wic_codec.hpp"
#include "net/endpoint.hpp"
#include "net/openai_client.hpp"
#include "net/redactor.hpp"
#include "net/winhttp_pool.hpp"
#include "memestudio_engine.h"

#include <windows.h>
#include <objbase.h>
#include <cstdio>
#include <cstring>
#include <iostream>

namespace {

int g_passed = 0;
int g_failed = 0;

void expectTrue(bool cond, const char* expr, int line) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] Line " << line << ": " << expr << "\n";
    }
}

#define EXPECT(expr) expectTrue((expr), #expr, __LINE__)

void testUtf8AndStrictErrorHandling() {
    using namespace meme;
    // Valid round-trip including Chinese & emoji surrogate pairs
    std::string orig = "表情重绘 MemeStudio 😀";
    std::wstring wide = base::utf8ToWideStrict(orig);
    EXPECT(base::wideToUtf8(wide) == orig);

    // BUG-03 Regression check: Invalid UTF-8 MUST throw Error, NEVER return fake sentinel filename!
    std::string badUtf8 = "\xFF\xFE\xC0\xAF";
    bool threw = false;
    try {
        (void)base::utf8ToWideStrict(badUtf8);
    } catch (const Error&) {
        threw = true;
    }
    EXPECT(threw);

    // BUG-15 Regression check: Lossy log decoder MUST NOT return empty string when 1 bad byte appears!
    std::string mixedLog = "Server started OK \xB9\xFA EndOfLog";
    std::wstring lossy = base::utf8ToWideLossy(mixedLog);
    EXPECT(!lossy.empty());
    EXPECT(base::wideToUtf8(lossy).find("Server started OK") != std::string::npos);
}

void testCryptoBase64DpapiAndAtomicIo(const std::filesystem::path& sandbox) {
    using namespace meme;
    // BUG-21 Regression check: Empty base64 encode/decode must return empty cleanly without throwing
    EXPECT(base::base64Encode({}).empty());
    EXPECT(base::base64Decode("").empty());

    std::string sample = "MemeStudio-2026-Payload";
    base::Bytes raw(sample.begin(), sample.end());
    std::string b64 = base::base64Encode(raw);
    EXPECT(base::base64Decode(b64) == raw);
    EXPECT(base::base64Decode("data:image/png;base64," + b64) == raw);

    // SHA-256 known test vector ("abc")
    EXPECT(base::sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // DPAPI + SecureString round-trip
    std::string cipher = base::dpapiProtect("sk-secret-key-12345");
    auto unlocked = base::dpapiUnprotect(cipher);
    EXPECT(unlocked.view() == "sk-secret-key-12345");
    unlocked.clear();
    EXPECT(unlocked.empty());

    // Atomic file write & path equivalence
    auto f1 = sandbox / L"atomic_test.txt";
    base::writeTextAtomic(f1, "hello-atomic");
    auto readBack = base::readFileBytes(f1);
    EXPECT(std::string(readBack.begin(), readBack.end()) == "hello-atomic");
    EXPECT(base::isSameFilePath(f1, sandbox / L"." / L"ATOMIC_TEST.TXT"));
}

void testMediaGifDisposalAndQuantizer(const std::filesystem::path& sandbox) {
    using namespace meme;
    // BUG-11 Regression check: cropImage on empty image must throw Error cleanly (no UINT_MAX underflow!)
    media::Image emptyImg;
    bool cropThrew = false;
    try {
        (void)media::cropImage(emptyImg, media::NormalizedRect{0.1, 0.1, 0.5, 0.5});
    } catch (const Error&) {
        cropThrew = true;
    }
    EXPECT(cropThrew);

    // Create a 3-frame animated GIF with transparent + solid pixels, verify round-trip & metadata fast probe
    std::vector<media::Frame> frames;
    for (int f = 0; f < 3; ++f) {
        media::Image img = media::allocateImage(32, 32);
        for (uint32_t y = 0; y < 32; ++y) {
            for (uint32_t x = 0; x < 32; ++x) {
                uint8_t* px = img.pixels.data() + (size_t(y) * 32 + x) * 4;
                if (x < 8 && y < 8) {
                    px[0] = px[1] = px[2] = px[3] = 0; // Transparent corner
                } else if (int(x) >= f * 6 && int(x) < f * 6 + 8) {
                    px[0] = 20; px[1] = 180; px[2] = 240; px[3] = 255; // Moving sprite
                } else {
                    px[0] = 220; px[1] = 220; px[2] = 220; px[3] = 255; // Static background
                }
            }
        }
        frames.push_back(media::Frame{std::move(img), 90});
    }

    auto gifPath = sandbox / L"roundtrip.gif";
    media::saveGifFile(gifPath, frames, uint16_t(2));

    // Fast header-only metadata probe (BUG-19 fix)
    auto meta = media::probeMediaMetadata(gifPath);
    EXPECT(meta.animated);
    EXPECT(meta.width == 32 && meta.height == 32);
    EXPECT(meta.frameCount == 3);
    EXPECT(meta.loopCount.has_value() && *meta.loopCount == 2);

    // Full decode & verify transparent corner stays transparent and static background stays consistent
    auto decoded = media::decodeAnimation(gifPath);
    EXPECT(decoded.frames.size() == 3);
    EXPECT(decoded.frames[1].image.pixels[3] == 0); // Transparent corner preserved

    // Region preservation test
    media::Image orig = media::allocateImage(20, 20);
    std::fill(orig.pixels.begin(), orig.pixels.end(), uint8_t(10));
    media::Image edited = media::allocateImage(20, 20);
    std::fill(edited.pixels.begin(), edited.pixels.end(), uint8_t(200));
    media::Image composited = media::preserveRegionOutside(orig, edited, media::NormalizedRect{0.25, 0.25, 0.5, 0.5});
    EXPECT(composited.pixels[0] == 10);
    EXPECT(composited.pixels[(10 * 20 + 10) * 4] == 200);

    // Proportional aspect-preserving fit (must center-crop rather than stretch non-proportionally!)
    // Create a 100x100 square with red top/bottom bars (rows 0..19 and 80..99) and green center band (rows 20..79).
    // Fitting into 160x80 (2:1) must crop top/bottom symmetrically -> resulting image is 160x80 and purely green!
    media::Image sq = media::allocateImage(100, 100);
    for (uint32_t y = 0; y < 100; ++y) {
        bool isBar = (y < 20 || y >= 80);
        for (uint32_t x = 0; x < 100; ++x) {
            uint8_t* p = sq.pixels.data() + (size_t(y) * 100 + x) * 4;
            p[0] = 0;
            p[1] = isBar ? 0 : 240;
            p[2] = isBar ? 240 : 0;
            p[3] = 255;
        }
    }
    media::Image fitted = media::fitImageToSizeProportional(sq, 160, 80);
    EXPECT(fitted.width == 160 && fitted.height == 80);
    // Top-center pixel (80, 0) must come from green band (cropped out the red top bar!)
    const uint8_t* topMid = fitted.pixels.data() + (0 * 160 + 80) * 4;
    EXPECT(topMid[1] > 200 && topMid[2] < 40);

    // Auto size matching by source aspect ratio (local exact 32px-aligned vs cloud standard presets)
    std::string local16x9 = media::resolveAutoSizeForAspect("auto", 1920, 1080, true);
    EXPECT(local16x9 == "1376x768");
    std::string local9x16 = media::resolveAutoSizeForAspect("", 1080, 1920, true);
    EXPECT(local9x16 == "768x1376");
    std::string localSquare = media::resolveAutoSizeForAspect("auto", 600, 600, true);
    EXPECT(localSquare == "1024x1024");
    EXPECT(media::resolveAutoSizeForAspect("auto", 1920, 1080, false) == "1536x1024");
    EXPECT(media::resolveAutoSizeForAspect("auto", 1080, 1920, false) == "1024x1536");
    EXPECT(media::resolveAutoSizeForAspect("auto", 800, 800, false) == "1024x1024");
    EXPECT(media::resolveAutoSizeForAspect("768x512", 1920, 1080, true) == "768x512");

    // End-to-end core engine check: non-square 160x90 replace job auto-matches size to 1376x768 on local endpoint
    // and preserves generated aspect ratio (no forced non-proportional stretching back to 160x90!)
    {
        auto srcPath = sandbox / L"wide_source.png";
        auto charPath = sandbox / L"char_ref.png";
        auto outPath = sandbox / L"wide_out.png";
        media::savePngFile(srcPath, media::allocateImage(160, 90));
        media::savePngFile(charPath, media::allocateImage(64, 64));

        std::string capturedSize;
        net::WinHttpPool pool;
        net::OpenAiImageClient mockClient(pool, [&](
            std::string_view,
            const net::ProviderConfig& prov,
            const nlohmann::json&,
            std::span<const net::UploadPart>,
            net::CancelToken&,
            const net::ImagePreviewFn&,
            base::Bytes& outResp) -> bool {
            capturedSize = prov.size;
            outResp = media::encodePng(media::allocateImage(640, 360));
            return true;
        });

        core::ReplaceTaskConfig cfg;
        cfg.provider.baseUrl = "http://127.0.0.1:18191/v1";
        cfg.provider.apiKey = "sk-test";
        cfg.provider.model = "local-model";
        cfg.provider.size = "auto";
        cfg.sourcePath = srcPath;
        cfg.characterPath = charPath;
        cfg.outputPath = outPath;
        cfg.allowResume = false;

        net::CancelToken cancel;
        auto outs = core::runCharacterReplaceJob(cfg, mockClient, nullptr, cancel);
        EXPECT(outs.size() == 1);
        EXPECT(capturedSize == "1376x768");
        auto outMeta = media::probeMediaMetadata(outPath);
        EXPECT(outMeta.width == 640 && outMeta.height == 360);
    }

    // GIF optimization unit + E2E check:
    // 1) Sprite sheet compose + scaled return + proportional slice preserves every cell accurately with zero bleed
    // 2) Near-duplicate frame deduplication merges identical hold frames
    // 3) 6-frame GIF with 2 duplicate frames converts in ONE single API call when gifSpriteSheet=true!
    {
        std::vector<media::Image> cells;
        const uint8_t colors[6][3] = {
            {240, 20, 20}, {20, 240, 20}, {20, 20, 240},
            {240, 240, 20}, {240, 20, 240}, {20, 240, 240}
        };
        for (int i = 0; i < 6; ++i) {
            media::Image img = media::allocateImage(120, 80);
            for (size_t p = 0; p < img.pixels.size(); p += 4) {
                img.pixels[p + 0] = colors[i][0];
                img.pixels[p + 1] = colors[i][1];
                img.pixels[p + 2] = colors[i][2];
                img.pixels[p + 3] = 255;
            }
            cells.push_back(std::move(img));
        }
        auto layout = media::computeSpriteSheetLayout(6, 120, 80, 1536);
        EXPECT(layout.cols * layout.rows >= 6);
        media::Image sheet = media::composeSpriteSheet(cells, layout);
        EXPECT(sheet.width == layout.canvasWidth && sheet.height == layout.canvasHeight);

        // Simulate model returning a slightly different uniform scale of the sheet
        media::Image scaledSheet = media::resizeImage(sheet, (sheet.width * 3) / 4, (sheet.height * 3) / 4);
        auto sliced = media::sliceSpriteSheet(scaledSheet, layout, 120, 80);
        EXPECT(sliced.size() == 6);
        for (int i = 0; i < 6; ++i) {
            EXPECT(sliced[static_cast<size_t>(i)].width == 120 && sliced[static_cast<size_t>(i)].height == 80);
            const uint8_t* mid = sliced[static_cast<size_t>(i)].pixels.data() + (40 * 120 + 60) * 4;
            EXPECT(std::abs(int(mid[0]) - int(colors[i][0])) < 10);
            EXPECT(std::abs(int(mid[1]) - int(colors[i][1])) < 10);
            EXPECT(std::abs(int(mid[2]) - int(colors[i][2])) < 10);
        }

        // Build 6-frame GIF where frames 0==1 and 2==3 (only 4 unique keyframes!)
        std::vector<media::Frame> gifFrames;
        gifFrames.push_back(media::Frame{cells[0], 80});
        gifFrames.push_back(media::Frame{cells[0], 80}); // duplicate of 0
        gifFrames.push_back(media::Frame{cells[1], 100});
        gifFrames.push_back(media::Frame{cells[1], 100}); // duplicate of 2
        gifFrames.push_back(media::Frame{cells[2], 90});
        gifFrames.push_back(media::Frame{cells[3], 90});

        auto dedup = media::deduplicateNearIdenticalFrames(gifFrames);
        EXPECT(dedup.uniqueIndices.size() == 4);
        EXPECT(dedup.frameToUniqueSlot[0] == dedup.frameToUniqueSlot[1]);
        EXPECT(dedup.frameToUniqueSlot[2] == dedup.frameToUniqueSlot[3]);

        auto gifInPath = sandbox / L"sprite_src.gif";
        auto charPath = sandbox / L"sprite_char.png";
        auto gifOutPath = sandbox / L"sprite_out.gif";
        media::saveGifFile(gifInPath, gifFrames, uint16_t(0));
        media::savePngFile(charPath, cells[4]);

        int apiCalls = 0;
        std::string capturedPrompt;
        net::WinHttpPool pool;
        net::OpenAiImageClient mockClient(pool, [&](
            std::string_view,
            const net::ProviderConfig&,
            const nlohmann::json& reqMeta,
            std::span<const net::UploadPart> uploads,
            net::CancelToken&,
            const net::ImagePreviewFn&,
            base::Bytes& outResp) -> bool {
            ++apiCalls;
            capturedPrompt = reqMeta.value("prompt", std::string());
            // Echo back the uploaded sprite sheet directly!
            outResp = uploads.front().pngBytes;
            return true;
        });

        core::ReplaceTaskConfig cfg;
        cfg.provider.baseUrl = "http://127.0.0.1:18191/v1";
        cfg.provider.apiKey = "sk-test";
        cfg.provider.model = "local-model";
        cfg.provider.size = "auto";
        cfg.sourcePath = gifInPath;
        cfg.characterPath = charPath;
        cfg.outputPath = gifOutPath;
        cfg.gifSpriteSheet = true;
        cfg.gifSheetMaxCells = 9;
        cfg.gifDedupFrames = true;
        cfg.allowResume = false;

        net::CancelToken cancel;
        auto outs = core::runCharacterReplaceJob(cfg, mockClient, nullptr, cancel);
        EXPECT(outs.size() == 1);
        EXPECT(apiCalls == 1); // 6-frame GIF converted in ONE single API call!
        EXPECT(capturedPrompt.find("sprite-sheet grid") != std::string::npos);
        auto outMeta = media::probeMediaMetadata(gifOutPath);
        EXPECT(outMeta.animated && outMeta.frameCount == 6 && outMeta.width == 120 && outMeta.height == 80);
    }
}

void testNetEndpointsRedactorAndSse() {
    using namespace meme;
    // Endpoint resolution & loopback policy
    EXPECT(net::resolveOpenAiUrl("https://api.openai.com/v1/", net::EndpointKind::ImageEdits) ==
           "https://api.openai.com/v1/images/edits");
    EXPECT(net::resolveOpenAiUrl("http://127.0.0.2:8189/v1/images/generations?foo=1", net::EndpointKind::ImageEdits) ==
           "http://127.0.0.2:8189/v1/images/edits?foo=1");
    EXPECT(net::resolveOpenAiUrl("http://localhost:8080/v1", net::EndpointKind::Models) ==
           "http://localhost:8080/v1/models");

    bool insecureRejected = false;
    try {
        (void)net::resolveOpenAiUrl("http://example.com/v1", net::EndpointKind::Models);
    } catch (const Error&) {
        insecureRejected = true;
    }
    EXPECT(insecureRejected);

    // BUG-12 Regression check: Short secret ("id") MUST NOT corrupt JSON object keys!
    nlohmann::json rawReport{
        {"id", "req_123"},
        {"detail", "Bearer id failed"},
        {"nested", {{"key_echo", "id"}}}
    };
    std::vector<std::string> secrets{"id"};
    nlohmann::json safeReport = net::redactJsonSecrets(rawReport, secrets);
    EXPECT(safeReport.contains("id"));
    EXPECT(safeReport["detail"] == "Bearer [REDACTED] failed");
    EXPECT(safeReport["nested"]["key_echo"] == "[REDACTED]");

    // UTF-8 safe codepoint boundary truncation (must not slice 3-byte Chinese chars)
    std::string cn = "错误详情一二三四五六七八九十";
    std::string trunc = net::redactAndTruncateUtf8(cn, {}, 5);
    EXPECT(!base::utf8ToWideStrict(trunc).empty());

    // SSE chunked parser (BOM + split CRLF + multi-chunk)
    std::vector<net::SseEvent> events;
    net::SseParser parser([&](const net::SseEvent& ev) { events.push_back(ev); });
    parser.feed("\xEF\xBB\xBF: comment\r");
    parser.feed("\nevent: image_edit.partial_image\r\ndata: {\"partial\":1}\r\n\r");
    parser.feed("\ndata: [DONE]\r\n\r\n");
    EXPECT(events.size() == 1);
    EXPECT(events[0].eventType == "image_edit.partial_image");
    EXPECT(events[0].data == "{\"partial\":1}");
    EXPECT(parser.isDone());
}

void testConfigMigrationIniAndFrameSchedule(const std::filesystem::path& sandbox) {
    using namespace meme;
    base::setAppDataRootOverride(sandbox / L"appdata");

    // BUG-05 Regression check: Legacy numeric enum keys migrate cleanly to named schema v2
    nlohmann::json legacy{
        {"106", "https://custom.example.com/v1"},
        {"108", "gpt-image-1"},
        {"114", "2"},
        {"137", "3"}
    };
    auto migrated = core::parseStudioSettingsJson(legacy);
    EXPECT(migrated.provider.baseUrl == "https://custom.example.com/v1");
    EXPECT(migrated.frameStride == 2);
    EXPECT(migrated.copyCount == 3);

    core::saveStudioSettings(migrated);
    auto reloaded = core::loadStudioSettings();
    EXPECT(reloaded.provider.baseUrl == "https://custom.example.com/v1");

    // BUG-13 Regression check: Quoted Windows path with \t and \n in INI is preserved literally,
    // and invalid section types fail validation instead of silently turning into strings!
    std::string iniText =
        "source = \"D:\\temp\\new_meme.png\"\n"
        "stride = 3\n"
        "[crop]\n"
        "x = 0.1\n"
        "y = 0.2\n"
        "width = 0.5\n"
        "height = 0.5\n";
    auto iniJson = core::parseConfigDocument(iniText, true);
    auto taskCfg = core::parseReplaceTaskConfig(iniJson);
    EXPECT(base::wideToUtf8(taskCfg.sourcePath.wstring()) == "D:\\temp\\new_meme.png");
    EXPECT(taskCfg.frameStride == 3);
    EXPECT(std::abs(taskCfg.characterCrop.x - 0.1) < 1e-9);

    auto badIniJson = core::parseConfigDocument("[crop]\nx = not_a_number\n", true);
    bool badCropRejected = false;
    try {
        (void)core::parseReplaceTaskConfig(badIniJson);
    } catch (const Error&) {
        badCropRejected = true;
    }
    EXPECT(badCropRejected);

    // Midpoint temporal schedule for 5 frames -> [0, 4, 2, 1, 3]
    auto sched = core::computeMidpointFrameSchedule(5, true);
    std::vector<int> expected{0, 4, 2, 1, 3};
    EXPECT(sched == expected);

    // Prompt builder grammar check (1 style ref -> singular "Image 3 is a STYLE reference", static -> no "frame 1 of 1")
    core::ReplacePromptSpec ps;
    ps.styleCount = 1;
    ps.animated = false;
    std::string p = core::buildCharacterReplacePrompt(ps);
    EXPECT(p.find("Image 3 is a STYLE reference") != std::string::npos);
    EXPECT(p.find("frame 1 of 1") == std::string::npos);
}

void testRealPluginHostLoadsExternalDll(const std::filesystem::path& sandbox) {
    using namespace meme;
    base::setAppDataRootOverride(sandbox / L"appdata_plugin_host");

    std::filesystem::path externalPluginsRoot = base::defaultPluginsDir();
    if (!std::filesystem::exists(externalPluginsRoot / L"example" / L"example.dll")) {
        externalPluginsRoot =
            base::executableFilePath().parent_path().parent_path().parent_path().parent_path().parent_path() /
            L"MemeStudioPlugins" / L"out" / L"dist" / L"x64" / L"plugins";
    }
    if (!std::filesystem::exists(externalPluginsRoot / L"example" / L"example.dll")) {
        return;
    }

    auto discovered = core::discoverPluginsInDirectory(externalPluginsRoot);
    EXPECT(!discovered.empty());
    bool foundExample = std::any_of(discovered.begin(), discovered.end(), [](const core::PluginManifest& m) {
        return m.id == "memestudio.example" && m.loadError.empty();
    });
    EXPECT(foundExample);

    net::WinHttpPool pool;
    net::CancelToken cancel;
    std::vector<std::string> enabled{"memestudio.example"};
    core::PluginHost host(pool, discovered, enabled, core::SignaturePolicy::Disabled);
    EXPECT(host.loadedCount() == 1);
    EXPECT(host.isLoaded("memestudio.example"));

    std::string outPrompt = host.transformPrompt(nlohmann::json::object(), "Original prompt");
    EXPECT(outPrompt.find("Original prompt") != std::string::npos);
    EXPECT(outPrompt.find("Maintain consistent character identity") != std::string::npos);

    auto statusJson = host.invokeCommand("memestudio.example", "status", nlohmann::json::object(), nullptr, cancel);
    EXPECT(statusJson.value("enabled", false) == true);

    // Verify tryProcessFramesBatch succeeds cleanly on valid plugins without altering frame count
    std::vector<media::Frame> sampleFrames{media::Frame{media::allocateImage(16, 16), 100}};
    std::string warnMsg;
    EXPECT(host.tryProcessFramesBatch("output", nlohmann::json::object(), sampleFrames, cancel, warnMsg) == true);
    EXPECT(warnMsg.empty());
    EXPECT(sampleFrames.size() == 1 && sampleFrames[0].image.width == 16 && sampleFrames[0].image.height == 16);
}

void testEngineCAbiAndMultiSourceNavigation(const std::filesystem::path& sandbox) {
    using namespace meme;
    base::setAppDataRootOverride(sandbox / L"appdata_engine_cabi");

    auto srcDir = sandbox / L"multi_sources";
    std::filesystem::create_directories(srcDir);

    // Create 3 semi-transparent images with distinct colors to verify PARGB32 premultiplied readout & index switching
    auto makeTranslucentImg = [](uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
        media::Image img{4, 4, base::Bytes(4 * 4 * 4)};
        for (size_t i = 0; i < 16; ++i) {
            img.pixels[i * 4 + 0] = b;
            img.pixels[i * 4 + 1] = g;
            img.pixels[i * 4 + 2] = r;
            img.pixels[i * 4 + 3] = a;
        }
        return img;
    };
    media::savePngFile(srcDir / L"01_blue.png",  makeTranslucentImg(200, 0, 0, 128));
    media::savePngFile(srcDir / L"02_green.png", makeTranslucentImg(0, 200, 0, 128));
    media::savePngFile(srcDir / L"03_red.png",   makeTranslucentImg(0, 0, 200, 255));

    MemeEngineSession* session = nullptr;
    MemeEngineBuffer err{};
    EXPECT(meme_session_create(nullptr, nullptr, &session, &err) == 0);
    EXPECT(session != nullptr);
    meme_engine_free_buffer(&err);

    // Import folder -> 3 sources queued, index = 0
    MemeEngineBuffer summaryBuf{};
    std::string pathsJson = nlohmann::json::array({base::wideToUtf8(srcDir.wstring())}).dump();
    EXPECT(meme_session_import_sources(session, pathsJson.c_str(), 0, &summaryBuf, &err) == 0);
    auto summary = nlohmann::json::parse(std::string(reinterpret_cast<char*>(summaryBuf.data), summaryBuf.size));
    meme_engine_free_buffer(&summaryBuf);
    EXPECT(summary.at("count") == 3);
    EXPECT(summary.at("current_index") == 0);

    // Test direct jump (<- [ 3 ] / 3 -> -> 0-based index 2)
    EXPECT(meme_session_select_source_index(session, 2, &summaryBuf, &err) == 0);
    summary = nlohmann::json::parse(std::string(reinterpret_cast<char*>(summaryBuf.data), summaryBuf.size));
    meme_engine_free_buffer(&summaryBuf);
    EXPECT(summary.at("current_index") == 2);

    // Test step wrap-around (+1 from index 2 wraps to index 0!)
    EXPECT(meme_session_step_source_index(session, +1, &summaryBuf, &err) == 0);
    summary = nlohmann::json::parse(std::string(reinterpret_cast<char*>(summaryBuf.data), summaryBuf.size));
    meme_engine_free_buffer(&summaryBuf);
    EXPECT(summary.at("current_index") == 0);
    EXPECT(summary.at("suggested_output").get<std::string>().ends_with("-composed.png"));

    // Test optional per-source role prompt via C ABI
    EXPECT(meme_session_set_source_role_prompt(session, 0, "人物三视参考图", &summaryBuf, &err) == 0);
    meme_engine_free_buffer(&summaryBuf);
    EXPECT(meme_session_set_source_role_prompt(session, 1, "新背景", &summaryBuf, &err) == 0);
    summary = nlohmann::json::parse(std::string(reinterpret_cast<char*>(summaryBuf.data), summaryBuf.size));
    meme_engine_free_buffer(&summaryBuf);
    EXPECT(summary.at("items").at(0).at("role_prompt") == "人物三视参考图");
    EXPECT(summary.at("items").at(1).at("role_prompt") == "新背景");
    EXPECT(summary.at("items").at(2).at("role_prompt") == "");

    // Verify multi-source joint compose prompt builder
    std::vector<std::string> roles{"人物三视参考图", "新背景", ""};
    core::MultiSourcePromptSpec multiSpec;
    multiSpec.sourceRoles = roles;
    multiSpec.hasCharacterRef = true;
    multiSpec.styleCount = 1;
    multiSpec.userInstruction = "Make it lively";
    std::string pMulti = core::buildMultiSourceComposePrompt(multiSpec);
    EXPECT(pMulti.find("Image 1 role/purpose: 人物三视参考图") != std::string::npos);
    EXPECT(pMulti.find("Image 2 role/purpose: 新背景") != std::string::npos);
    EXPECT(pMulti.find("Image 3: general visual reference") != std::string::npos);
    EXPECT(pMulti.find("Image 4 is the primary target character") != std::string::npos);
    EXPECT(pMulti.find("Image 5 is a visual STYLE reference") != std::string::npos);
    EXPECT(pMulti.find("Make it lively") != std::string::npos);

    // Read premultiplied PARGB32 frame for index 0 (B=200, A=128 -> B_premul = (200*128+127)/255 = 100)
    uint32_t fw = 0, fh = 0, delay = 0;
    size_t fcount = 0;
    std::vector<uint8_t> pargb(4 * 4 * 4);
    EXPECT(meme_session_read_frame_pargb32(
        session, MEME_FRAME_SOURCE, 0, &fw, &fh, &delay, &fcount, pargb.data(), 4 * 4, &err) == 0);
    EXPECT(fw == 4 && fh == 4 && fcount == 1);
    EXPECT(pargb[0] == 100 && pargb[1] == 0 && pargb[2] == 0 && pargb[3] == 128);

    // Verify dual-mode retouch prompt builder (PromptEdit vs RegionRedraw) & pixel-exact region lock
    core::RetouchPromptSpec promptModeSpec;
    promptModeSpec.mode = core::RetouchMode::PromptEdit;
    promptModeSpec.userInstruction = "Add sunglasses";
    std::string pEdit = core::buildImageRetouchPrompt(promptModeSpec);
    EXPECT(pEdit.find("normalized rectangle") == std::string::npos);
    EXPECT(pEdit.find("Add sunglasses") != std::string::npos);

    core::RetouchPromptSpec regionModeSpec;
    regionModeSpec.mode = core::RetouchMode::RegionRedraw;
    regionModeSpec.region = {0.25, 0.25, 0.50, 0.50};
    regionModeSpec.userInstruction = "Fix hand";
    std::string pRegion = core::buildImageRetouchPrompt(regionModeSpec);
    EXPECT(pRegion.find("normalized rectangle") != std::string::npos);
    EXPECT(pRegion.find("Fix hand") != std::string::npos);

    meme_session_destroy(session);
}

} // namespace

int wmain() {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::filesystem::path sandbox;

    int exitCode = 0;
    try {
        auto suffix = L"memestudio-unit-" + meme::base::utf8ToWideStrict(meme::base::generateRandomHex(8));
        std::error_code tmpEc;
        sandbox = std::filesystem::temp_directory_path(tmpEc) / suffix;
        if (tmpEc || !std::filesystem::create_directories(sandbox, tmpEc)) {
            sandbox = std::filesystem::current_path() / suffix;
            std::filesystem::create_directories(sandbox);
        }

        testUtf8AndStrictErrorHandling();
        testCryptoBase64DpapiAndAtomicIo(sandbox);
        testMediaGifDisposalAndQuantizer(sandbox);
        testNetEndpointsRedactorAndSse();
        testConfigMigrationIniAndFrameSchedule(sandbox);
        testRealPluginHostLoadsExternalDll(sandbox);
        testEngineCAbiAndMultiSourceNavigation(sandbox);
    } catch (const std::exception& e) {
        std::cerr << "[UNCAUGHT EXCEPTION] " << e.what() << "\n";
        ++g_failed;
    }

    std::error_code ec;
    std::filesystem::remove_all(sandbox, ec);
    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }

    std::cout << "MemeStudioTests summary: " << g_passed << " passed, " << g_failed << " failed.\n";
    exitCode = (g_failed == 0) ? 0 : 1;
    return exitCode;
}
