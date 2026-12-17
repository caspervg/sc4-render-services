#pragma once

#include <atomic>
#include <imgui.h>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <Windows.h>

#include "cRZBaseSystemService.h"
#include "GraphicsDriverIdentification.h"
#include "public/cIGZImGuiService.h"

class cIGZGDriver;

struct ImGuiInitSettings
{
    float fontSize = 13.0f;
    std::string fontFile;           // Empty = use built-in ProggyVector
    int fontOversample = 2;
    std::string theme = "dark";     // dark, light, classic
    bool keyboardNav = true;
    float uiScale = 1.0f;
    std::string layoutFile;         // Absolute path of the ImGui layout .ini. Empty means it is not saved.
};

// ReSharper disable once CppPolymorphicClassWithNonVirtualPublicDestructor
class ImGuiService final : public cRZBaseSystemService, public cIGZImGuiService
{
public:
    ImGuiService();
    ~ImGuiService();

    uint32_t AddRef() override;
    uint32_t Release() override;

    bool QueryInterface(uint32_t riid, void** ppvObj) override;

    void SetInitSettings(const ImGuiInitSettings& settings);
    bool Init() override;
    bool Shutdown() override;
    bool OnTick(uint32_t unknown1) override;
    bool OnIdle(uint32_t unknown1) override;

    [[nodiscard]] uint32_t GetServiceID() const override;
    [[nodiscard]] uint32_t GetApiVersion() const override;
    [[nodiscard]] void* GetContext() const override;
    bool RegisterPanel(const ImGuiPanelDesc& desc) override;
    bool UnregisterPanel(uint32_t panelId) override;
    bool SetPanelVisible(uint32_t panelId, bool visible) override;
    bool QueueRender(ImGuiRenderCallback callback, void* data, ImGuiRenderCleanup cleanup) override;
    bool AcquireD3DInterfaces(IDirect3DDevice7** outD3D, IDirectDraw7** outDD) override;
    [[nodiscard]] bool IsDeviceReady() const override;
    [[nodiscard]] uint32_t GetDeviceGeneration() const override;

    ImGuiTextureHandle CreateTexture(const ImGuiTextureDesc& desc) override;
    [[nodiscard]] void* GetTextureID(ImGuiTextureHandle handle) override;
    void ReleaseTexture(ImGuiTextureHandle handle) override;
    [[nodiscard]] bool IsTextureValid(ImGuiTextureHandle handle) const override;

    bool RegisterFont(uint32_t fontId, const char* filePath, float sizePixels) override;
    bool RegisterFont(uint32_t fontId, const void* compressedFontData, int compressedFontDataSize, float sizePixels) override;
    bool UnregisterFont(uint32_t fontId) override;
    [[nodiscard]] void* GetFont(uint32_t fontId) const override;

    bool GetActiveDriverInfo(SC4GraphicsDriverInfo& out) const override;

    ImGuiTextureHandle CreateTextureNoCopy(const ImGuiTextureDesc& desc) override;

    template <typename Fn>
    bool QueueRenderLambda(Fn&& fn) {
        using FnType = std::decay_t<Fn>;
        auto* heapFn = new (std::nothrow) FnType(std::forward<Fn>(fn));
        if (!heapFn) {
            return false;
        }
        return QueueRender(&ImGuiService::InvokeLambda_<FnType>, heapFn, &ImGuiService::DeleteLambda_<FnType>);
    }

private:
    struct PanelEntry
    {
        ImGuiPanelDesc desc;
        bool initialized;
    };

    struct ManagedFont
    {
        uint32_t id;
        ImFont* font;  // Pointer to ImFont* managed by ImGui; nullptr while registration is pending.
    };

    struct PendingFontRegistration
    {
        uint32_t id;
        float sizePixels;
        std::string filePath;
        std::vector<uint8_t> compressedData;
    };

