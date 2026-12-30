// The camera header includes Windows.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "ClippedTerrainDecalRenderer.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "cIGZGDriver.h"
#include "cIS3DTextureBindingFactory.h"
#include "GZServPtrs.h"
#include "sample/camera-view-input/SC4CameraControlLayout.hpp"
#include "SC4DrawContextAccess.h"
#include "TerrainPaintMesh.h"
#include "TerrainPaintStats.h"
#include "utils/Logger.h"

namespace
{
    using namespace TerrainDecal;

    // SC4 uses primType 0 for caller-supplied explicit triangles.
    constexpr uint32_t kPrimTypeTriangleList = 0;
    constexpr uint32_t kTerrainVertexFormat = 0x0B;
    constexpr float kClipEpsilon = 1.0e-5f;

    // Vanilla DrawDecals uses depth offset 2; DrawShadows uses 3 (higher = closer to camera in SC4).
    constexpr int kVanillaDecalDepthOffset = 2;

    // Overlay slot layout (cSTEOverlayManager, 0xB4 bytes per slot).
    constexpr std::ptrdiff_t kSlotStateOffset = 0x00;
    constexpr std::ptrdiff_t kSlotFlagsOffset = 0x04;
    constexpr std::ptrdiff_t kSlotRectOffset = 0x0C;
    constexpr std::ptrdiff_t kSlotMatrixOffset = 0x1C;
    constexpr std::ptrdiff_t kSlotOpacityOffset = 0x9C;
    // cS3DTextureBinding*: +0 the driver texture name of each frame, +4 the frame count.
    constexpr std::ptrdiff_t kSlotTextureBindingOffset = 0xAC;

    // Overlay flags as cSTEOverlayManager::DrawDecals (0x00736790) reads them.
    constexpr uint32_t kOverlayFlagWrapU = 0x02;
    constexpr uint32_t kOverlayFlagWrapUNoClipV = 0x20;
    constexpr uint32_t kOverlayFlagSelfLit = 0x40;

    using DrawPrimsFn = void(__thiscall*)(SC4DrawContext*, uint32_t, uint32_t, uint32_t, const void*);
    using SetDepthOffsetFn = void(__thiscall*)(SC4DrawContext*, int);
    // SC4DrawContext::SetTransparency is a tail-call shim to the renderer; the float
    // opacity stays on the stack just like the original DrawDecals call sequence.
    using SetTransparencyFn = void(__thiscall*)(SC4DrawContext*, float);
    using SetTexTransform4Fn = void(__thiscall*)(SC4DrawContext*, const float*, int);
    using ClearTexTransformFn = void(__thiscall*)(SC4DrawContext*, int);
    using SetTextureFn = void(__thiscall*)(SC4DrawContext*, uint32_t, int);
    using RedisplayStaticOverlayFn = void(__thiscall*)(void*, int);

    // Set on the dynamic overlay managers, which draw every frame; the static ones draw into the
    // static view only when it changes (cSTEOverlayManager::SetOverlayAlpha checks it).
    constexpr std::ptrdiff_t kOverlayManagerDynamicFlagOffset = 0x15;

    struct TerrainDrawRect
    {
        int xStart;
        int zStart;
        int xEnd;
        int zEnd;
    };

    struct TerrainGridDimensions
    {
        int cellCountX = 0;
        int cellCountZ = 0;
        int vertexCountX = 0;
        int vertexCountZ = 0;
        int vertexCount = 0;
    };

    using PackedTerrainVertex = TerrainVertex;

    struct ClipVertex
    {
        PackedTerrainVertex vertex{};
        float clipU = 0.0f;
        float clipV = 0.0f;
    };

    struct OverlaySlotView
    {
        int32_t state = 0;
        uint32_t flags = 0;
        TerrainDrawRect rect{};
        const float* matrix = nullptr;
        float opacity = 1.0f;
    };

    struct ClipBounds
    {
        float minU = 0.0f;
        float maxU = 1.0f;
        float minV = 0.0f;
        float maxV = 1.0f;
    };

    struct CellInfoEntry
    {
        int vertexIndex;
        uint32_t flatYBits;
    };

    struct RowTableEntry
    {
        const std::byte* data;
        uint32_t unknown1;
        uint32_t unknown2;
    };

    using TexTransform = std::array<float, 16>;

    // How the context is set up for one overlay's draw, and put back afterwards.
    struct DrawSetup
    {
        std::optional<TexTransform> texTransform{};
        const float* baseTexTransform = nullptr;
        int texTransformStage = -1;
        int depthOffset = kVanillaDecalDepthOffset;
        // Transparency for this draw; afterwards the slot's own is set again.
        std::optional<float> transparency{};
        float slotOpacity = 1.0f;
        // Terrain paint: repeat the texture, and take colour and alpha from the vertices.
        bool paint = false;
        // Terrain paint with a UV map: the texture coordinates are the vertices' own.
        bool vertexUv = false;
        uint32_t slotFlags = 0;
    };

    // SC4 has a texture for each zoom level: the last digit of the ID is 0 to 4, 5 to 9 or A to E, from far
    // to close. The game binds one texture per overlay at every zoom and without mipmaps, so it looks noisy
    // from far away. Only an ID of the closest zoom is swapped.
    [[nodiscard]] constexpr uint32_t TextureForZoom(const uint32_t instance, const int zoom) noexcept
    {
        const uint32_t digit = instance & 0xFu;
        const bool closest = digit == 0x4u || digit == 0x9u || digit == 0xEu;
        return closest && zoom >= 0 && zoom < 4 ? instance - static_cast<uint32_t>(4 - zoom) : instance;
    }
    static_assert(TextureForZoom(0x12344, 0) == 0x12340 && TextureForZoom(0x1234E, 2) == 0x1234C);
    static_assert(TextureForZoom(0x12349, 4) == 0x12349 && TextureForZoom(0x12343, 0) == 0x12343);

    // What a draw binds for a single texture, and what DrawDecals bound, to put back.
    struct TextureSwap
    {
        uint32_t draw = 0;
        uint32_t bound = 0;
    };

    [[nodiscard]] const uint32_t* BindingNames(const std::byte* const binding) noexcept
    {
        return binding ? DrawContextAccess::ReadField<const uint32_t*>(binding, 0) : nullptr;
    }

    [[nodiscard]] uint32_t BindingFrames(const std::byte* const binding) noexcept
    {
        return BindingNames(binding) ? DrawContextAccess::ReadField<uint32_t>(binding, 4) : 0u;
    }

    // The frames of a paint overlay's texture its cells pick from. frames <= 1 draws as a single
    // texture, with what DrawDecals bound.
    struct FrameTextures
    {
        uint32_t frames = 0;
        const uint32_t* names = nullptr;
        uint32_t count = 0;
    };

    // mask: the frames allowed.
    [[nodiscard]] FrameTextures ReadFrameTextures(const HookAddresses& addresses,
                                                  const uint32_t mask,
                                                  const std::byte* const binding) noexcept
    {
        if (mask <= 1u || !addresses.setTexture) {
            return {};
        }
        const uint32_t* const names = BindingNames(binding);
        const uint32_t count = BindingFrames(binding);
        const uint32_t frames = mask & (count >= 32u ? ~0u : (1u << count) - 1u);
        return frames > 1u ? FrameTextures{frames, names, count} : FrameTextures{};
    }

    // Logs a category of problem once per overlay instead of every frame.
    [[nodiscard]] bool FirstTime(const uint32_t overlayId, const std::string_view category)
    {
        static std::unordered_set<uint64_t> seen;
        const uint64_t key = (static_cast<uint64_t>(std::hash<std::string_view>{}(category)) << 32u) | overlayId;
        return seen.insert(key).second;
    }

    [[nodiscard]] OverlaySlotView ReadOverlaySlotView(const std::byte* const slotBase) noexcept
    {
        OverlaySlotView result{};
        std::memcpy(&result.state, slotBase + kSlotStateOffset, sizeof(result.state));
        std::memcpy(&result.flags, slotBase + kSlotFlagsOffset, sizeof(result.flags));
        std::memcpy(&result.rect, slotBase + kSlotRectOffset, sizeof(result.rect));
        result.matrix = reinterpret_cast<const float*>(slotBase + kSlotMatrixOffset);
        std::memcpy(&result.opacity, slotBase + kSlotOpacityOffset, sizeof(result.opacity));
        return result;
    }

