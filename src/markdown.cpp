#include "pch.h"
#include "Util.h"
#include "Http.h"
#include "InstanceConfig.hpp"
#include "Raii.h"
#include "imgui_md.h"

#include <directxtk/WICTextureLoader.h>
#include <winrt/base.h>

using namespace DirectX;


// Fonts shared throughout app
ImFont* G_Font_H1 = nullptr;
ImFont* G_Font_H2 = nullptr;
ImFont* G_Font_H3 = nullptr;
ImFont* G_Font_Default = nullptr;
ImFont* G_Font_Bold = nullptr;

extern winrt::com_ptr<ID3D11Device> g_pd3dDevice;

namespace
{
struct D3DResource
{
    winrt::com_ptr<ID3D11ShaderResourceView> view;
    uint32_t width;
    uint32_t height;
};

bool IsImageContentType(const web::HttpHeaders& headers)
{
    const auto it = headers.find("content-type");
    if (it == headers.end())
        return false;
    auto type = std::string_view(it->second);
    type = type.substr(0, type.find(';'));
    const auto end = type.find_last_not_of(" \t");
    if (end == std::string_view::npos)
        return false;
    type = type.substr(0, end + 1);
    constexpr std::string_view prefix = "image/";
    if (type.size() <= prefix.size())
        return false;
    const auto lower = [](char ch) { return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch; };
    return std::ranges::equal(type.substr(0, prefix.size()), prefix,
                             [&](char a, char b) { return lower(a) == b; }) &&
           std::ranges::all_of(type.substr(prefix.size()), [](char ch) {
               return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                      (ch >= '0' && ch <= '9') || std::string_view("!#$%&'+-.^_`|~").find(ch) != std::string_view::npos;
           });
}

struct changelog final : imgui_md
{
    using Clock = std::chrono::steady_clock;
    static constexpr size_t MaxConcurrentDownloads = 3;
    static constexpr size_t MaxCachedTextures = 16;
    static constexpr size_t MaxFailedUrls = 256;
    static constexpr size_t MaxImageBytes = 6 * 1024 * 1024;
    static constexpr uint32_t MaxImageDimension = 2048;
    static constexpr int MaxAttempts = 2;
    static constexpr auto RetryDelay = std::chrono::seconds(3);

    struct FailedImage
    {
        int attempts = 0;
        Clock::time_point retryAfter{};
    };

    struct CachedImage
    {
        D3DResource texture;
        int lastUsedFrame;
    };

    std::map<std::string, CachedImage> images;
    std::map<std::string, FailedImage> imageFailures;
    std::map<std::string, std::future<std::optional<D3DResource>>> imageDownloadTasks;
    std::optional<Clock::time_point> visibleRetry;
    int lastImageUpdateFrame = -1;
    const models::InstanceConfig* config = nullptr;
    std::stop_source downloadStop;
    bool shuttingDown = false;

    ImFont* get_font() const override
    {
        switch (m_hlevel)
        {
            case 1:
                return G_Font_H1;
            case 2:
                return G_Font_H2;
            case 3:
                return G_Font_H3;
            default:
            case 0:
                return (m_is_table_header || m_is_strong) ? G_Font_Bold : G_Font_Default;
        }
    }

    ImVec4 get_color() const override
    {
        if (!m_href.empty())
        {
            // ImGuiCol_NavHighlight is repurposed as a theme-aware hyperlink colour
            // (see ApplyImGuiStyle).  It is always legible on both dark and light
            // backgrounds regardless of the user's accent colour choice.
            return ImGui::GetStyle().Colors[ImGuiCol_NavHighlight];
        }

        return ImGui::GetStyle().Colors[ImGuiCol_Text];
    }

    void open_url(std::string_view url) const override
    {
        (void)winapi::OpenExternalUrl(url);
    }

