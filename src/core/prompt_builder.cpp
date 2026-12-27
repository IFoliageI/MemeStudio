#include "core/prompt_builder.hpp"
#include "base/utf8.hpp"
#include <cmath>
#include <cstdio>
#include <utility>

namespace meme::core {

std::vector<int> computeMidpointFrameSchedule(int totalFrames, bool enableConsistency) {
    if (totalFrames <= 0) return {};
    std::vector<int> order;
    order.reserve(static_cast<size_t>(totalFrames));
    if (!enableConsistency || totalFrames <= 2) {
        for (int i = 0; i < totalFrames; ++i) {
            order.push_back(i);
        }
        return order;
    }

    order.push_back(0);
    order.push_back(totalFrames - 1);
    std::vector<std::pair<int, int>> queue{{0, totalFrames - 1}};
    for (size_t idx = 0; idx < queue.size(); ++idx) {
        auto [left, right] = queue[idx];
        if (right - left <= 1) continue;
        int mid = left + (right - left) / 2;
        order.push_back(mid);
        queue.emplace_back(left, mid);
        queue.emplace_back(mid, right);
    }
    return order;
}

std::string buildCharacterReplacePrompt(const ReplacePromptSpec& spec) {
    std::string prompt =
        "Edit image 1 (the source meme) by replacing its main character with the character shown in image 2 "
        "(the identity reference). Preserve image 1's exact pose, facial expression, gesture, camera angle, "
        "composition, props, and background. Adapt the character's face, hairstyle, outfit, colors, and "
        "accessories from image 2 naturally to the source pose without copying image 2's pose or background. ";

    constexpr size_t kStyleStartIdx = 3;
    if (spec.styleCount == 1) {
        prompt += "Image 3 is a STYLE reference only: adopt its linework, shading, and color treatment without "
                  "copying its character, pose, or scene. ";
    } else if (spec.styleCount > 1) {
        prompt += "Images 3 through " + std::to_string(kStyleStartIdx + spec.styleCount - 1) +
                  " are STYLE references only: adopt their linework, shading, and color treatment without "
                  "copying their characters, poses, or scenes. ";
    } else {
        prompt += "Match the visual style of image 1 unless specified otherwise below. ";
    }

    if (spec.preserveText) {
        prompt += "Keep all existing captions, text, and symbols from image 1 legible and in place. ";
    } else {
        prompt += "Remove existing captions and lettering cleanly. ";
    }

    if (spec.animated) {
        for (size_t i = 0; i < spec.temporalNeighbors.size(); ++i) {
            int nb = spec.temporalNeighbors[i];
            prompt += "Image " + std::to_string(kStyleStartIdx + spec.styleCount + i) +
                      " is the already redrawn animation frame " + std::to_string(nb + 1) +
                      (nb < spec.frameIndex ? " before" : " after") + " this frame (distance " +
                      std::to_string(std::abs(nb - spec.frameIndex)) + "). ";
        }
        if (!spec.temporalNeighbors.empty()) {
            prompt += "Use temporal reference frames only to keep character proportions, colors, and lighting "
                      "consistent across motion; follow image 1 strictly for the current frame's pose. ";
        }
        if (spec.hasFirstFrameAnchor) {
            prompt += "The final uploaded image is the redrawn frame 1 anchor for identity and palette stability; "
                      "do not copy its pose. ";
        }
        prompt += "Frame " + std::to_string(spec.frameIndex + 1) + " of " +
                  std::to_string(spec.totalFrames) + ". ";
    }

    prompt += "Output a single complete image matching image 1's aspect ratio with no extra panels or watermarks.";

    std::string trimmedUser = base::trimAscii(spec.userInstruction);
    if (!trimmedUser.empty()) {
        prompt += "\nUser instructions:\n" + trimmedUser;
    }
    return prompt;
}

std::string buildSpriteSheetReplacePrompt(const SpriteSheetReplacePromptSpec& spec) {
    const uint32_t totalSlots = spec.cols * spec.rows;
    std::string prompt =
        "Edit image 1, which is a " + std::to_string(spec.cols) + "x" + std::to_string(spec.rows) +
        " animation sprite-sheet grid containing " + std::to_string(spec.activeCells) +
        " sequential animation frames (ordered left-to-right, top-to-bottom). "
        "Replace the main character inside EVERY active cell with the character shown in image 2 (the identity reference). "
        "CRITICAL LAYOUT RULE: preserve the exact " + std::to_string(spec.cols) + "x" + std::to_string(spec.rows) +
        " grid structure, cell positions, cell aspect ratios, and neutral gray divider gutters identically without shifting, merging, or omitting any cell. ";
    if (spec.activeCells < totalSlots) {
        prompt += "Keep the remaining " + std::to_string(totalSlots - spec.activeCells) +
                  " trailing empty cell(s) completely blank light gray. ";
    }
    prompt +=
        "CRITICAL CONSISTENCY RULE: draw ALL cells in the EXACT same art style, line thickness, color palette, shading, "
        "character proportions, outfit details, and lighting so they play smoothly as one seamless animation. "
        "For each individual cell, faithfully preserve that cell's unique pose, facial expression, motion offset, props, and background. ";

    size_t nextIdx = 3;
    if (spec.styleCount == 1) {
        prompt += "Image " + std::to_string(nextIdx) +
                  " is a STYLE reference only: apply its linework and coloring uniformly across all cells. ";
        nextIdx += 1;
    } else if (spec.styleCount > 1) {
        prompt += "Images " + std::to_string(nextIdx) + " through " + std::to_string(nextIdx + spec.styleCount - 1) +
                  " are STYLE references only: apply their linework and coloring uniformly across all cells. ";
        nextIdx += spec.styleCount;
    } else {
        prompt += "Match the visual style of image 1 uniformly across all cells unless specified otherwise below. ";
    }

    if (spec.anchorRefCount > 0) {
        if (spec.anchorRefCount == 1) {
            prompt += "Image " + std::to_string(nextIdx) +
                      " is an already redrawn anchor frame from an earlier sheet: strictly match its character appearance, colors, linework, and background lighting across every cell of this sheet. ";
        } else {
            prompt += "Images " + std::to_string(nextIdx) + " through " + std::to_string(nextIdx + spec.anchorRefCount - 1) +
                      " are already redrawn anchor frames from earlier sheets: strictly match their character appearance, colors, linework, and background lighting across every cell of this sheet. ";
        }
    }

    if (spec.preserveText) {
        prompt += "Keep any existing captions or text inside each cell legible and in place. ";
    } else {
        prompt += "Remove existing captions and lettering cleanly from every cell. ";
    }

    if (spec.totalSheets > 1) {
        prompt += "Sprite sheet " + std::to_string(spec.sheetIndex + 1) + " of " + std::to_string(spec.totalSheets) + ". ";
    }
    prompt += "Output the complete " + std::to_string(spec.cols) + "x" + std::to_string(spec.rows) +
              " grid matching image 1's exact dimensions and aspect ratio with no labels, numbers, or watermarks.";

    std::string trimmedUser = base::trimAscii(spec.userInstruction);
    if (!trimmedUser.empty()) {
        prompt += "\nUser instructions:\n" + trimmedUser;
    }
    return prompt;
}

std::string buildMultiSourceComposePrompt(const MultiSourcePromptSpec& spec) {
    const size_t srcCount = spec.sourceRoles.size();
    std::string prompt =
        "Synthesize ONE cohesive final image by jointly referencing all " + std::to_string(srcCount) +
        " uploaded input images according to each image's role below. ";

    for (size_t i = 0; i < srcCount; ++i) {
        std::string role = base::trimAscii(spec.sourceRoles[i]);
        if (!role.empty()) {
            prompt += "Image " + std::to_string(i + 1) + " role/purpose: " + role + ". ";
        } else {
            prompt += "Image " + std::to_string(i + 1) + ": general visual reference. ";
        }
    }

    size_t nextIdx = srcCount + 1;
    if (spec.hasCharacterRef) {
        prompt += "Image " + std::to_string(nextIdx) +
                  " is the primary target character identity reference: keep its facial features, hairstyle, outfit, and colors consistent. ";
        ++nextIdx;
    }

    if (spec.styleCount == 1) {
        prompt += "Image " + std::to_string(nextIdx) +
                  " is a visual STYLE reference only: adopt its linework, shading, and color treatment without copying its specific pose or scene. ";
    } else if (spec.styleCount > 1) {
        prompt += "Images " + std::to_string(nextIdx) + " through " +
                  std::to_string(nextIdx + spec.styleCount - 1) +
                  " are visual STYLE references only: adopt their linework, shading, and color treatment without copying their specific poses or scenes. ";
    }

    if (spec.preserveText) {
        prompt += "Preserve any intentional captions or typography cleanly if applicable. ";
    } else {
        prompt += "Do not include captions, text, or lettering. ";
    }

    prompt += "Output a single complete image with no extra panels, collages, or watermarks.";

    std::string trimmedUser = base::trimAscii(spec.userInstruction);
    if (!trimmedUser.empty()) {
        prompt += "\nUser instructions:\n" + trimmedUser;
    }
    return prompt;
}

std::string buildPromptDrawPrompt(std::string_view userPrompt, size_t styleCount) {
    std::string clean = base::trimAscii(userPrompt);
    if (styleCount == 0) {
        return clean;
    }
    std::string out = "Create a single expressive sticker/meme illustration based on the prompt below. ";
    if (styleCount == 1) {
        out += "Image 1 is a visual STYLE reference only: adopt its linework, palette, shading, and rendering texture "
               "without copying its specific pose, composition, or text. ";
    } else {
        out += "Images 1 through " + std::to_string(styleCount) +
               " are visual STYLE references only: adopt their linework, palette, shading, and rendering texture "
               "without copying their specific poses, compositions, or text. ";
    }
    out += "Do not add watermarks or multi-panel grids.\nPrompt:\n" + clean;
    return out;
}

std::string buildImageRetouchPrompt(const RetouchPromptSpec& spec) {
    std::string prompt;
    if (spec.mode == RetouchMode::RegionRedraw && !spec.region.isFullImage()) {
        char coordBuf[200]{};
        std::snprintf(
            coordBuf, sizeof(coordBuf),
            "normalized rectangle [left=%.3f, top=%.3f, width=%.3f, height=%.3f]",
            spec.region.x, spec.region.y, spec.region.width, spec.region.height);
        prompt =
            std::string("Perform localized image retouching on image 1. Modify ONLY the content inside ") +
            coordBuf +
            " according to the user's instruction, seamlessly matching lighting, line weight, and shading along the "
            "boundary. Keep everything outside that rectangle identical in layout, character identity, and colors. ";
    } else {
        // Prompt-guided full-image editing mode (提示词修图)
        prompt =
            "Edit image 1 according to the user's retouching instruction below while preserving the character's core "
            "identity, art style, and unmentioned elements naturally. ";
    }

    constexpr size_t kStyleStartIdx = 2;
    if (spec.styleCount == 1) {
        prompt += "Image 2 is a visual STYLE reference only: match its linework and color rendering. ";
    } else if (spec.styleCount > 1) {
        prompt += "Images 2 through " + std::to_string(kStyleStartIdx + spec.styleCount - 1) +
                  " are visual STYLE references only: match their linework and color rendering. ";
    }

    if (spec.preserveText) {
        prompt += "Keep existing captions and text intact unless the instruction explicitly asks to edit them. ";
    }

    if (spec.animated) {
        for (size_t i = 0; i < spec.temporalNeighbors.size(); ++i) {
            int nb = spec.temporalNeighbors[i];
            prompt += "Image " + std::to_string(kStyleStartIdx + spec.styleCount + i) +
                      " is the already retouched animation frame " + std::to_string(nb + 1) +
                      " for cross-frame consistency. ";
        }
        if (spec.hasFirstFrameAnchor) {
            prompt += "The final uploaded image is retouched frame 1 for color and detail consistency across the animation. ";
        }
        prompt += "Frame " + std::to_string(spec.frameIndex + 1) + " of " +
                  std::to_string(spec.totalFrames) + ". ";
    }

    prompt += "Output the complete full-frame image matching image 1's exact aspect ratio with no watermarks.\n";
    prompt += "Retouching instruction:\n" + base::trimAscii(spec.userInstruction);
    return prompt;
}

std::string buildSpriteSheetRetouchPrompt(const SpriteSheetRetouchPromptSpec& spec) {
    const uint32_t totalSlots = spec.cols * spec.rows;
    std::string prompt =
        "Edit image 1, which is a " + std::to_string(spec.cols) + "x" + std::to_string(spec.rows) +
        " animation sprite-sheet grid containing " + std::to_string(spec.activeCells) +
        " sequential animation frames (ordered left-to-right, top-to-bottom). "
        "Apply the retouching instruction uniformly across EVERY active cell while preserving each cell's unique motion, pose, and framing. "
        "CRITICAL LAYOUT RULE: preserve the exact " + std::to_string(spec.cols) + "x" + std::to_string(spec.rows) +
        " grid structure, cell positions, cell aspect ratios, and neutral gray divider gutters identically. ";
    if (spec.activeCells < totalSlots) {
        prompt += "Keep the remaining " + std::to_string(totalSlots - spec.activeCells) +
                  " trailing empty cell(s) completely blank light gray. ";
    }
    prompt +=
        "CRITICAL CONSISTENCY RULE: keep character identity, art style, line thickness, colors, and lighting 100% consistent across every cell so the animation plays smoothly without flicker. ";

    size_t nextIdx = 2;
    if (spec.styleCount == 1) {
        prompt += "Image " + std::to_string(nextIdx) + " is a STYLE reference only. ";
        nextIdx += 1;
    } else if (spec.styleCount > 1) {
        prompt += "Images " + std::to_string(nextIdx) + " through " + std::to_string(nextIdx + spec.styleCount - 1) +
                  " are STYLE references only. ";
        nextIdx += spec.styleCount;
    }

    if (spec.anchorRefCount > 0) {
        prompt += "The final " + std::to_string(spec.anchorRefCount) +
                  " uploaded image(s) are already retouched anchor frames from earlier sheets for cross-sheet color and detail consistency. ";
    }
    if (spec.preserveText) {
        prompt += "Keep existing captions and text intact unless the instruction explicitly asks to edit them. ";
    }
    if (spec.totalSheets > 1) {
        prompt += "Sprite sheet " + std::to_string(spec.sheetIndex + 1) + " of " + std::to_string(spec.totalSheets) + ". ";
    }
    prompt += "Output the complete grid matching image 1's exact aspect ratio with no labels, numbers, or watermarks.\n";
    prompt += "Retouching instruction:\n" + base::trimAscii(spec.userInstruction);
    return prompt;
}

} // namespace meme::core