    [[nodiscard]] bool ShouldClipU(const uint32_t flags) noexcept
    {
        return (flags & (kOverlayFlagWrapUNoClipV | kOverlayFlagWrapU)) == 0u;
    }

    [[nodiscard]] bool ShouldClipV(const uint32_t flags) noexcept
    {
        return (flags & kOverlayFlagWrapUNoClipV) == 0u;
    }

    // The wrap modes DrawDecals set for this overlay before calling DrawRect.
    [[nodiscard]] std::pair<int, int> VanillaWrapModes(const uint32_t flags) noexcept
    {
        using namespace DrawContextAccess;
        if ((flags & kOverlayFlagWrapUNoClipV) != 0u) {
            return {kWrapRepeat, kWrapClamp};
        }
        if ((flags & kOverlayFlagWrapU) != 0u) {
            return {kWrapRepeat, kWrapRepeat};
        }
        return {kWrapClamp, kWrapClamp};
    }

    [[nodiscard]] bool IsValidUvWindow(const TerrainDecalUvWindow& uvRect) noexcept
    {
        return std::isfinite(uvRect.u1) && std::isfinite(uvRect.v1) &&
               std::isfinite(uvRect.u2) && std::isfinite(uvRect.v2) &&
               uvRect.u1 < uvRect.u2 && uvRect.v1 < uvRect.v2;
    }

    [[nodiscard]] bool MatrixHasFiniteComponents(const float* const matrix) noexcept
    {
        return matrix && std::all_of(matrix, matrix + 16, [](const float value) { return std::isfinite(value); });
    }

    [[nodiscard]] bool TryResolveOverlayId(const DrawRequest& request, uint32_t& overlayId) noexcept
    {
        overlayId = 0;
        const HookAddresses* const addresses = request.addresses;
        if (!addresses || !request.overlayManager || !request.overlaySlotBase ||
            addresses->overlaySlotsPtrOffset <= 0 || addresses->overlaySlotStride <= 0) {
            return false;
        }

        const auto* const managerBytes = static_cast<const std::byte*>(request.overlayManager);
        const auto* const slotsBase =
            *reinterpret_cast<const std::byte* const*>(managerBytes + addresses->overlaySlotsPtrOffset);
        if (!slotsBase || request.overlaySlotBase < slotsBase) {
            return false;
        }

        const std::ptrdiff_t delta = request.overlaySlotBase - slotsBase;
        if ((delta % addresses->overlaySlotStride) != 0) {
            return false;
        }

        overlayId = static_cast<uint32_t>(delta / addresses->overlaySlotStride);
        return true;
    }

    // Applies a 2D affine map to the (u, v) a texture transform produces:
    // u' = a u + b v + c, v' = d u + e v + f. The transform is row-vector style with u, v and w
    // in columns 0, 1 and 3; the constant terms scale with w so projective input stays right.
    void ApplyUvAffine(TexTransform& t,
                       const float a, const float b, const float c,
                       const float d, const float e, const float f) noexcept
    {
        for (size_t row = 0; row < 4; ++row) {
            const float u = t[row * 4 + 0];
            const float v = t[row * 4 + 1];
            const float w = t[row * 4 + 3];
            t[row * 4 + 0] = a * u + b * v + c * w;
            t[row * 4 + 1] = d * u + e * v + f * w;
        }
    }

    [[nodiscard]] TexTransform CopyTransform(const float* const source) noexcept
    {
        TexTransform t{};
        std::copy_n(source, t.size(), t.begin());
        return t;
    }

    // The decal's own UV modifiers, in the order the service documents them: scale and offset,
    // then mirror, then the UV window.
    [[nodiscard]] std::optional<TexTransform> BuildDecalTextureTransform(const float* const base,
                                                                         const DecalOverrides& overrides,
                                                                         const bool applyUvWindow) noexcept
    {
        const bool scaled = overrides.aspectMultiplier != 1.0f || overrides.uvScaleU != 1.0f ||
                            overrides.uvScaleV != 1.0f || overrides.uvOffset != 0.0f;
        if (!scaled && !overrides.mirror && !applyUvWindow) {
            return std::nullopt;
        }

        TexTransform t = CopyTransform(base);
        if (scaled) {
            ApplyUvAffine(t, overrides.uvScaleU * overrides.aspectMultiplier, 0.0f, overrides.uvOffset,
                          0.0f, overrides.uvScaleV, overrides.uvOffset);
        }
        if (overrides.mirror) {
            ApplyUvAffine(t, -1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f);
        }
        if (applyUvWindow) {
            const TerrainDecalUvWindow& w = overrides.uvWindow;
            ApplyUvAffine(t, w.u2 - w.u1, 0.0f, w.u1, 0.0f, w.v2 - w.v1, w.v1);
        }
        return t;
    }

    // The paint's texture coordinates, which are a function of ground position, expressed in
    // terms of the decal coordinates the active transform produces. The slot matrix maps ground
    // position to decal coordinates (uv_d = D p + d), so uv_paint = A p + t = A D^-1 (uv_d - d) + t.
    [[nodiscard]] std::optional<TexTransform> BuildPaintTextureTransform(const float* const base,
                                                                         const float* const slotMatrix,
                                                                         const std::array<float, 6>& uvFromGround) noexcept
    {
        const double d00 = slotMatrix[0];
        const double d01 = slotMatrix[8];
        const double d10 = slotMatrix[1];
        const double d11 = slotMatrix[9];
        const double det = d00 * d11 - d01 * d10;
        if (!(std::abs(det) > 1.0e-12)) {
            return std::nullopt;
        }
        const double i00 = d11 / det;
        const double i01 = -d01 / det;
        const double i10 = -d10 / det;
        const double i11 = d00 / det;

        const auto& g = uvFromGround;
        const double m00 = g[0] * i00 + g[1] * i10;
        const double m01 = g[0] * i01 + g[1] * i11;
        const double m10 = g[3] * i00 + g[4] * i10;
        const double m11 = g[3] * i01 + g[4] * i11;
        const double k0 = g[2] - (m00 * slotMatrix[12] + m01 * slotMatrix[13]);
        const double k1 = g[5] - (m10 * slotMatrix[12] + m11 * slotMatrix[13]);

        TexTransform t = CopyTransform(base);
        ApplyUvAffine(t,
                      static_cast<float>(m00), static_cast<float>(m01), static_cast<float>(k0),
                      static_cast<float>(m10), static_cast<float>(m11), static_cast<float>(k1));
        return t;
    }

    [[nodiscard]] float UnpackColorChannel(const uint32_t color, const int shift) noexcept
    {
        return static_cast<float>((color >> shift) & 0xFFu);
    }

    [[nodiscard]] uint32_t PackColor(const float a, const float r, const float g, const float b) noexcept
    {
        const auto clampByte = [](const float value) -> uint32_t {
            return static_cast<uint32_t>(std::lround(std::clamp(value, 0.0f, 255.0f)));
        };
        return (clampByte(a) << 24u) | (clampByte(r) << 16u) | (clampByte(g) << 8u) | clampByte(b);
    }

    [[nodiscard]] PackedTerrainVertex LerpVertex(const PackedTerrainVertex& a,
                                                 const PackedTerrainVertex& b,
                                                 const float t) noexcept
    {
        PackedTerrainVertex out{};
        out.x = std::lerp(a.x, b.x, t);
        out.y = std::lerp(a.y, b.y, t);
        out.z = std::lerp(a.z, b.z, t);
        out.u = std::lerp(a.u, b.u, t);
        out.v = std::lerp(a.v, b.v, t);
        out.extra0 = std::lerp(a.extra0, b.extra0, t);
        out.extra1 = std::lerp(a.extra1, b.extra1, t);
        out.diffuse = PackColor(std::lerp(UnpackColorChannel(a.diffuse, 24), UnpackColorChannel(b.diffuse, 24), t),
                                std::lerp(UnpackColorChannel(a.diffuse, 16), UnpackColorChannel(b.diffuse, 16), t),
                                std::lerp(UnpackColorChannel(a.diffuse, 8), UnpackColorChannel(b.diffuse, 8), t),
                                std::lerp(UnpackColorChannel(a.diffuse, 0), UnpackColorChannel(b.diffuse, 0), t));
        return out;
    }

