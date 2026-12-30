#pragma once

#include <chrono>
#include <optional>

namespace models { class InstanceConfig; }

namespace markdown
{
    // config must outlive the renderer's asynchronous requests (see Shutdown).
    void RenderChangelog(const std::string& markdown, const models::InstanceConfig& config);

    // Call once per frame before rendering; collect image tasks even if the
    // wizard has navigated away from the summary.
    void UpdateImages();

    // Only the active summary's deferred retries and pending tasks need a timer.
    [[nodiscard]] std::optional<std::chrono::milliseconds> ImageRedrawDelay();

    /**
     * \brief Stops accepting new changelog image downloads, cancels transfers, and waits
     *        for in-flight workers to finish.
     *
     * Must be called before curlpp::terminate() and D3D device teardown: the changelog
     * renderer keeps its image-download tasks in a function-local static object that
     * outlives main(), so without this, a background download could still be running
     * DownloadImageTexture() (which calls into libcurl and CreateWICTextureFromMemory)
     * after those globals are gone.
     */
    void Shutdown();

    /**
     * \brief Drops cached changelog image textures and waits for in-flight downloads.
     *
     * Used after a D3D device-lost recovery: the SRVs belong to the dead device.
     * Unlike \c Shutdown, new downloads are allowed afterwards so images re-fetch
     * lazily on the next render.
     */
    void InvalidateDeviceResources();
}

namespace ui
{
    enum class Theme { Dark, Light };

    /**
     * \brief Applies the Fluent-inspired ImGui palette and shape metrics for the given theme.
     *        Safe to call multiple times (e.g. on WM_DPICHANGED or WM_SETTINGCHANGE) without
     *        accumulating size scaling.
     */
    void ApplyImGuiStyle(Theme theme, float scale = 1.0f);

    void LoadFonts(HINSTANCE hInstance, float sizePixels = 16.0f, float scale = 1.0f);
    void IndeterminateProgressBar(const ImVec2& size_arg);

    /**
     * \brief Returns the cursor X position that right-aligns a regular ImGui::Button
     *        with the given label inside the current window's right padding edge.
     *        Accounts for FramePadding so the result is safe at any DPI scale.
     */
    float RightAlignButtonX(const char* label);
}
