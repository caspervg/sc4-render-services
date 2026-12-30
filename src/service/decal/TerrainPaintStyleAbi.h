#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "public/cIGZTerrainPaintService.h"

// Reads and writes a caller's TerrainPaintStyle of any released size. Render Services 0.9.2 and older
// had room for 8 textures, so every field after them sat lower.
namespace TerrainPaintStyleAbi
{
    inline constexpr uint32_t kTexturesV0 = 8;
    inline constexpr size_t kTexturesSizeV0 = sizeof(TerrainPaintTexture) * kTexturesV0;
    // The fields from textureCount up to layer are the same in both layouts.
    inline constexpr size_t kTailSizeV0 =
        offsetof(TerrainPaintStyle, layer) - offsetof(TerrainPaintStyle, textureCount);
    inline constexpr size_t kSizeV0 = kTexturesSizeV0 + kTailSizeV0;
    static_assert(kSizeV0 == 200, "The size Render Services 0.9.2 shipped with.");
    static_assert(kSizeV0 < kTerrainPaintStyleSizeV1);

    [[nodiscard]] inline bool IsKnownSize(const uint32_t size) noexcept
    {
        return size == kSizeV0 || size >= kTerrainPaintStyleSizeV1;
    }

    [[nodiscard]] inline TerrainPaintStyle Read(const TerrainPaintStyle* const source, const uint32_t size) noexcept
    {
        TerrainPaintStyle style{};
        if (size != kSizeV0) {
            std::memcpy(&style, source, std::min<size_t>(size, sizeof(style)));
            return style;
        }
        const auto* const bytes = reinterpret_cast<const std::byte*>(source);
        std::memcpy(style.textures, bytes, kTexturesSizeV0);
        std::memcpy(&style.textureCount, bytes + kTexturesSizeV0, kTailSizeV0);
        // A count the old struct cannot hold stays invalid.
        if (style.textureCount > kTexturesV0) {
            style.textureCount = 0;
        }
        return style;
    }

    inline void Write(const TerrainPaintStyle& style, TerrainPaintStyle* const destination, const uint32_t size) noexcept
    {
        if (size != kSizeV0) {
            std::memcpy(destination, &style, std::min<size_t>(size, sizeof(style)));
            return;
        }
        auto* const bytes = reinterpret_cast<std::byte*>(destination);
        TerrainPaintStyle old = style;
        old.textureCount = std::min(old.textureCount, kTexturesV0);
        std::memcpy(bytes, old.textures, kTexturesSizeV0);
        std::memcpy(bytes + kTexturesSizeV0, &old.textureCount, kTailSizeV0);
    }
}