    void EvaluateFootprintUv(const float* const matrix, ClipVertex& vertex) noexcept
    {
        const float x = vertex.vertex.x;
        const float y = vertex.vertex.y;
        const float z = vertex.vertex.z;
        const float u = x * matrix[0] + y * matrix[4] + z * matrix[8] + matrix[12];
        const float v = x * matrix[1] + y * matrix[5] + z * matrix[9] + matrix[13];
        const float w = x * matrix[3] + y * matrix[7] + z * matrix[11] + matrix[15];

        if (std::fabs(w) > kClipEpsilon && std::fabs(w - 1.0f) > kClipEpsilon) {
            vertex.clipU = u / w;
            vertex.clipV = v / w;
        }
        else {
            vertex.clipU = u;
            vertex.clipV = v;
        }
    }

    [[nodiscard]] bool HasFiniteClipUv(const ClipVertex& vertex) noexcept
    {
        return std::isfinite(vertex.clipU) && std::isfinite(vertex.clipV);
    }

    [[nodiscard]] bool IsInside(const ClipVertex& v, const bool clipU, const bool clipV, const ClipBounds& bounds) noexcept
    {
        return HasFiniteClipUv(v) &&
               (!clipU || (v.clipU >= bounds.minU - kClipEpsilon && v.clipU <= bounds.maxU + kClipEpsilon)) &&
               (!clipV || (v.clipV >= bounds.minV - kClipEpsilon && v.clipV <= bounds.maxV + kClipEpsilon));
    }

    void ClipPolygonAgainstPlane(std::vector<ClipVertex>& polygon,
                                 const bool useU,
                                 const bool isMinPlane,
                                 const float limit)
    {
        if (polygon.empty()) {
            return;
        }

        const auto inside = [&](const ClipVertex& v) {
            const float value = useU ? v.clipU : v.clipV;
            return isMinPlane ? value >= (limit - kClipEpsilon) : value <= (limit + kClipEpsilon);
        };

        std::vector<ClipVertex> output;
        output.reserve(polygon.size() + 2);
        ClipVertex previous = polygon.back();
        bool previousInside = inside(previous);
        for (const ClipVertex& current : polygon) {
            const bool currentInside = inside(current);
            if (currentInside != previousInside) {
                const float a = useU ? previous.clipU : previous.clipV;
                const float b = useU ? current.clipU : current.clipV;
                const float denom = b - a;
                const float t = std::clamp(std::fabs(denom) > kClipEpsilon ? (limit - a) / denom : 0.0f, 0.0f, 1.0f);
                output.push_back(ClipVertex{
                    .vertex = LerpVertex(previous.vertex, current.vertex, t),
                    .clipU = std::lerp(previous.clipU, current.clipU, t),
                    .clipV = std::lerp(previous.clipV, current.clipV, t),
                });
            }
            if (currentInside) {
                output.push_back(current);
            }
            previous = current;
            previousInside = currentInside;
        }
        polygon = std::move(output);
    }

    // A terrain cell's two triangles as corners of LoadTerrainCellVertices, as
    // SetTriangleIndicesForCell (0x00752AF0) builds them. A flipped cell is split along its other
    // diagonal: the game's cliff code and mods such as the DJEM fix flip cells.
    [[nodiscard]] const std::array<size_t, 6>& CellTriangles(const bool flipped) noexcept
    {
        static constexpr std::array<size_t, 6> kNormal{0, 1, 2, 0, 2, 3};
        static constexpr std::array<size_t, 6> kFlipped{0, 1, 3, 3, 1, 2};
        return flipped ? kFlipped : kNormal;
    }

    // Clips each terrain triangle on its own: a fan over the clipped quad would crease the cell
    // along a line the terrain does not have.
    void ClipAndEmitCell(const std::array<ClipVertex, 4>& quad,
                         const std::array<size_t, 6>& triangles,
                         const bool clipU,
                         const bool clipV,
                         const ClipBounds& bounds,
                         std::vector<PackedTerrainVertex>& output)
    {
        for (size_t t = 0; t < triangles.size(); t += 3) {
            std::vector<ClipVertex> polygon{quad[triangles[t]], quad[triangles[t + 1]], quad[triangles[t + 2]]};
            if (clipU) {
                ClipPolygonAgainstPlane(polygon, true, true, bounds.minU);
                ClipPolygonAgainstPlane(polygon, true, false, bounds.maxU);
            }
            if (clipV) {
                ClipPolygonAgainstPlane(polygon, false, true, bounds.minV);
                ClipPolygonAgainstPlane(polygon, false, false, bounds.maxV);
            }
            for (size_t i = 1; i + 1 < polygon.size(); ++i) {
                output.push_back(polygon[0].vertex);
                output.push_back(polygon[i].vertex);
                output.push_back(polygon[i + 1].vertex);
            }
        }
    }

    [[nodiscard]] bool QuadMayIntersectClipBox(const std::array<ClipVertex, 4>& vertices,
                                               const bool clipU,
                                               const bool clipV,
                                               const ClipBounds& bounds) noexcept
    {
        float minU = vertices[0].clipU;
        float maxU = minU;
        float minV = vertices[0].clipV;
        float maxV = minV;
        for (const ClipVertex& vertex : vertices) {
            minU = std::min(minU, vertex.clipU);
            maxU = std::max(maxU, vertex.clipU);
            minV = std::min(minV, vertex.clipV);
            maxV = std::max(maxV, vertex.clipV);
        }
        const bool overlapsU = !clipU || !(maxU < bounds.minU || minU > bounds.maxU);
        const bool overlapsV = !clipV || !(maxV < bounds.minV || minV > bounds.maxV);
        return overlapsU && overlapsV;
    }

    template <typename T>
    [[nodiscard]] T ReadGlobal(const uintptr_t address) noexcept
    {
        return address != 0 ? *reinterpret_cast<const T*>(address) : T{};
    }

    [[nodiscard]] TerrainGridDimensions ReadTerrainGridDimensions(const HookAddresses& addresses) noexcept
    {
        TerrainGridDimensions result{
            .cellCountX = ReadGlobal<int>(addresses.terrainCellCountXPtr),
            .cellCountZ = ReadGlobal<int>(addresses.terrainCellCountZPtr),
            .vertexCountX = ReadGlobal<int>(addresses.terrainVertexCountXPtr),
            .vertexCountZ = ReadGlobal<int>(addresses.terrainVertexCountZPtr),
            .vertexCount = ReadGlobal<int>(addresses.terrainVertexCountPtr),
        };
        if (result.vertexCountZ <= 0 && result.vertexCountX > 0 && result.vertexCount > 0) {
            result.vertexCountZ = result.vertexCount / result.vertexCountX;
        }
        return result;
    }

    // The overlay's cells, as an exclusive range clamped to the terrain.
    [[nodiscard]] TerrainDrawRect ClampedDrawRect(const TerrainDrawRect& rect,
                                                  const TerrainGridDimensions& dimensions) noexcept
    {
        constexpr int kMax = std::numeric_limits<int>::max();
        TerrainDrawRect result{};
        result.xStart = std::clamp(rect.xStart, 0, std::max(0, dimensions.cellCountX));
        result.zStart = std::clamp(rect.zStart, 0, std::max(0, dimensions.cellCountZ));
        result.xEnd = std::clamp(rect.xEnd < kMax ? rect.xEnd + 1 : kMax, result.xStart, std::max(0, dimensions.cellCountX));
        result.zEnd = std::clamp(rect.zEnd < kMax ? rect.zEnd + 1 : kMax, result.zStart, std::max(0, dimensions.cellCountZ));
        return result;
    }

