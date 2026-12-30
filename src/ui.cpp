#include "pch.h"
#include "Common.h"
#include "Util.h"
#include <imgui_internal.h>
#include <shlobj.h>
#include <wincodec.h>
#include <array>
#include <memory>
#include <utility>


extern ImFont* G_Font_H1;
extern ImFont* G_Font_H2;
extern ImFont* G_Font_H3;
extern ImFont* G_Font_Default;
extern ImFont* G_Font_Bold;


/**
 * \brief Applies a Windows 11 Fluent-inspired palette and shape metrics.
 *        Safe to call multiple times (e.g. on WM_DPICHANGED / WM_SETTINGCHANGE)
 *        without accumulating size scaling.
 */
void ui::ApplyImGuiStyle(Theme theme, float scale)
{
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle();

    const ImVec4 accent        = winapi::GetAccentColor();
    const ImVec4 accentHovered = winapi::GetAccentColorHovered();
    const ImVec4 accentActive  = winapi::GetAccentColorActive();

    auto& c = style.Colors;

    if (theme == Theme::Dark)
    {
        ImGui::StyleColorsDark(&style);

        // Fluent neutral dark surfaces
        // Base:#202020  Card:#272727  Control:#2D2D2D  Hover:#383838  Press:#2A2A2A
        c[ImGuiCol_WindowBg]          = ImVec4{0.125f, 0.125f, 0.125f, 1.000f}; // #202020
        c[ImGuiCol_ChildBg]           = ImVec4{0.153f, 0.153f, 0.153f, 1.000f}; // #272727
        c[ImGuiCol_PopupBg]           = ImVec4{0.153f, 0.153f, 0.153f, 0.980f};
        c[ImGuiCol_MenuBarBg]         = ImVec4{0.153f, 0.153f, 0.153f, 1.000f};

        // Borders — subtle white ~8 %
        c[ImGuiCol_Border]            = ImVec4{1.000f, 1.000f, 1.000f, 0.078f};
        c[ImGuiCol_BorderShadow]      = ImVec4{0.000f, 0.000f, 0.000f, 0.000f};

        // Text
        c[ImGuiCol_Text]              = ImVec4{1.000f, 1.000f, 1.000f, 1.000f};
        c[ImGuiCol_TextDisabled]      = ImVec4{1.000f, 1.000f, 1.000f, 0.361f};

        // Frame / input backgrounds
        c[ImGuiCol_FrameBg]           = ImVec4{0.176f, 0.176f, 0.176f, 1.000f}; // #2D2D2D
        c[ImGuiCol_FrameBgHovered]    = ImVec4{0.220f, 0.220f, 0.220f, 1.000f};
        c[ImGuiCol_FrameBgActive]     = ImVec4{0.165f, 0.165f, 0.165f, 1.000f};

        // Title bar
        c[ImGuiCol_TitleBg]           = ImVec4{0.125f, 0.125f, 0.125f, 1.000f};
        c[ImGuiCol_TitleBgActive]     = ImVec4{0.153f, 0.153f, 0.153f, 1.000f};
        c[ImGuiCol_TitleBgCollapsed]  = ImVec4{0.125f, 0.125f, 0.125f, 1.000f};

        // Buttons — Fluent "Subtle" button
        c[ImGuiCol_Button]            = ImVec4{0.196f, 0.196f, 0.196f, 1.000f}; // #323232
        c[ImGuiCol_ButtonHovered]     = ImVec4{0.220f, 0.220f, 0.220f, 1.000f}; // #383838
        c[ImGuiCol_ButtonActive]      = ImVec4{0.165f, 0.165f, 0.165f, 1.000f}; // #2A2A2A

        // Headers
        c[ImGuiCol_Header]            = ImVec4{0.196f, 0.196f, 0.196f, 1.000f};
        c[ImGuiCol_HeaderHovered]     = ImVec4{0.220f, 0.220f, 0.220f, 1.000f};
        c[ImGuiCol_HeaderActive]      = ImVec4{0.165f, 0.165f, 0.165f, 1.000f};

        // Scrollbar
        c[ImGuiCol_ScrollbarBg]            = ImVec4{0.125f, 0.125f, 0.125f, 1.000f};
        c[ImGuiCol_ScrollbarGrab]          = ImVec4{1.000f, 1.000f, 1.000f, 0.200f};
        c[ImGuiCol_ScrollbarGrabHovered]   = ImVec4{1.000f, 1.000f, 1.000f, 0.350f};
        c[ImGuiCol_ScrollbarGrabActive]    = ImVec4{1.000f, 1.000f, 1.000f, 0.500f};

        // Separator
        c[ImGuiCol_Separator]         = ImVec4{1.000f, 1.000f, 1.000f, 0.078f};

        // Resize grip
        c[ImGuiCol_ResizeGrip]        = ImVec4{1.000f, 1.000f, 1.000f, 0.050f};
        c[ImGuiCol_ResizeGripHovered] = ImVec4{1.000f, 1.000f, 1.000f, 0.150f};
        c[ImGuiCol_ResizeGripActive]  = ImVec4{1.000f, 1.000f, 1.000f, 0.250f};

        // Tabs
        c[ImGuiCol_Tab]               = ImVec4{0.153f, 0.153f, 0.153f, 1.000f};
        c[ImGuiCol_TabHovered]        = ImVec4{0.220f, 0.220f, 0.220f, 1.000f};
        c[ImGuiCol_TabActive]         = ImVec4{0.196f, 0.196f, 0.196f, 1.000f};
        c[ImGuiCol_TabUnfocused]      = ImVec4{0.153f, 0.153f, 0.153f, 1.000f};
        c[ImGuiCol_TabUnfocusedActive]= ImVec4{0.176f, 0.176f, 0.176f, 1.000f};
    }
    else // Theme::Light
    {
        ImGui::StyleColorsLight(&style);

        // Fluent neutral light surfaces
        // Base:#F3F3F3  Card:#FBFBFB  Control:#FFFFFF  Hover:#F5F5F5  Press:#EFEFEF
        c[ImGuiCol_WindowBg]          = ImVec4{0.953f, 0.953f, 0.953f, 1.000f}; // #F3F3F3
        c[ImGuiCol_ChildBg]           = ImVec4{0.984f, 0.984f, 0.984f, 1.000f}; // #FBFBFB
        c[ImGuiCol_PopupBg]           = ImVec4{0.984f, 0.984f, 0.984f, 0.980f};
        c[ImGuiCol_MenuBarBg]         = ImVec4{0.984f, 0.984f, 0.984f, 1.000f};

        // Borders — subtle black ~8 %
        c[ImGuiCol_Border]            = ImVec4{0.000f, 0.000f, 0.000f, 0.078f};
        c[ImGuiCol_BorderShadow]      = ImVec4{0.000f, 0.000f, 0.000f, 0.000f};

        // Text
        c[ImGuiCol_Text]              = ImVec4{0.102f, 0.102f, 0.102f, 1.000f}; // #1A1A1A
        c[ImGuiCol_TextDisabled]      = ImVec4{0.000f, 0.000f, 0.000f, 0.361f};

        // Frame / input backgrounds
        c[ImGuiCol_FrameBg]           = ImVec4{1.000f, 1.000f, 1.000f, 1.000f}; // #FFFFFF
        c[ImGuiCol_FrameBgHovered]    = ImVec4{0.961f, 0.961f, 0.961f, 1.000f}; // #F5F5F5
        c[ImGuiCol_FrameBgActive]     = ImVec4{0.937f, 0.937f, 0.937f, 1.000f}; // #EFEFEF

        // Title bar
        c[ImGuiCol_TitleBg]           = ImVec4{0.953f, 0.953f, 0.953f, 1.000f};
        c[ImGuiCol_TitleBgActive]     = ImVec4{0.984f, 0.984f, 0.984f, 1.000f};
        c[ImGuiCol_TitleBgCollapsed]  = ImVec4{0.953f, 0.953f, 0.953f, 1.000f};

        // Buttons — Fluent "Subtle" button
        c[ImGuiCol_Button]            = ImVec4{0.984f, 0.984f, 0.984f, 1.000f}; // #FBFBFB
        c[ImGuiCol_ButtonHovered]     = ImVec4{0.941f, 0.941f, 0.941f, 1.000f}; // #F0F0F0
        c[ImGuiCol_ButtonActive]      = ImVec4{0.898f, 0.898f, 0.898f, 1.000f}; // #E5E5E5

        // Headers
        c[ImGuiCol_Header]            = ImVec4{0.984f, 0.984f, 0.984f, 1.000f};
        c[ImGuiCol_HeaderHovered]     = ImVec4{0.941f, 0.941f, 0.941f, 1.000f};
        c[ImGuiCol_HeaderActive]      = ImVec4{0.898f, 0.898f, 0.898f, 1.000f};

        // Scrollbar
        c[ImGuiCol_ScrollbarBg]            = ImVec4{0.953f, 0.953f, 0.953f, 1.000f};
        c[ImGuiCol_ScrollbarGrab]          = ImVec4{0.000f, 0.000f, 0.000f, 0.200f};
        c[ImGuiCol_ScrollbarGrabHovered]   = ImVec4{0.000f, 0.000f, 0.000f, 0.350f};
        c[ImGuiCol_ScrollbarGrabActive]    = ImVec4{0.000f, 0.000f, 0.000f, 0.500f};

        // Separator
        c[ImGuiCol_Separator]         = ImVec4{0.000f, 0.000f, 0.000f, 0.078f};

        // Resize grip
        c[ImGuiCol_ResizeGrip]        = ImVec4{0.000f, 0.000f, 0.000f, 0.050f};
        c[ImGuiCol_ResizeGripHovered] = ImVec4{0.000f, 0.000f, 0.000f, 0.150f};
        c[ImGuiCol_ResizeGripActive]  = ImVec4{0.000f, 0.000f, 0.000f, 0.250f};

        // Tabs
        c[ImGuiCol_Tab]               = ImVec4{0.984f, 0.984f, 0.984f, 1.000f};
        c[ImGuiCol_TabHovered]        = ImVec4{0.941f, 0.941f, 0.941f, 1.000f};
        c[ImGuiCol_TabActive]         = ImVec4{0.961f, 0.961f, 0.961f, 1.000f};
        c[ImGuiCol_TabUnfocused]      = ImVec4{0.984f, 0.984f, 0.984f, 1.000f};
        c[ImGuiCol_TabUnfocusedActive]= ImVec4{0.969f, 0.969f, 0.969f, 1.000f};
    }

    // Accent-colored tokens shared by both themes
    c[ImGuiCol_SliderGrab]           = ImVec4{accent.x, accent.y, accent.z, 0.700f};
    c[ImGuiCol_SliderGrabActive]     = accent;
    c[ImGuiCol_CheckMark]            = accent;
    c[ImGuiCol_SeparatorHovered]     = accentHovered;
    c[ImGuiCol_SeparatorActive]      = accent;
    c[ImGuiCol_PlotHistogram]        = accent;
    c[ImGuiCol_PlotHistogramHovered] = accentHovered;

    // Repurpose ImGuiCol_NavHighlight (keyboard-nav, unused in this app) as a
    // theme-aware hyperlink colour.  Values match the Windows 11 Fluent spec:
    //   Dark  → #60CDFF  (light sky-blue — legible on all dark surfaces)
    //   Light → #0067C0  (deep azure    — legible on all light surfaces)
    c[ImGuiCol_NavHighlight] = (theme == Theme::Dark)
        ? ImVec4{0.376f, 0.804f, 1.000f, 1.0f}   // #60CDFF
        : ImVec4{0.000f, 0.404f, 0.753f, 1.0f};  // #0067C0

    // Fluent Win11 shape metrics — identical for both themes
    style.WindowRounding    = 8.0f;
    style.ChildRounding     = 8.0f;
    style.FrameRounding     = 4.0f;
    style.PopupRounding     = 8.0f;
    style.GrabRounding      = 4.0f;
    style.TabRounding       = 4.0f;
    style.ScrollbarRounding = 4.0f;

    style.FrameBorderSize  = 1.0f;
    style.WindowBorderSize = 1.0f;
    style.PopupBorderSize  = 1.0f;

    style.WindowPadding    = ImVec2{16.0f, 16.0f};
    style.FramePadding     = ImVec2{12.0f,  6.0f};
    style.ItemSpacing      = ImVec2{ 8.0f,  8.0f};
    style.ItemInnerSpacing = ImVec2{ 6.0f,  6.0f};
    style.ScrollbarSize    = 12.0f;
    style.GrabMinSize      = 10.0f;

    style.ScaleAllSizes(scale);
}