    static std::optional<D3DResource> DownloadImageTexture(
        const std::string& url, const models::InstanceConfig& config,
        const winrt::com_ptr<ID3D11Device>& device, std::stop_token stop)
    {
        if (stop.stop_requested())
            return std::nullopt;
        auto opts = config.BuildBaseHttpOptions(url);
        if (stop.stop_requested())
            return std::nullopt;
        opts.allowLoopbackHttp = false;
        opts.connectTimeoutSecs = 5;
        opts.totalTimeoutSecs = 10;

        std::string body;
        auto transfer = web::StreamHttpGet(url, opts, {
            .write = [&](long status, const web::HttpHeaders& headers, std::string_view bytes) {
                if (stop.stop_requested() || status != web::HttpStatus::Ok ||
                    !IsImageContentType(headers) || bytes.size() > MaxImageBytes - body.size())
                    return false;
                body.append(bytes);
                return true;
            },
            .progress = [stop](curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
                return stop.stop_requested() ? 1 : 0;
            },
            .maxTransferBytes = MaxImageBytes,
        });

        if (stop.stop_requested() || !transfer || transfer->transferCode != CURLE_OK ||
            transfer->httpCode != web::HttpStatus::Ok || body.empty() || !IsImageContentType(transfer->headers))
            return std::nullopt;

        const winapi::ScopedComInit apartment(COINIT_MULTITHREADED);
        if (FAILED(apartment.result()) && apartment.result() != RPC_E_CHANGED_MODE)
            return std::nullopt;

        winrt::com_ptr<ID3D11Resource> resource;
        winrt::com_ptr<ID3D11ShaderResourceView> view;
        const HRESULT hr = CreateWICTextureFromMemoryEx(
            device.get(), reinterpret_cast<const uint8_t*>(body.data()), body.size(),
            MaxImageDimension, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0,
            WIC_LOADER_FORCE_RGBA32, resource.put(), view.put());
        if (FAILED(hr) || !resource || !view)
            return std::nullopt;

        const auto texture = resource.try_as<ID3D11Texture2D>();
        if (!texture)
            return std::nullopt;
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (desc.Width == 0 || desc.Height == 0 ||
            desc.Width > MaxImageDimension || desc.Height > MaxImageDimension)
            return std::nullopt;
        return D3DResource{std::move(view), desc.Width, desc.Height};
    }

    void CollectFinishedDownloads()
    {
        const int frame = ImGui::GetFrameCount();
        if (lastImageUpdateFrame == frame)
            return;
        lastImageUpdateFrame = frame;
        visibleRetry.reset();
        for (auto it = imageDownloadTasks.begin(); it != imageDownloadTasks.end();)
        {
            if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            {
                ++it;
                continue;
            }
            auto task = imageDownloadTasks.extract(it++);
            try
            {
                if (auto resource = task.mapped().get())
                {
                    images.emplace(task.key(), CachedImage{std::move(*resource), frame});
                    imageFailures.erase(task.key());
                    continue;
                }
            }
            catch (...)
            {
                spdlog::warn("Markdown image task failed with an exception");
            }
            imageFailures.at(task.key()).retryAfter = Clock::now() + RetryDelay;
        }
    }

    void ScheduleRetry(Clock::time_point when)
    {
        if (!visibleRetry || when < *visibleRetry)
            visibleRetry = when;
    }

    std::optional<std::chrono::milliseconds> ImageRedrawDelay() const
    {
        using namespace std::chrono;
        std::optional<milliseconds> delay;
        if (!imageDownloadTasks.empty())
            delay = milliseconds(100);
        if (visibleRetry)
        {
            const auto retryDelay = (std::max)(milliseconds::zero(), ceil<milliseconds>(*visibleRetry - Clock::now()));
            delay = delay ? (std::min)(*delay, retryDelay) : retryDelay;
        }
        return delay;
    }