    // The cells the terrain view puts on screen this frame, read the way the game's DrawRect
    // (0x00735720) reads them, so a large overlay costs only what is visible.
    class DrawFrustum
    {
    public:
        DrawFrustum(const HookAddresses& addresses, const void* const overlayManager, const TerrainGridDimensions& dimensions)
        {
            const auto* const manager = static_cast<const std::byte*>(overlayManager);
            if (!manager || addresses.overlayTerrainViewOffset <= 0 || !addresses.drawFrustumRowFlagsPtr ||
                ReadField<uint8_t>(manager, addresses.overlayWholeRectFlagOffsetA) != 0 ||
                ReadField<uint8_t>(manager, addresses.overlayWholeRectFlagOffsetB) != 0) {
                return;
            }
            const auto* const view = ReadField<const std::byte*>(manager, addresses.overlayTerrainViewOffset);
            rowVisible_ = ReadGlobal<const uint8_t*>(addresses.drawFrustumRowFlagsPtr);
            columnStart_ = ReadGlobal<const int*>(addresses.drawFrustumColumnStartPtr);
            columnEnd_ = ReadGlobal<const int*>(addresses.drawFrustumColumnEndPtr);
            if (!view || !rowVisible_ || !columnStart_ || !columnEnd_) {
                return;
            }
            rowStart_ = std::max(0, ReadField<int>(view, addresses.terrainViewDrawRowStartOffset));
            rowEnd_ = std::min(dimensions.vertexCountZ, ReadField<int>(view, addresses.terrainViewDrawRowEndOffset));
            active_ = true;
        }

        // The cell row in the middle of the screen, within [z0, z1).
        [[nodiscard]] int MiddleRow(const int z0, const int z1) const noexcept
        {
            const int middle = active_ ? (rowStart_ + rowEnd_) / 2 : (z0 + z1) / 2;
            return std::clamp(middle, z0, std::max(z0, z1 - 1));
        }

        // Narrows the cells [x0, x1) of cell row z to those on screen; false when none are.
        [[nodiscard]] bool VisibleCells(const int z, int& x0, int& x1) const noexcept
        {
            if (active_) {
                if (z < rowStart_ || z + 1 >= rowEnd_ || (rowVisible_[z] == 0 && rowVisible_[z + 1] == 0)) {
                    return false;
                }
                x0 = std::max(x0, columnStart_[z]);
                x1 = std::min(x1, columnEnd_[z] - 1);
            }
            return x0 < x1;
        }

    private:
        template <typename T>
        [[nodiscard]] static T ReadField(const std::byte* const base, const std::ptrdiff_t offset) noexcept
        {
            T value{};
            std::memcpy(&value, base + offset, sizeof(value));
            return value;
        }

        bool active_ = false;
        const uint8_t* rowVisible_ = nullptr;
        const int* columnStart_ = nullptr;
        const int* columnEnd_ = nullptr;
        int rowStart_ = 0;
        int rowEnd_ = 0;
    };

    // Which terrain cells are split along their other diagonal, read from the records the way
    // SetTriangleIndicesForCell (0x00752AF0) does. One load per cell asked about. Without the
    // records every cell counts as not flipped.
    class TerrainCellFlips
    {
    public:
        TerrainCellFlips(const HookAddresses& addresses, const void* const overlayManager, const TerrainGridDimensions& dimensions)
            : dimensions_(dimensions)
        {
            if (!overlayManager || addresses.overlayTerrainViewOffset <= 0 || addresses.terrainViewTerrainOffset <= 0 ||
                addresses.terrainVertexRecordsOffset <= 0) {
                return;
            }
            const auto* const view = DrawContextAccess::ReadField<const std::byte*>(overlayManager, addresses.overlayTerrainViewOffset);
            const auto* const terrain = view ? DrawContextAccess::ReadField<const std::byte*>(view, addresses.terrainViewTerrainOffset) : nullptr;
            records_ = terrain ? DrawContextAccess::ReadField<const std::byte*>(terrain, addresses.terrainVertexRecordsOffset) : nullptr;
        }

        [[nodiscard]] bool IsFlipped(const int cellX, const int cellZ) const noexcept
        {
            if (!records_ || cellX < 0 || cellZ < 0 || cellX >= dimensions_.cellCountX || cellZ >= dimensions_.cellCountZ) {
                return false;
            }
            const auto index = static_cast<size_t>(cellZ * dimensions_.vertexCountX + cellX);
            uint16_t flags = 0;
            std::memcpy(&flags, records_ + index * kRecordSize + kRecordFlagsOffset, sizeof(flags));
            return (flags & kFlippedFlags) != 0;
        }

    private:
        static constexpr size_t kRecordSize = 0x24;
        static constexpr size_t kRecordFlagsOffset = 0x22;
        static constexpr uint16_t kFlippedFlags = 0x3000;  // internal 0x1000, external 0x2000

        TerrainGridDimensions dimensions_;
        const std::byte* records_ = nullptr;
    };

    // The four corners of a terrain cell: (x, z), (x, z + 1), (x + 1, z + 1), (x + 1, z).
    [[nodiscard]] bool LoadTerrainCellVertices(const HookAddresses& addresses,
                                               const TerrainGridDimensions& dimensions,
                                               const int cellX,
                                               const int cellZ,
                                               std::array<PackedTerrainVertex, 4>& result)
    {
        if (dimensions.cellCountX <= 0 || dimensions.cellCountZ <= 0 ||
            dimensions.vertexCountX <= 0 || dimensions.vertexCountZ <= 0 || dimensions.vertexCount <= 0 ||
            cellX >= dimensions.cellCountX || cellZ >= dimensions.cellCountZ) {
            return false;
        }

        const auto* const vertices = ReadGlobal<const PackedTerrainVertex*>(addresses.terrainGridVerticesPtr);
        const auto* const rows = ReadGlobal<const RowTableEntry*>(addresses.terrainCellInfoRowsPtr);
        const auto* const allLevelCellIndices = ReadGlobal<const uint16_t*>(addresses.allLevelCellIndicesPtr);
        if (!vertices || !rows || !allLevelCellIndices) {
            return false;
        }

        // The game maps a terrain cell to an optional levelled entry in sLevelCellInfos[z]. When
        // present, that entry overrides both the X-relative vertex index and the cell height.
        const int levelIndexBase = (dimensions.cellCountX + 1) * cellZ;
        const uint16_t levelEntryStart = allLevelCellIndices[levelIndexBase + cellX];
        const uint16_t levelEntryEnd = allLevelCellIndices[levelIndexBase + cellX + 1];

        int rowRelativeIndex = cellX;
        const CellInfoEntry* levelEntry = nullptr;
        if (levelEntryStart < levelEntryEnd) {
            const auto* const row = reinterpret_cast<const CellInfoEntry*>(rows[cellZ].data);
            if (!row) {
                return false;
            }
            levelEntry = &row[levelEntryStart];
            rowRelativeIndex = levelEntry->vertexIndex;
        }
        if (rowRelativeIndex < 0) {
            return false;
        }

        const int vertexCountX = dimensions.vertexCountX;
        const int baseIndex = cellZ * vertexCountX + rowRelativeIndex;
        if (baseIndex + vertexCountX + 1 >= dimensions.vertexCount) {
            return false;
        }

        result[0] = vertices[baseIndex];
        result[1] = vertices[baseIndex + vertexCountX];
        result[2] = vertices[baseIndex + vertexCountX + 1];
        result[3] = vertices[baseIndex + 1];
        if (levelEntry) {
            const float flatY = std::bit_cast<float>(levelEntry->flatYBits);
            for (PackedTerrainVertex& vertex : result) {
                vertex.y = flatY;
            }
        }
        return true;
    }

    // A terrain cell's corners on the grid, in the order LoadTerrainCellVertices returns them.
    struct GridCorner
    {
        float x;
        float z;
    };

    // Keeps paint triangles that lie on terrain triangle (a, b, c) by their barycentric weights,
    // which depend only on where the corners are on the grid, not on the terrain's heights.
    void PlaceVertices(const std::vector<TerrainPaint::MeshVertex>& triangles,
                       const GridCorner a,
                       const GridCorner b,
                       const GridCorner c,
                       std::vector<PaintDrawCache::PlacedVertex>& output)
    {
        const float denom = (b.z - c.z) * (a.x - c.x) + (c.x - b.x) * (a.z - c.z);
        for (const TerrainPaint::MeshVertex& p : triangles) {
            output.push_back(PaintDrawCache::PlacedVertex{
                .x = p.x,
                .z = p.z,
                .wa = ((b.z - c.z) * (p.x - c.x) + (c.x - b.x) * (p.z - c.z)) / denom,
                .wb = ((c.z - a.z) * (p.x - c.x) + (a.x - c.x) * (p.z - c.z)) / denom,
                .alpha = p.alpha,
                .u = p.u,
                .v = p.v,
            });
        }
    }