/**
 * \brief Loads fonts used in UI and Markdown widget.
 *
 * Font priority for body (regular):
 *   1. Segoe UI Variable Text  (Win11, SegoeUIVariable-Text.ttf)
 *   2. Segoe UI                (Win10+, segoeui.ttf)
 *   3. Embedded Ruda Regular, then ImGui's built-in font
 *
 * Font priority for bold/headings:
 *   1. Segoe UI Variable Display (Win11, SegoeUIVariable-Display.ttf)
 *   2. Segoe UI Bold             (segoeuib.ttf)
 *   3. Embedded Ruda Bold, then ImGui's built-in font
 *
 * Icon (Fork Awesome) and Segoe UI Emoji glyphs are merged into every slot.
 * Safe to call multiple times (e.g. on WM_DPICHANGED).
 */
void ui::LoadFonts(HINSTANCE hInstance, const float sizePixels, float scale)
{
    namespace fs = std::filesystem;

    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    PWSTR path = nullptr;
    const HRESULT fontsResult = SHGetKnownFolderPath(FOLDERID_Fonts, KF_FLAG_DEFAULT, nullptr, &path);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> knownFonts(path, CoTaskMemFree);
    if (FAILED(fontsResult))
        spdlog::warn("Could not locate Windows Fonts folder: {:#010x}", static_cast<unsigned>(fontsResult));
    const auto findSystemFont = [&](const wchar_t* name) -> fs::path {
        if (FAILED(fontsResult) || !knownFonts)
            return {};
        const auto candidate = fs::path(knownFonts.get()) / name;
        std::error_code ec;
        return fs::is_regular_file(candidate, ec) ? candidate : fs::path{};
    };

    auto regularFont = findSystemFont(L"SegoeUIVariable-Text.ttf");
    if (regularFont.empty())
        regularFont = findSystemFont(L"segoeui.ttf");
    auto boldFont = findSystemFont(L"SegoeUIVariable-Display.ttf");
    if (boldFont.empty())
        boldFont = findSystemFont(L"segoeuib.ttf");
    const auto emojiFontFile = findSystemFont(L"seguiemj.ttf").u8string();

    struct FontResource
    {
        void* data = nullptr;
        int size = 0;
    };
    const auto loadEmbeddedFont = [&](int id) -> FontResource {
        const HRSRC res = FindResourceW(hInstance, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(8)); // RT_FONT
        if (res)
        {
            const DWORD size = SizeofResource(hInstance, res);
            if (size > 100 && std::in_range<int>(size))
                if (const HGLOBAL loaded = LoadResource(hInstance, res))
                    if (void* data = LockResource(loaded))
                        return {data, static_cast<int>(size)};
        }
        spdlog::warn("Embedded font resource {} is missing or unreadable", id);
        return {};
    };
    const auto rudaBold = loadEmbeddedFont(IDR_FONT_RUDA_BOLD);
    const auto rudaRegular = loadEmbeddedFont(IDR_FONT_RUDA_REGULAR);
    const auto icons = loadEmbeddedFont(IDR_FONT_FK);

    // Shared font configs
    ImFontConfig base_cfg;
    base_cfg.FontDataOwnedByAtlas = false;
    base_cfg.OversampleH = 1;
    base_cfg.OversampleV = 1;
    ImFontConfig file_cfg = base_cfg;
    file_cfg.FontDataOwnedByAtlas = true;
    file_cfg.Flags |= ImFontFlags_NoLoadError;

    static constexpr ImWchar fk_range[] = {ICON_MIN_FK, ICON_MAX_FK, 0};
    static constexpr ImWchar emj_range[] = {
        0x200D, 0x200D, 0x203C, 0x203C, 0x2049, 0x2049, 0x20E3, 0x20E3,
        0x2122, 0x2122, 0x2139, 0x2139,
        0x2194, 0x2199, 0x21A9, 0x21AA, 0x231A, 0x231B, 0x2328, 0x2328,
        0x23CF, 0x23CF, 0x23E9, 0x23FA, 0x24C2, 0x24C2, 0x25AA, 0x25AB,
        0x25B6, 0x25B6, 0x25C0, 0x25C0, 0x25FB, 0x27BF, 0x2934, 0x2935,
        0x2B05, 0x2B07, 0x2B1B, 0x2B1C, 0x2B50, 0x2B50, 0x2B55, 0x2B55,
        0x3030, 0x3030, 0x303D, 0x303D, 0x3297, 0x3297, 0x3299, 0x3299, 0xFE0E, 0xFE0F,
#ifdef IMGUI_USE_WCHAR32
        0x1F000, 0x1FAFF,
#endif
        0
    };
    // ImGui 1.92's dynamic atlas uses GlyphExcludeRanges for on-demand
    // lookup. The legacy ranges argument only controls eager preloading.
    static constexpr auto emj_excluded = [] {
        std::array<ImWchar, std::size(emj_range) + 2> excluded{};
        unsigned begin = 1;
        size_t out = 0;
        for (size_t i = 0; emj_range[i] != 0; i += 2)
        {
            if (begin < emj_range[i])
            {
                excluded[out++] = static_cast<ImWchar>(begin);
                excluded[out++] = static_cast<ImWchar>(emj_range[i] - 1);
            }
            begin = emj_range[i + 1] + 1;
        }
        excluded[out++] = static_cast<ImWchar>(begin);
        excluded[out] = IM_UNICODE_CODEPOINT_MAX;
        return excluded;
    }();
    static_assert(emj_excluded.size() <= 65); // ImGui permits at most 64 values plus the terminator.

    ImFontConfig fk_cfg;
    fk_cfg.FontDataOwnedByAtlas = false;
    fk_cfg.MergeMode = true;

    ImFontConfig emj_cfg;
    emj_cfg.OversampleH = emj_cfg.OversampleV = 1;
    emj_cfg.MergeMode = true;
    emj_cfg.Flags |= ImFontFlags_NoLoadError;
    emj_cfg.FontLoaderFlags |= ImGuiFreeTypeBuilderFlags_LoadColor;
    emj_cfg.GlyphExcludeRanges = emj_excluded.data();

    // Helper: add a regular or bold font slot at a given size multiplier.
    // Loads from a system file path when available, otherwise falls back to
    // embedded Ruda memory data. Merges Fork Awesome icons and (optionally) emoji.
    const auto addFontSlot = [&](const fs::path& sysPath, const FontResource& ruda,
                                 float sizeMul) -> ImFont*
    {
        const float sz = scale * sizePixels * sizeMul;
        fk_cfg.GlyphMinAdvanceX = sz;

        ImFont* font = nullptr;
        if (!sysPath.empty())
        {
            const auto utf8 = sysPath.u8string();
            font = io.Fonts->AddFontFromFileTTF(reinterpret_cast<const char*>(utf8.c_str()), sz, &file_cfg);
        }
        if (!font && ruda.data)
        {
            font = io.Fonts->AddFontFromMemoryTTF(ruda.data, ruda.size, sz, &base_cfg);
        }
        if (!font)
        {
            ImFontConfig fallback;
            fallback.SizePixels = sz;
            font = io.Fonts->AddFontDefault(&fallback);
        }

        // Merge Fork Awesome icons
        if (font && icons.data)
            io.Fonts->AddFontFromMemoryTTF(icons.data, icons.size, sz, &fk_cfg, fk_range);

        // Merge color emoji (optional — file may not exist)
        if (font && !emojiFontFile.empty())
        {
            io.Fonts->AddFontFromFileTTF(reinterpret_cast<const char*>(emojiFontFile.c_str()), sz, &emj_cfg, emj_range);
        }

        return font;
    };

    // Default body font (regular, 1×)
    G_Font_Default = addFontSlot(regularFont, rudaRegular, 1.0f);

    // Bold font (1×)
    G_Font_Bold = addFontSlot(boldFont, rudaBold, 1.0f);

    // Heading H3 = bold 1.0× (same size as body, but bold face)
    G_Font_H3 = G_Font_Bold;

    // Heading H2 = bold 1.2×
    G_Font_H2 = addFontSlot(boldFont, rudaBold, 1.2f);

    // Heading H1 = bold 1.5×
    G_Font_H1 = addFontSlot(boldFont, rudaBold, 1.5f);

    io.FontDefault = G_Font_Default;
}