    struct ManagedTexture
    {
        uint32_t id;
        uint32_t width;
        uint32_t height;
        uint32_t creationGeneration;
        std::vector<uint8_t> sourceData;       // RGBA32 pixel data for recreation, empty for CreateTextureNoCopy
        uint32_t driverTexture;                // cIGZGDriver texture name, 0 until created
        bool needsRecreation;
        bool pendingDestroy;

        ManagedTexture()
            : id(0)
            , width(0)
            , height(0)
            , creationGeneration(0)
            , driverTexture(0)
            , needsRecreation(false)
            , pendingDestroy(false) {}
    };

    struct RenderQueueItem
    {
        ImGuiRenderCallback callback;
        void* data;
        ImGuiRenderCleanup cleanup;
    };

    template <typename FnType>
    static void InvokeLambda_(void* data) {
        (*static_cast<FnType*>(data))();
    }

    template <typename FnType>
    static void DeleteLambda_(void* data) {
        delete static_cast<FnType*>(data);
    }

    // Replaces the game's per-frame cIGZGDriver::Flush call in cGZGraphicSystem::Draw: draws
    // ImGui over the finished frame, then presents it.
    static void __fastcall FlushHook_(cIGZGDriver* driver);
    void RenderOverlay_(cIGZGDriver* driver);
    // Builds one ImGui frame from the registered panels and the render queue. Returns false
    // when no frame was built, in which case there is nothing to render.
    bool BuildFrame_();
    void ResyncGameStateCache_();
    // Identifies the driver once per driver object and logs it.
    const IdentifiedGraphicsDriver& IdentifyDriver_(cIGZGDriver* driver) const;
    bool InstallFlushHook_();
    void RemoveFlushHook_();
    bool EnsureInitialized_();
    bool CreateContext_(HWND hwnd);
    void DestroyContext_();
    void CaptureD3DX_();
    void InitializePanels_();
    void ProcessPendingFontRegistrations_();
    void ProcessPendingTextureReleases_();
    void SortPanels_();
    bool InstallWndProcHook_(HWND hwnd);
    void RemoveWndProcHook_();
    static LRESULT CALLBACK WndProcHook(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // Texture management helpers
    bool CreateDriverTexture_(ManagedTexture& tex);
    void ReleaseDriverTexture_(ManagedTexture& tex);
    void OnDeviceLost_();
    void OnDeviceRestored_();
    void InvalidateAllTextures_();

private:
    std::vector<PanelEntry> panels_;
    mutable std::mutex panelsMutex_;

    std::vector<RenderQueueItem> renderQueue_;
    mutable std::mutex renderQueueMutex_;

    std::unordered_map<uint32_t, ManagedFont> fonts_;  // Key: font ID
    std::vector<PendingFontRegistration> pendingFontRegistrations_;
    bool fontAtlasRebuildPending_{false};
    mutable std::mutex fontsMutex_;

    std::unordered_map<uint32_t, ManagedTexture> textures_;  // Key: texture ID
    std::vector<uint32_t> pendingTextureReleaseIds_;
    mutable std::mutex texturesMutex_;

    ImGuiInitSettings initSettings_;
    HWND gameWindow_;
    WNDPROC originalWndProc_;
    std::atomic<bool> initialized_;
    std::atomic<bool> imguiInitialized_;
    cIGZGDriver* rendererDriver_;
    mutable cIGZGDriver* identifiedDriver_;
    mutable IdentifiedGraphicsDriver driverInfo_;
    bool rendererReady_;
    bool rendererFailed_;
    bool flushHookInstalled_;
    bool inFrame_;  // Between the renderer's NewFrame and RenderDrawData: driver calls are safe.
    bool hookInstalled_;
    bool warnedNoDriver_;
    bool warnedMissingWindow_;
    std::atomic<bool> deviceLost_;
    std::atomic<uint32_t> deviceGeneration_;
    uint32_t nextTextureId_;
};