    // Which cells of a paint with several textures this overlay draws.
    class TextureCells
    {
    public:
        explicit TextureCells(const PaintOverlay& paint) : paint_(paint)
        {
            count_ = std::min(paint.style->textureCount, kTerrainPaintMaxTextures);
            for (uint32_t i = 0; i < count_; ++i) {
                weights_[i] = paint.style->textures[i].weight;
            }
        }

        [[nodiscard]] bool Has(const int cellX, const int cellZ) const
        {
            return count_ <= 1 || TerrainPaint::PickTexture(std::span(weights_.data(), count_), paint_.style->variationSeed,
                                                            cellX, cellZ) == paint_.textureIndex;
        }

    private:
        const PaintOverlay& paint_;
        std::array<float, kTerrainPaintMaxTextures> weights_{};
        uint32_t count_ = 0;
    };

    // The overlay's cells [x0, x1) of one cell row, placed on their terrain triangles. A long
    // shape is placed only as far as it has been on screen.
    void BuildPaintRow(const PaintOverlay& paint,
                       const TerrainCellFlips& flips,
                       const uint32_t frames,
                       const int cellZ,
                       const int x0,
                       const int x1,
                       PaintDrawCache::Row& row)
    {
        const TerrainPaint::CellRange& range = paint.mesh->Cells();
        const TextureCells textureCells(paint);

        row.cells.clear();
        row.vertices.clear();
        constexpr float kSize = TerrainPaint::kCellSize;
        for (int cellX = std::max(x0, range.minX); cellX < std::min(x1, range.maxX + 1); ++cellX) {
            if (!textureCells.Has(cellX, cellZ)) {
                continue;
            }
            const bool flipped = flips.IsFlipped(cellX, cellZ);
            const TerrainPaint::CellMesh& cell = paint.mesh->Cell(cellX, cellZ, flipped);
            if (cell.Empty()) {
                continue;
            }
            const float left = static_cast<float>(cellX) * kSize;
            const float top = static_cast<float>(cellZ) * kSize;
            const std::array<GridCorner, 4> corners{GridCorner{left, top},
                                                    GridCorner{left, top + kSize},
                                                    GridCorner{left + kSize, top + kSize},
                                                    GridCorner{left + kSize, top}};
            row.cells.push_back(PaintDrawCache::CellSpan{
                .cellX = cellX,
                .first = static_cast<uint32_t>(row.vertices.size()),
                .lowerCount = static_cast<uint32_t>(cell.lower.size()),
                .upperCount = static_cast<uint32_t>(cell.upper.size()),
                .flipped = flipped,
                .frame = static_cast<uint8_t>(
                    TerrainPaint::PickFrame(frames, paint.style->variationSeed, cellX, cellZ, paint.textureIndex)),
            });
            const std::array<size_t, 6>& t = CellTriangles(flipped);
            PlaceVertices(cell.lower, corners[t[0]], corners[t[1]], corners[t[2]], row.vertices);
            PlaceVertices(cell.upper, corners[t[3]], corners[t[4]], corners[t[5]], row.vertices);
        }
        row.built = true;
        row.builtX0 = x0;
        row.builtX1 = x1;
    }

    // Lifts placed vertices onto the terrain triangle (a, b, c): height, colour and the rest by
    // the weights, alpha from the paint, and with a UV map the texture coordinates too.
    void LiftVertices(const std::span<const PaintDrawCache::PlacedVertex> placed,
                      const PackedTerrainVertex& a,
                      const PackedTerrainVertex& b,
                      const PackedTerrainVertex& c,
                      const float alphaScale,
                      const bool vertexUv,
                      std::vector<PackedTerrainVertex>& output)
    {
        const auto channels = [](const PackedTerrainVertex& v) {
            return std::array<float, 3>{UnpackColorChannel(v.diffuse, 16), UnpackColorChannel(v.diffuse, 8),
                                        UnpackColorChannel(v.diffuse, 0)};
        };
        const std::array<float, 3> ca = channels(a);
        const std::array<float, 3> cb = channels(b);
        const std::array<float, 3> cc = channels(c);
        for (const PaintDrawCache::PlacedVertex& p : placed) {
            const float wc = 1.0f - p.wa - p.wb;
            const auto mix = [&](const float va, const float vb, const float vc) { return p.wa * va + p.wb * vb + wc * vc; };
            output.push_back(PackedTerrainVertex{
                .x = p.x,
                .y = mix(a.y, b.y, c.y),
                .z = p.z,
                .diffuse = PackColor(255.0f * std::clamp(p.alpha * alphaScale, 0.0f, 1.0f),
                                     mix(ca[0], cb[0], cc[0]),
                                     mix(ca[1], cb[1], cc[1]),
                                     mix(ca[2], cb[2], cc[2])),
                .u = vertexUv ? p.u : mix(a.u, b.u, c.u),
                .v = vertexUv ? p.v : mix(a.v, b.v, c.v),
                .extra0 = mix(a.extra0, b.extra0, c.extra0),
                .extra1 = mix(a.extra1, b.extra1, c.extra1),
            });
        }
    }

    // Cuts the cells [x0, x1) of a row that are not cut yet, as far as the budget allows; true
    // when they all are.
    bool CutRow(const PaintOverlay& paint,
                const TerrainCellFlips& flips,
                const int cellZ,
                const int x0,
                const int x1,
                RowBudget& budget,
                TerrainPaintStats::Counters* const stats)
    {
        const TerrainPaint::CellRange& range = paint.mesh->Cells();
        const TextureCells textureCells(paint);
        for (int cellX = std::max(x0, range.minX); cellX < std::min(x1, range.maxX + 1); ++cellX) {
            const bool flipped = flips.IsFlipped(cellX, cellZ);
            if (!textureCells.Has(cellX, cellZ) || paint.mesh->HasCell(cellX, cellZ, flipped)) {
                continue;
            }
            const double start = TerrainPaintStats::NowMs();
            if (!budget.MayBuild(*paint.cache, start)) {
                return false;
            }
            (void)paint.mesh->Cell(cellX, cellZ, flipped);
            const double ms = TerrainPaintStats::NowMs() - start;
            budget.Spend(*paint.cache, ms);
            if (stats) {
                stats->buildMs += ms;
            }
        }
        return true;
    }

    // Keeps the rows of cell rows still in the paint when its first row moves.
    void AlignRows(PaintDrawCache& cache, const TerrainPaint::CellRange& range)
    {
        const auto rowCount = static_cast<size_t>(range.maxZ - range.minZ + 1);
        if (cache.rowsMinZ == range.minZ && cache.rows.size() == rowCount) {
            return;
        }
        std::vector<PaintDrawCache::Row> rows(rowCount);
        for (size_t i = 0; i < cache.rows.size(); ++i) {
            const int64_t z = static_cast<int64_t>(cache.rowsMinZ) + static_cast<int64_t>(i);
            if (z >= range.minZ && z <= range.maxZ) {
                rows[static_cast<size_t>(z - range.minZ)] = std::move(cache.rows[i]);
            }
        }
        cache.rows = std::move(rows);
        cache.rowsMinZ = range.minZ;
    }