float ui::RightAlignButtonX(const char* label)
{
    const ImGuiStyle& s = ImGui::GetStyle();
    const float buttonWidth = ImGui::CalcTextSize(label, nullptr, true).x + s.FramePadding.x * 2.0f;
    return ImGui::GetWindowWidth() - s.WindowPadding.x - buttonWidth;
}

extern bool g_AnimationActive;

/**
 * \brief https://github.com/ocornut/imgui/issues/5370#issuecomment-1145917633
 */
void ui::IndeterminateProgressBar(const ImVec2& size_arg)
{
    using namespace ImGui;
    g_AnimationActive = true;

    ImGuiContext& g = *GImGui;
    ImGuiWindow* window = GetCurrentWindow();
    if (window->SkipItems) return;

    ImGuiStyle& style = g.Style;
    ImVec2 size = CalcItemSize(size_arg, CalcItemWidth(), g.FontSize + style.FramePadding.y * 2.0f);
    ImVec2 pos = window->DC.CursorPos;
    ImRect bb(pos.x, pos.y, pos.x + size.x, pos.y + size.y);
    ItemSize(size);
    if (!ItemAdd(bb, 0)) return;

    constexpr float speed = 0.8f; // cycles per second, independent of DPI
    const float phase = ImFmod((float)g.Time * speed, 1.0f);
    const float width_normalized = 0.2f;
    float t0 = phase * (1.0f + width_normalized) - width_normalized;
    float t1 = t0 + width_normalized;

    RenderFrame(bb.Min, bb.Max, GetColorU32(ImGuiCol_FrameBg), true, style.FrameRounding);
    bb.Expand(ImVec2(-style.FrameBorderSize, -style.FrameBorderSize));
    {
        ImVec2 fill_min(ImLerp(bb.Min.x, bb.Max.x, t0), bb.Min.y);
        ImVec2 fill_max(ImLerp(bb.Min.x, bb.Max.x, t1), bb.Max.y);
        window->DrawList->PushClipRect(bb.Min, bb.Max, true);
        window->DrawList->AddRectFilled(fill_min, fill_max, GetColorU32(ImGuiCol_PlotHistogram), style.FrameRounding);
        window->DrawList->PopClipRect();
    }
}