    const D3DResource* GetImageTexture(const std::string& url)
    {
        const int frame = ImGui::GetFrameCount();
        if (const auto it = images.find(url); it != images.end())
        {
            it->second.lastUsedFrame = frame;
            return &it->second.texture;
        }
        if (shuttingDown || !config || !g_pd3dDevice || url.size() > 4096 ||
            imageDownloadTasks.size() >= MaxConcurrentDownloads || imageDownloadTasks.contains(url))
            return nullptr;

        auto failure = imageFailures.find(url);
        if (failure == imageFailures.end())
        {
            if (imageFailures.size() >= MaxFailedUrls)
                return nullptr;
            if (!web::IsAllowedDownloadUrl(url))
            {
                imageFailures.try_emplace(url, FailedImage{MaxAttempts});
                return nullptr;
            }
        }
        else
        {
            if (failure->second.attempts >= MaxAttempts)
                return nullptr;
            if (Clock::now() < failure->second.retryAfter)
            {
                ScheduleRetry(failure->second.retryAfter);
                return nullptr;
            }
        }

        if (images.size() + imageDownloadTasks.size() >= MaxCachedTextures)
        {
            const auto oldest = std::ranges::min_element(images, {}, [](const auto& entry) {
                return entry.second.lastUsedFrame;
            });
            // Never drop a texture referenced by a draw list in this frame, or
            // displace one in use by the previously rendered changelog.
            if (oldest == images.end() || oldest->second.lastUsedFrame >= frame - 1)
                return nullptr;
            images.erase(oldest);
        }

        if (failure == imageFailures.end())
            failure = imageFailures.try_emplace(url).first;
        ++failure->second.attempts;
        auto task = imageDownloadTasks.try_emplace(url).first;
        try
        {
            task->second = std::async(std::launch::async, &changelog::DownloadImageTexture,
                                      url, std::cref(*config), g_pd3dDevice, downloadStop.get_token());
        }
        catch (...)
        {
            imageDownloadTasks.erase(task);
            failure->second.retryAfter = Clock::now() + RetryDelay;
            if (failure->second.attempts < MaxAttempts)
                ScheduleRetry(failure->second.retryAfter);
            spdlog::warn("Could not start Markdown image task");
        }
        return nullptr;
    }

    void InvalidateDeviceResources()
    {
        downloadStop.request_stop();
        for (auto& [url, task] : imageDownloadTasks)
        {
            task.wait();
            imageFailures.erase(url); // cancellation is not a failed download
        }
        imageDownloadTasks.clear();
        images.clear();
        visibleRetry.reset();
        if (!shuttingDown)
            downloadStop = std::stop_source{};
    }

    void Shutdown()
    {
        shuttingDown = true;
        InvalidateDeviceResources();
        imageFailures.clear();
    }

    bool get_image(image_info& nfo) override
    {
        if (const auto* texture = GetImageTexture(m_img_href))
        {
            nfo.texture_id = reinterpret_cast<ImTextureID>(texture->view.get());
            nfo.size = {static_cast<float>(texture->width), static_cast<float>(texture->height)};
            nfo.uv0 = {0, 0};
            nfo.uv1 = {1, 1};
            nfo.col_tint = {1, 1, 1, 1};
            nfo.col_border = {0, 0, 0, 0};
            return true;
        }

        return false;
    }
};
    // Function-local static: outlives main(), which is exactly why its image-download
    // tasks need an explicit Shutdown() call before curlpp/D3D teardown (see markdown::Shutdown).
    changelog& GetChangelogInstance()
    {
        static changelog cl_render;
        return cl_render;
    }
}

/**
 * \brief Parses a provided Markdown body string and renders it onto an ImGui widget.
 * \param markdown The Markdown document body.
 */
void markdown::RenderChangelog(const std::string& markdown, const models::InstanceConfig& config)
{
    auto& renderer = GetChangelogInstance();
    renderer.CollectFinishedDownloads();
    renderer.config = &config;
    const auto clearConfig = sg::make_scope_guard([&renderer]() noexcept { renderer.config = nullptr; });
    renderer.print(markdown.data(), markdown.data() + markdown.size());
}

void markdown::UpdateImages()
{
    GetChangelogInstance().CollectFinishedDownloads();
}

std::optional<std::chrono::milliseconds> markdown::ImageRedrawDelay()
{
    return GetChangelogInstance().ImageRedrawDelay();
}

void markdown::Shutdown()
{
    GetChangelogInstance().Shutdown();
}

void markdown::InvalidateDeviceResources()
{
    GetChangelogInstance().InvalidateDeviceResources();
}