    // The paint overlay's triangles on the visible part of the terrain: of the cells that picked
    // frame, or of all cells when frame is negative. With a budget, rows are built first, nearest
    // the middle of the screen first; rows it puts off are drawn as they were, or not at all.
    void LayPaint(const HookAddresses& addresses,
                  const TerrainGridDimensions& dimensions,
                  const DrawFrustum& frustum,
                  const TerrainCellFlips& flips,
                  const TerrainDrawRect& drawRect,
                  const PaintOverlay& paint,
                  const uint32_t frames,
                  const int frame,
                  const float alphaScale,
                  std::vector<PackedTerrainVertex>& output,
                  RowBudget* const budget,
                  uint32_t& deferredRows,
                  TerrainPaintStats::Counters* const stats)
    {
        const TerrainPaint::CellRange& range = paint.mesh->Cells();
        PaintDrawCache& cache = *paint.cache;
        const size_t firstVertex = output.size();
        if (cache.frames != frames) {
            cache.rows.clear();
            cache.frames = frames;
        }
        AlignRows(cache, range);

        const int zStart = std::max(drawRect.zStart, range.minZ);
        const int zEnd = std::min(drawRect.zEnd, range.maxZ + 1);
        const auto visible = [&](const int cellZ, int& x0, int& x1) {
            x0 = std::max(drawRect.xStart, range.minX);
            x1 = std::min(drawRect.xEnd, range.maxX + 1);
            return frustum.VisibleCells(cellZ, x0, x1);
        };
        const auto rowAt = [&](const int cellZ) -> PaintDrawCache::Row& {
            return cache.rows[static_cast<size_t>(cellZ - range.minZ)];
        };
        const auto firstVisible = [](PaintDrawCache::Row& row, const int x0) {
            return std::ranges::lower_bound(row.cells, x0, {}, &PaintDrawCache::CellSpan::cellX);
        };

        if (budget) {
            const auto needsBuild = [&](PaintDrawCache::Row& row, const int cellZ, const int x0, const int x1) {
                if (!row.built || row.generation != cache.generation || x0 < row.builtX0 || x1 > row.builtX1) {
                    return true;
                }
                for (auto span = firstVisible(row, x0); span != row.cells.end() && span->cellX < x1; ++span) {
                    if (span->flipped != flips.IsFlipped(span->cellX, cellZ)) {
                        return true;
                    }
                }
                return false;
            };
            thread_local std::vector<std::pair<int, int>> wanted;  // distance from the middle, cell row
            wanted.clear();
            const int middle = frustum.MiddleRow(zStart, zEnd);
            for (int cellZ = zStart; cellZ < zEnd; ++cellZ) {
                int x0 = 0;
                int x1 = 0;
                if (visible(cellZ, x0, x1) && needsBuild(rowAt(cellZ), cellZ, x0, x1)) {
                    wanted.emplace_back(std::abs(cellZ - middle), cellZ);
                }
            }
            std::ranges::sort(wanted);
            for (const auto& [distance, cellZ] : wanted) {
                int x0 = 0;
                int x1 = 0;
                (void)visible(cellZ, x0, x1);
                PaintDrawCache::Row& row = rowAt(cellZ);
                const bool fresh = !row.built || row.generation != cache.generation;
                const int bx0 = fresh ? x0 : std::min(x0, row.builtX0);
                const int bx1 = fresh ? x1 : std::max(x1, row.builtX1);
                if (!CutRow(paint, flips, cellZ, bx0, bx1, *budget, stats)) {
                    ++deferredRows;
                    continue;
                }
                // The cells are cut: placing them is cheap, and replaces the row at once.
                const double start = TerrainPaintStats::NowMs();
                BuildPaintRow(paint, flips, frames, cellZ, bx0, bx1, row);
                row.generation = cache.generation;
                const double ms = TerrainPaintStats::NowMs() - start;
                budget->Spend(cache, ms);
                if (stats) {
                    ++stats->rows;
                    stats->buildMs += ms;
                }
            }
        }

        for (int cellZ = zStart; cellZ < zEnd; ++cellZ) {
            int x0 = 0;
            int x1 = 0;
            if (!visible(cellZ, x0, x1)) {
                continue;
            }
            PaintDrawCache::Row& row = rowAt(cellZ);
            if (!row.built) {
                continue;
            }
            const std::span<const PaintDrawCache::PlacedVertex> vertices(row.vertices);
            for (auto span = firstVisible(row, x0); span != row.cells.end() && span->cellX < x1; ++span) {
                if (stats) {
                    ++stats->cells;
                }
                std::array<PackedTerrainVertex, 4> corners{};
                if ((frame >= 0 && span->frame != frame) ||
                    !LoadTerrainCellVertices(addresses, dimensions, span->cellX, cellZ, corners)) {
                    continue;
                }
                const bool vertexUv = paint.mesh->HasUvMap();
                const std::array<size_t, 6>& t = CellTriangles(span->flipped);
                LiftVertices(vertices.subspan(span->first, span->lowerCount),
                             corners[t[0]], corners[t[1]], corners[t[2]], alphaScale, vertexUv, output);
                LiftVertices(vertices.subspan(span->first + span->lowerCount, span->upperCount),
                             corners[t[3]], corners[t[4]], corners[t[5]], alphaScale, vertexUv, output);
            }
        }
        if (stats) {
            stats->vertices += output.size() - firstVertex;
        }
    }

    void ScaleAlpha(std::vector<PackedTerrainVertex>& vertices, const float scale) noexcept
    {
        for (PackedTerrainVertex& vertex : vertices) {
            const float alpha = std::clamp(UnpackColorChannel(vertex.diffuse, 24) * scale, 0.0f, 255.0f);
            vertex.diffuse = (vertex.diffuse & 0x00FFFFFFu) | (static_cast<uint32_t>(std::lround(alpha)) << 24u);
        }
    }

    // Returns the number of DrawPrims calls.
    uint32_t Submit(const DrawRequest& request,
                    const DrawSetup& setup,
                    const std::vector<PackedTerrainVertex>& vertices,
                    const std::span<const PaintDrawCache::FrameRange> frameRanges = {},
                    const FrameTextures& frameTextures = {},
                    const TextureSwap swap = {})
    {
        const HookAddresses& addresses = *request.addresses;
        SC4DrawContext* const context = request.drawContext;

        if (setup.texTransform) {
            reinterpret_cast<SetTexTransform4Fn>(addresses.setTexTransform4)(context, setup.texTransform->data(),
                                                                             setup.texTransformStage);
        }
        if (setup.vertexUv) {
            reinterpret_cast<ClearTexTransformFn>(addresses.clearTexTransform)(context, setup.texTransformStage);
        }
        reinterpret_cast<SetDepthOffsetFn>(addresses.setDepthOffset)(context, setup.depthOffset);
        if (setup.transparency) {
            reinterpret_cast<SetTransparencyFn>(addresses.setTransparency)(context, *setup.transparency);
        }

        const bool ambientFromVertex = (setup.slotFlags & kOverlayFlagSelfLit) == 0u;
        cIGZGDriver* const driver = DrawContextAccess::Driver(context);
        const auto setWrapModes = reinterpret_cast<DrawContextAccess::SetTexWrapModesFn>(addresses.setTexWrapModes);
        if (setup.paint) {
            // The paint texture repeats across the area. DrawDecals takes the diffuse colour,
            // and with it the alpha, from the material; the soft edge needs it per vertex.
            setWrapModes(context, DrawContextAccess::kWrapRepeat, DrawContextAccess::kWrapRepeat, 0);
            if (driver) {
                driver->EnableVertexColors(ambientFromVertex, true);
            }
        }

        if (request.aroundDraw) {
            request.aroundDraw(request.aroundDrawUserData, context, true);
        }
        const auto drawPrims = reinterpret_cast<DrawPrimsFn>(addresses.drawPrims);
        uint32_t drawCalls = 1;
        const auto setTexture = reinterpret_cast<SetTextureFn>(addresses.setTexture);
        if (frameRanges.empty() || !frameTextures.names) {
            if (swap.draw != swap.bound) {
                setTexture(context, swap.draw, 0);
            }
            drawPrims(context, kPrimTypeTriangleList, kTerrainVertexFormat, static_cast<uint32_t>(vertices.size()),
                      vertices.data());
            if (swap.draw != swap.bound) {
                setTexture(context, swap.bound, 0);
            }
        }
        else {
            drawCalls = 0;
            for (const PaintDrawCache::FrameRange& range : frameRanges) {
                if (range.frame < frameTextures.count) {
                    ++drawCalls;
                    setTexture(context, frameTextures.names[range.frame], 0);
                    drawPrims(context, kPrimTypeTriangleList, kTerrainVertexFormat, range.count,
                              vertices.data() + range.first);
                }
            }
            setTexture(context, swap.bound, 0);
        }
        if (request.aroundDraw) {
            request.aroundDraw(request.aroundDrawUserData, context, false);
        }

        // Put back what DrawDecals set up for this overlay.
        if (setup.paint) {
            if (driver) {
                driver->EnableVertexColors(ambientFromVertex, false);
            }
            const auto [wrapU, wrapV] = VanillaWrapModes(setup.slotFlags);
            setWrapModes(context, wrapU, wrapV, 0);
        }
        if (setup.transparency) {
            reinterpret_cast<SetTransparencyFn>(addresses.setTransparency)(context, setup.slotOpacity);
        }
        reinterpret_cast<SetDepthOffsetFn>(addresses.setDepthOffset)(context, kVanillaDecalDepthOffset);
        if (setup.texTransform || setup.vertexUv) {
            reinterpret_cast<SetTexTransform4Fn>(addresses.setTexTransform4)(context, setup.baseTexTransform,
                                                                             setup.texTransformStage);
        }
        return drawCalls;
    }

    [[nodiscard]] TerrainPaintStats::Pass StatsPass(const DrawMode mode, const TerrainPaintLayer layer) noexcept
    {
        using TerrainPaintStats::Pass;
        if (mode != DrawMode::Normal) {
            return mode == DrawMode::ShadowRecovery ? Pass::ShadowRecovery : Pass::ShadowRecoveryCapture;
        }
        return layer == TerrainPaintLayer::UnderLots     ? Pass::UnderLots
               : layer == TerrainPaintLayer::OverShadows ? Pass::OverShadows
               : layer == TerrainPaintLayer::OverSidewalks ? Pass::OverSidewalks
                                                         : Pass::OverLots;
    }
}

namespace TerrainDecal
{
    ClippedTerrainDecalRenderer::ClippedTerrainDecalRenderer(const RendererOptions options)
        : options_(options)
    {
        rowBudget_.SetFrameMs(options.paintRowBudgetMs);
    }

    void ClippedTerrainDecalRenderer::SetOptions(const RendererOptions& options) noexcept
    {
        options_ = options;
        rowBudget_.SetFrameMs(options.paintRowBudgetMs);
    }

    void ClippedTerrainDecalRenderer::BeginFrame() noexcept
    {
        rowBudget_.BeginFrame(TerrainPaintStats::NowMs());
    }

    const RendererOptions& ClippedTerrainDecalRenderer::GetOptions() const noexcept
    {
        return options_;
    }

    void ClippedTerrainDecalRenderer::SetOverlaySource(ManagedOverlaySource* const source) noexcept
    {
        source_ = source;
    }

    void ClippedTerrainDecalRenderer::ReleaseZoomTextures() noexcept
    {
        using ReleaseFn = uint32_t(__thiscall*)(cS3DTextureBinding*);
        for (const auto& [key, binding] : zoomBindings_) {
            if (binding) {
                reinterpret_cast<ReleaseFn>(releaseTextureBinding_)(binding);
            }
        }
        zoomBindings_.clear();
    }

    const std::byte* ClippedTerrainDecalRenderer::ZoomBinding(const cGZPersistResourceKey& key,
                                                             const DrawRequest& request,
                                                             const std::byte* const slotBinding)
    {
        const HookAddresses& addresses = *request.addresses;
        if (!addresses.releaseTextureBinding || !addresses.setTexture) {
            return nullptr;
        }
        const SC4CameraControlLayout* const camera = SC4CameraControl::GetActiveCameraControl();
        const uint32_t instance = camera ? TextureForZoom(key.instance, camera->zoom) : key.instance;
        if (instance == key.instance) {
            return nullptr;
        }

        const std::array<uint32_t, 3> id{key.type, key.group, instance};
        auto it = zoomBindings_.find(id);
        if (it == zoomBindings_.end()) {
            const cIS3DTextureBindingFactoryPtr factory;
            if (!factory) {
                return nullptr;
            }
            cS3DTextureBinding* binding = nullptr;
            factory->GetBinding(cGZPersistResourceKey(key.type, key.group, instance), &binding);
            releaseTextureBinding_ = addresses.releaseTextureBinding;
            it = zoomBindings_.emplace(id, binding).first;
            // Loading can bind another texture in the driver behind the draw context. Bind again.
            if (BindingFrames(slotBinding) > 0) {
                const auto setTexture = reinterpret_cast<SetTextureFn>(addresses.setTexture);
                setTexture(request.drawContext, 0, 0);
                setTexture(request.drawContext, BindingNames(slotBinding)[0], 0);
            }
        }
        return reinterpret_cast<const std::byte*>(it->second);
    }

    DrawResult ClippedTerrainDecalRenderer::Draw(const DrawRequest& request)
    {
        if (!options_.enableClippedRendering || !request.addresses || !request.overlaySlotBase || !request.drawContext) {
            return DrawResult::FallThroughToVanilla;
        }

        const OverlaySlotView slot = ReadOverlaySlotView(request.overlaySlotBase);
        if (slot.state != -1) {
            return DrawResult::FallThroughToVanilla;
        }

        uint32_t overlayId = 0;
        const bool hasOverlayId = TryResolveOverlayId(request, overlayId);
        if (!MatrixHasFiniteComponents(slot.matrix)) {
            if (FirstTime(overlayId, "nonfinite-matrix")) {
                LOG_WARN("TerrainDecalRenderer: overlay {} has a non-finite matrix, the game draws it", overlayId);
            }
            return DrawResult::FallThroughToVanilla;
        }

        ManagedOverlay managed{};
        const bool isManaged = hasOverlayId && source_ && source_->ResolveOverlay(request.overlayManager, overlayId, managed);
        const bool shadowRecovery = request.mode != DrawMode::Normal;
        if (shadowRecovery && !isManaged) {
            // Only the service's own overlays are drawn again over the shadows.
            return DrawResult::Handled;
        }

        const HookAddresses& addresses = *request.addresses;
        const TerrainGridDimensions dimensions = ReadTerrainGridDimensions(addresses);
        const TerrainDrawRect drawRect = ClampedDrawRect(slot.rect, dimensions);
        const auto* const slotBinding =
            DrawContextAccess::ReadField<const std::byte*>(request.overlaySlotBase, kSlotTextureBindingOffset);
        const std::byte* drawBinding = isManaged ? ZoomBinding(managed.textureKey, request, slotBinding) : nullptr;
        // The frame layout is the overlay's own, so a zoom texture must have as many frames.
        if (!drawBinding || BindingFrames(drawBinding) != BindingFrames(slotBinding)) {
            drawBinding = slotBinding;
        }
        const TextureSwap swap = BindingFrames(slotBinding) > 0
                                     ? TextureSwap{BindingNames(drawBinding)[0], BindingNames(slotBinding)[0]}
                                     : TextureSwap{};
        const float* const baseTexTransform = request.activeTexTransform ? request.activeTexTransform : slot.matrix;

        thread_local std::vector<PackedTerrainVertex> output;
        output.clear();

        DrawSetup setup{
            .baseTexTransform = baseTexTransform,
            .texTransformStage = request.activeTexTransformStage,
            .slotOpacity = slot.opacity,
            .slotFlags = slot.flags,
        };

        const DrawFrustum frustum(addresses, request.overlayManager, dimensions);
        const TerrainCellFlips flips(addresses, request.overlayManager, dimensions);

        if (isManaged && managed.kind == ManagedOverlay::Kind::Paint) {
            const PaintOverlay& paint = managed.paint;
            if (!paint.mesh || !paint.style || !paint.cache || request.activeTexTransformStage < 0) {
                return DrawResult::Handled;
            }
            PaintDrawCache& cache = *paint.cache;
            TerrainPaintStats::Counters statsCounters{};
            TerrainPaintStats::Counters* const stats = TerrainPaintStats::enabled ? &statsCounters : nullptr;
            const double statsStart = stats ? TerrainPaintStats::NowMs() : 0.0;
            uint32_t deferredRows = 0;
            const auto report = [&](const double submitStart) {
                const double end = TerrainPaintStats::NowMs();
                statsCounters.overlays = 1;
                statsCounters.deferredRows = deferredRows;
                statsCounters.liftMs = submitStart - statsStart - statsCounters.buildMs;
                statsCounters.submitMs = end - submitStart;
                TerrainPaintStats::Add(StatsPass(request.mode, paint.style->layer), paint.paintId,
                                       paint.style->textureCount, statsCounters);
            };
            const uint32_t frameMask = paint.textureIndex < kTerrainPaintMaxTextures
                                           ? paint.style->textureFrameMasks[paint.textureIndex]
                                           : 0u;
            const FrameTextures frameTextures = ReadFrameTextures(addresses, frameMask, drawBinding);

            // The shadow passes draw again what the decal pass before them laid.
            if (!(shadowRecovery && cache.lastDrawnValid && cache.lastDrawnPass == request.pass)) {
                const float opacity = std::clamp(paint.style->opacity, 0.0f, 1.0f);
                cache.lastDrawn.clear();
                cache.lastDrawnFrames.clear();
                if (frameTextures.frames <= 1u) {
                    LayPaint(addresses, dimensions, frustum, flips, drawRect, paint, 0u, -1, opacity, cache.lastDrawn,
                             &rowBudget_, deferredRows, stats);
                }
                else {
                    // One run of vertices per frame, so each draws with its own texture.
                    for (uint32_t rest = frameTextures.frames; rest != 0; rest &= rest - 1u) {
                        const auto frame = static_cast<uint32_t>(std::countr_zero(rest));
                        const auto first = static_cast<uint32_t>(cache.lastDrawn.size());
                        // Rows are built in the first run only.
                        LayPaint(addresses, dimensions, frustum, flips, drawRect, paint, frameTextures.frames,
                                 static_cast<int>(frame), opacity, cache.lastDrawn,
                                 rest == frameTextures.frames ? &rowBudget_ : nullptr, deferredRows, stats);
                        const auto count = static_cast<uint32_t>(cache.lastDrawn.size()) - first;
                        if (count > 0) {
                            cache.lastDrawnFrames.push_back({frame, first, count});
                        }
                    }
                }
                cache.lastDrawnPass = request.pass;
                cache.lastDrawnValid = true;
                if (deferredRows > 0 && addresses.redisplayStaticOverlay && hasOverlayId &&
                    static_cast<const std::byte*>(request.overlayManager)[kOverlayManagerDynamicFlagOffset] == std::byte{0}) {
                    // The static view keeps what it drew: have it draw this overlay again next frame,
                    // so the rows put off get built.
                    reinterpret_cast<RedisplayStaticOverlayFn>(addresses.redisplayStaticOverlay)(request.overlayManager,
                                                                                                 static_cast<int>(overlayId));
                }
            }
            const std::vector<PackedTerrainVertex>* vertices = &cache.lastDrawn;
            const float recoveryScale = request.mode == DrawMode::ShadowRecovery
                                            ? std::clamp(options_.shadowRecoveryOpacityScale, 0.0f, 1.0f)
                                            : 1.0f;
            if (recoveryScale < 1.0f) {
                output = cache.lastDrawn;
                ScaleAlpha(output, recoveryScale);
                vertices = &output;
            }
            if (vertices->empty()) {
                if (stats) {
                    report(TerrainPaintStats::NowMs());
                }
                return DrawResult::Handled;
            }

            if (paint.mesh->HasUvMap()) {
                setup.vertexUv = addresses.clearTexTransform != 0;
            }
            else {
                setup.texTransform = BuildPaintTextureTransform(baseTexTransform, slot.matrix, paint.uvFromGround);
            }
            if (!setup.texTransform && !setup.vertexUv) {
                if (FirstTime(overlayId, "paint-matrix")) {
                    LOG_WARN("TerrainDecalRenderer: paint overlay {} has a singular slot matrix", overlayId);
                }
                return DrawResult::Handled;
            }
            setup.paint = true;
            // The opacity is in the vertex alpha.
            setup.transparency = 1.0f;
            setup.depthOffset = shadowRecovery ? options_.shadowRecoveryDepthOffset
                                : paint.style->depthOffset >= 0 ? paint.style->depthOffset
                                                                : options_.customDefaultDepthOffset;
            const double submitStart = stats ? TerrainPaintStats::NowMs() : 0.0;
            const uint32_t drawCalls = Submit(request, setup, *vertices, cache.lastDrawnFrames, frameTextures, swap);
            if (stats) {
                statsCounters.drawCalls = drawCalls;
                report(submitStart);
            }
            return DrawResult::Handled;
        }

        // A decal: the game's, or one of the service's with its overrides.
        const DecalOverrides& overrides = managed.decal;
        const bool clipToWindow = isManaged && overrides.hasUvWindow && overrides.uvWindow.mode == TerrainDecalUvMode::ClipSubrect;
        const bool stretchToWindow = isManaged && overrides.hasUvWindow && overrides.uvWindow.mode == TerrainDecalUvMode::StretchSubrect;
        if (overrides.hasUvWindow && !IsValidUvWindow(overrides.uvWindow)) {
            if (FirstTime(overlayId, "bad-uv-window")) {
                LOG_WARN("TerrainDecalRenderer: overlay {} has an invalid UV window, the game draws it", overlayId);
            }
            return shadowRecovery ? DrawResult::Handled : DrawResult::FallThroughToVanilla;
        }

        const bool clipU = ShouldClipU(slot.flags) || clipToWindow;
        const bool clipV = ShouldClipV(slot.flags) || clipToWindow;
        const ClipBounds bounds = clipToWindow
                                      ? ClipBounds{overrides.uvWindow.u1, overrides.uvWindow.u2, overrides.uvWindow.v1, overrides.uvWindow.v2}
                                      : ClipBounds{};
        setup.texTransform = isManaged ? BuildDecalTextureTransform(baseTexTransform, overrides, stretchToWindow) : std::nullopt;
        if (setup.texTransform && request.activeTexTransformStage < 0) {
            if (FirstTime(overlayId, "no-tex-stage")) {
                LOG_WARN("TerrainDecalRenderer: overlay {} needs a texture transform but none was captured", overlayId);
            }
            return shadowRecovery ? DrawResult::Handled : DrawResult::FallThroughToVanilla;
        }
        if (!shadowRecovery && !clipU && !clipV && !setup.texTransform && !isManaged) {
            return DrawResult::FallThroughToVanilla;
        }

        bool loadedAnyCell = false;
        for (int cellZ = drawRect.zStart; cellZ < drawRect.zEnd; ++cellZ) {
            int x0 = drawRect.xStart;
            int x1 = drawRect.xEnd;
            if (!frustum.VisibleCells(cellZ, x0, x1)) {
                continue;
            }
            for (int cellX = x0; cellX < x1; ++cellX) {
                std::array<PackedTerrainVertex, 4> corners{};
                if (!LoadTerrainCellVertices(addresses, dimensions, cellX, cellZ, corners)) {
                    continue;
                }
                loadedAnyCell = true;

                std::array<ClipVertex, 4> quad{};
                bool finite = true;
                for (size_t i = 0; i < quad.size(); ++i) {
                    quad[i].vertex = corners[i];
                    EvaluateFootprintUv(slot.matrix, quad[i]);
                    finite = finite && HasFiniteClipUv(quad[i]);
                }
                if (!finite || !QuadMayIntersectClipBox(quad, clipU, clipV, bounds)) {
                    continue;
                }

                const std::array<size_t, 6>& triangles = CellTriangles(flips.IsFlipped(cellX, cellZ));
                if (std::all_of(quad.begin(), quad.end(), [&](const ClipVertex& v) { return IsInside(v, clipU, clipV, bounds); })) {
                    for (const size_t i : triangles) {
                        output.push_back(quad[i].vertex);
                    }
                }
                else {
                    ClipAndEmitCell(quad, triangles, clipU, clipV, bounds, output);
                }
            }
        }

        if (output.empty()) {
            // Without terrain the globals are not ready yet, and a game decal whose clip came
            // out empty is left to the game as before: let the game try either way.
            if (shadowRecovery || (loadedAnyCell && isManaged)) {
                return DrawResult::Handled;
            }
            return DrawResult::FallThroughToVanilla;
        }

        setup.depthOffset = shadowRecovery ? options_.shadowRecoveryDepthOffset
                            : overrides.depthOffset >= 0 ? overrides.depthOffset
                                                         : options_.customDefaultDepthOffset;
        if (request.mode == DrawMode::ShadowRecovery && std::isfinite(slot.opacity)) {
            setup.transparency = slot.opacity * std::clamp(options_.shadowRecoveryOpacityScale, 0.0f, 1.0f);
        }
        const FrameTextures frameTextures =
            isManaged && overrides.frame > 0 && overrides.frame < 32
                ? ReadFrameTextures(addresses, 1u << overrides.frame, drawBinding)
                : FrameTextures{};
        const PaintDrawCache::FrameRange whole{overrides.frame, 0, static_cast<uint32_t>(output.size())};
        Submit(request, setup, output, std::span(&whole, 1), frameTextures, swap);
        return DrawResult::Handled;
    }
}
