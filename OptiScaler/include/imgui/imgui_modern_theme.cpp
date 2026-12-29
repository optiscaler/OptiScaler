#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif

#include "imgui_modern_theme.h"
#include "imgui_modern_font.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <vector>

namespace
{
using ModernTheme::Color;
using ModernTheme::Frame;
using ModernTheme::Units;

bool s_active = false;
int s_scale = 1;
bool s_defaultButton = false;
bool s_itemHighlighted = false;

ImFont* s_font = nullptr;
ImFont* s_boldFont = nullptr;

ImU32 s_palette[(int) Color::COUNT] = {};

struct Page
{
    ImRect rect;
    ImGuiWindow* window;
};

ImRect s_pageRect;         // Left by the last TabStrip for BeginPage
std::vector<Page> s_pages; // Between BeginPage and EndPage

// Redraw of the page after a tab switch, one step per frame like a slow GDI repaint.
// The time limit finishes it early at low framerates, at 30 fps only two frames are incomplete
constexpr int redrawSteps = 8;
constexpr float redrawTimeLimit = 0.1f;

// Kept in the storage of the window with the tabs, so every window can have its own
const ImGuiID shownPageKey = ImHashStr("#ShownPage");
const ImGuiID redrawStepKey = ImHashStr("#RedrawStep");
const ImGuiID redrawTimeKey = ImHashStr("#RedrawTime");

// Last frame with a help button in the title bar, in the storage of the window
const ImGuiID helpButtonKey = ImHashStr("#HelpButton");

// 0xRRGGBB
constexpr unsigned int paletteRgb[(int) Color::COUNT] = {
    0xC0C0C0, // Face
    0xDFDFDF, // Light
    0xFFFFFF, // Highlight
    0x808080, // Shadow
    0x000000, // Dark
    0xFFFFFF, // Field
    0x000000, // FieldDark
    0x000000, // Text
    0x000080, // Select
    0xFFFFFF, // SelectText
    0xFFFF7F, // SelectFocus
    0x000080, // Title
    0x808080, // TitleInactive
    0xFFFFFF, // TitleText
    0xFFFFE1, // Tooltip
};

ImVec4 Rgb(unsigned int rgb)
{
    return ImVec4(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, 1.0f);
}

// FONT -----------------------------

// Checkerboard, lives in the font's private range so it ends up in the font atlas
constexpr ImWchar ditherChar = 0xE000;
constexpr int ditherSize = 32;

int GlyphIndex(ImWchar c)
{
    // 0x80 to 0x9F of Windows-1252
    static constexpr ImWchar extra[32] = { 0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                           0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0,      0x017D, 0,
                                           0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                           0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178 };

    if ((c >= 0x20 && c < 0x7F) || (c >= 0xA0 && c <= 0xFF))
        return (int) c - ModernFont::FirstChar;

    for (int i = 0; i < (int) std::size(extra); i++)
    {
        if (extra[i] != 0 && extra[i] == c)
            return 0x80 + i - ModernFont::FirstChar;
    }

    return -1;
}

// Bitmaps are only enlarged by whole numbers, the rest of the requested size stays empty
int FontFactor(float size) { return std::max(1, (int) (size / (float) ModernFont::Height)); }

bool FontContainsGlyph(ImFontAtlas*, ImFontConfig*, ImWchar c) { return c == ditherChar || GlyphIndex(c) >= 0; }

bool FontBakedInit(ImFontAtlas*, ImFontConfig* src, ImFontBaked* baked, void*)
{
    if (!src->MergeMode)
    {
        const int factor = FontFactor(baked->Size);
        baked->Ascent = (float) (ModernFont::Ascent * factor);
        baked->Descent = (float) ((ModernFont::Ascent - ModernFont::Height) * factor);
    }

    return true;
}

bool FontLoadGlyph(ImFontAtlas* atlas, ImFontConfig* src, ImFontBaked* baked, void*, ImWchar c, ImFontGlyph* out)
{
    const int factor = FontFactor(baked->Size);
    const bool dither = c == ditherChar;
    const int index = dither ? -1 : GlyphIndex(c);

    if (!dither && index < 0)
        return false;

    // Windows makes the bold version the same way: everything is drawn twice, one pixel apart
    const bool bold = src->FontNo == 1 && !dither;
    const int glyphWidth = dither ? ditherSize : ModernFont::Glyphs[index][0];
    const int width = glyphWidth + (bold ? 1 : 0);
    const int height = dither ? ditherSize : ModernFont::Height;

    auto rowBits = [&](int y) -> unsigned int
    {
        if (dither)
            return (y & 1) ? 0xAAAAAAAAu : 0x55555555u;

        const unsigned int bits = ModernFont::Glyphs[index][1 + y];
        return bold ? bits | (bits << 1) : bits;
    };

    unsigned int anyBits = 0;
    for (int y = 0; y < height; y++)
        anyBits |= rowBits(y);

    out->Codepoint = c;
    out->AdvanceX = dither ? 0.0f : (float) (width * factor);

    if (anyBits == 0)
        return true;

    const int w = width * factor;
    const int h = height * factor;

    const ImFontAtlasRectId packId = ImFontAtlasPackAddRect(atlas, w, h);
    if (packId == ImFontAtlasRectId_Invalid)
        return false;

    ImTextureRect* rect = ImFontAtlasPackGetRect(atlas, packId);

    ImVector<unsigned char> pixels;
    pixels.resize(w * h);

    for (int y = 0; y < h; y++)
    {
        const unsigned int bits = rowBits(y / factor);

        for (int x = 0; x < w; x++)
            pixels[y * w + x] = ((bits >> (x / factor)) & 1) ? 255 : 0;
    }

    // Vertically centered in the line when the size isn't a multiple of the bitmap's
    const float offsetY = dither ? 0.0f : std::max(0.0f, ImFloor((baked->Size - (float) h) * 0.5f));

    out->X0 = 0.0f;
    out->Y0 = offsetY;
    out->X1 = (float) w;
    out->Y1 = offsetY + (float) h;
    out->Visible = true;
    out->PackId = packId;
    ImFontAtlasBakedSetFontGlyphBitmap(atlas, baked, src, out, rect, pixels.Data, ImTextureFormat_Alpha8, w);

    return true;
}

const ImFontLoader* FontLoader()
{
    static const ImFontLoader loader = []
    {
        ImFontLoader l;
        l.Name = "ModernFont";
        l.FontSrcContainsGlyph = FontContainsGlyph;
        l.FontBakedInit = FontBakedInit;
        l.FontBakedLoadGlyph = FontLoadGlyph;
        return l;
    }();

    return &loader;
}

ImFont* AddFont(bool bold, const char* fallbackFontBase85, const char* const* extraFallbackFontPaths = nullptr,
                int extraFallbackFontCount = 0)
{
    auto atlas = ImGui::GetIO().Fonts;

    ImFontConfig config;
    config.FontLoader = FontLoader();
    config.FontNo = bold ? 1 : 0;
    config.SizePixels = (float) ModernFont::Height;
    config.OversampleH = config.OversampleV = 1;
    config.PixelSnapH = true;
    ImStrncpy(config.Name, bold ? "ModernFont Bold" : "ModernFont", IM_ARRAYSIZE(config.Name));

    auto font = atlas->AddFont(&config);

    if (fallbackFontBase85 != nullptr)
    {
        ImFontConfig fallback;
        fallback.MergeMode = true;
        fallback.DstFont = font;
        fallback.PixelSnapH = true;
        atlas->AddFontFromMemoryCompressedBase85TTF(fallbackFontBase85, (float) ModernFont::Height, &fallback);
    }

    // OPTISCALER_I18N: Merge optional non-Latin fallback fonts behind the base fallback font.
    if (font != nullptr && extraFallbackFontPaths != nullptr && extraFallbackFontCount > 0)
    {
        for (int i = 0; i < extraFallbackFontCount; i++)
        {
            if (extraFallbackFontPaths[i] == nullptr || extraFallbackFontPaths[i][0] == '\0')
                continue;
            ImFontConfig extra;
            extra.MergeMode = true;
            extra.Flags |= ImFontFlags_NoLoadError;
            extra.DstFont = font;
            extra.PixelSnapH = true;
            atlas->AddFontFromFileTTF(extraFallbackFontPaths[i], (float) ModernFont::Height, &extra);
        }
    }

    return font;
}

// DRAWING -----------------------------
void Fill(ImDrawList* drawList, float x1, float y1, float x2, float y2, ImU32 color)
{
    if (x2 > x1 && y2 > y1)
        drawList->AddRectFilled(ImVec2(x1, y1), ImVec2(x2, y2), color);
}

// One unit thick outline, the bottom right color owns the corners where both meet. Returns the rectangle inside
ImRect Edge(ImDrawList* drawList, const ImRect& r, Color topLeft, Color bottomRight)
{
    const float u = Units(1.0f);
    const ImU32 tl = ModernTheme::GetColor(topLeft);
    const ImU32 br = ModernTheme::GetColor(bottomRight);

    Fill(drawList, r.Min.x, r.Min.y, r.Max.x - u, r.Min.y + u, tl);
    Fill(drawList, r.Min.x, r.Min.y + u, r.Min.x + u, r.Max.y - u, tl);
    Fill(drawList, r.Min.x, r.Max.y - u, r.Max.x, r.Max.y, br);
    Fill(drawList, r.Max.x - u, r.Min.y, r.Max.x, r.Max.y - u, br);

    return ImRect(r.Min.x + u, r.Min.y + u, r.Max.x - u, r.Max.y - u);
}

// Pixel art, one character per unit: s shadow, # dark, W highlight, l light, _ face, anything else is skipped
void DrawPixels(ImDrawList* drawList, ImVec2 pos, const char* const* rows, int rowCount)
{
    const float u = Units(1.0f);

    for (int y = 0; y < rowCount; y++)
    {
        const char* row = rows[y];

        for (int x = 0; row[x] != 0;)
        {
            int end = x + 1;
            while (row[end] == row[x])
                end++;

            ImU32 color = 0;
            switch (row[x])
            {
            case 's':
                color = ModernTheme::GetColor(Color::Shadow);
                break;
            case '#':
                color = ModernTheme::GetColor(Color::Dark);
                break;
            case 'W':
                color = ModernTheme::GetColor(Color::Highlight);
                break;
            case 'l':
                color = ModernTheme::GetColor(Color::Light);
                break;
            case '_':
                color = ModernTheme::GetColor(Color::Face);
                break;
            default:
                break;
            }

            if (color != 0)
                Fill(drawList, pos.x + x * u, pos.y + y * u, pos.x + end * u, pos.y + (y + 1) * u, color);

            x = end;
        }
    }
}

// Indices of everything a window and the windows inside of it draw
int CountIndices(const ImGuiWindow* window)
{
    int count = 0;

    for (const auto& cmd : window->DrawList->CmdBuffer)
        count += (int) cmd.ElemCount;

    for (const auto child : window->DC.ChildWindows)
    {
        if (child->Active && !child->Hidden)
            count += CountIndices(child);
    }

    return count;
}

// Hides what comes after the first indices, in the order ImGui renders the windows
void LimitIndices(ImGuiWindow* window, int& left)
{
    for (auto& cmd : window->DrawList->CmdBuffer)
    {
        cmd.ElemCount = (unsigned int) std::min((int) cmd.ElemCount, left);
        left -= (int) cmd.ElemCount;
    }

    for (const auto child : window->DC.ChildWindows)
    {
        if (child->Active && !child->Hidden)
            LimitIndices(child, left);
    }
}

struct SpriteData
{
    int width;
    int height;
    const char* rows[9];
};

const SpriteData& GetSprite(ModernTheme::Sprite sprite)
{
    static constexpr SpriteData sprites[] = {
        { 7, 7, { "......#", ".....##", "#...###", "##.###.", "#####..", ".###...", "..#...." } },
        { 7, 4, { "...#...", "..###..", ".#####.", "#######" } },
        { 7, 4, { "#######", ".#####.", "..###..", "...#..." } },
        { 4, 7, { "...#", "..##", ".###", "####", ".###", "..##", "...#" } },
        { 4, 7, { "#...", "##..", "###.", "####", "###.", "##..", "#..." } },
        { 3, 2, { ".#.", "###" } },
        { 3, 2, { "###", ".#." } },
        { 5, 3, { "#####", ".###.", "..#.." } },
        { 8, 7, { "##....##", ".##..##.", "..####..", "...##...", "..####..", ".##..##.", "##....##" } },
        { 6, 9, { ".####.", "##..##", "##..##", "...##.", "..##..", "..##..", "......", "..##..", "..##.." } },
    };

    return sprites[(int) sprite];
}
} // namespace

namespace ModernTheme
{
Scope::Scope(bool enable) : _previous(s_active) { s_active = enable && s_font != nullptr; }
Scope::~Scope() { s_active = _previous; }

bool IsActive() { return s_active; }
int Scale() { return s_scale; }
float FontSize() { return (float) ModernFont::Height; }
float SnapFontSize(float size) { return FontSize() * std::max(1.0f, std::round(size / FontSize())); }

ImFont* EnsureFonts(const char* fallbackFontBase85, const char* const* extraFallbackFontPaths, int extraFallbackFontCount)
{
    if (s_font == nullptr)
        return RebuildFonts(fallbackFontBase85, extraFallbackFontPaths, extraFallbackFontCount);

    return s_font;
}

// OPTISCALER_I18N: Rebuild ModernTheme regular & bold fonts with updated fallback font paths.
ImFont* RebuildFonts(const char* fallbackFontBase85, const char* const* extraFallbackFontPaths,
                     int extraFallbackFontCount)
{
    auto& io = ImGui::GetIO();
    ImFont* oldFont = s_font;
    ImFont* oldBold = s_boldFont;

    ImFont* newFont = AddFont(false, fallbackFontBase85, extraFallbackFontPaths, extraFallbackFontCount);
    ImFont* newBold = AddFont(true, fallbackFontBase85, extraFallbackFontPaths, extraFallbackFontCount);

    s_font = newFont;
    s_boldFont = newBold;

    if (oldFont != nullptr && io.FontDefault == oldFont && newFont != nullptr)
        io.FontDefault = newFont;

    if (oldFont != nullptr)
        io.Fonts->RemoveFont(oldFont);
    if (oldBold != nullptr)
        io.Fonts->RemoveFont(oldBold);

    return s_font;
}

void ForgetFonts()
{
    s_font = nullptr;
    s_boldFont = nullptr;
}

ImU32 GetColor(Color color) { return ImGui::GetColorU32(s_palette[(int) color]); }

void ApplyStyle(ImGuiStyle& style, int scale, ImVec4 (*toneMap)(const ImVec4&))
{
    s_scale = scale;

    for (int i = 0; i < (int) Color::COUNT; i++)
    {
        const ImVec4 color = Rgb(paletteRgb[i]);
        s_palette[i] = ImGui::ColorConvertFloat4ToU32(toneMap != nullptr ? toneMap(color) : color);
    }

    const float s = (float) scale;

    style.WindowPadding = ImVec2(9.0f * s, 8.0f * s);
    style.FramePadding = ImVec2(4.0f * s, 4.0f * s);
    style.ItemSpacing = ImVec2(8.0f * s, 4.0f * s);
    style.ItemInnerSpacing = ImVec2(6.0f * s, 4.0f * s);
    style.CellPadding = ImVec2(4.0f * s, 2.0f * s);
    style.IndentSpacing = 16.0f * s;
    style.ScrollbarSize = 16.0f * s;
    style.GrabMinSize = SliderGrabSize * s;
    style.SeparatorTextPadding = ImVec2(9.0f * s, 3.0f * s);
    style.SeparatorTextBorderSize = 1.0f * s;

    style.WindowRounding = 0.0f;
    style.ChildRounding = 0.0f;
    style.FrameRounding = 0.0f;
    style.PopupRounding = 0.0f;
    style.ScrollbarRounding = 0.0f;
    style.GrabRounding = 0.0f;
    style.TabRounding = 0.0f;

    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f * s;
    style.FrameBorderSize = 0.0f;
    style.TabBorderSize = 0.0f;

    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);

    // Disabled controls are drawn differently instead of being see-through
    style.DisabledAlpha = 1.0f;

    const ImVec4 none(0.0f, 0.0f, 0.0f, 0.0f);
    const ImVec4 face = Rgb(paletteRgb[(int) Color::Face]);
    const ImVec4 light = Rgb(paletteRgb[(int) Color::Light]);
    const ImVec4 shadow = Rgb(paletteRgb[(int) Color::Shadow]);
    const ImVec4 white = Rgb(paletteRgb[(int) Color::Field]);
    const ImVec4 black = Rgb(paletteRgb[(int) Color::Text]);
    const ImVec4 navy = Rgb(paletteRgb[(int) Color::Select]);

    ImVec4* c = style.Colors;

    for (int i = 0; i < ImGuiCol_COUNT; i++)
        c[i] = face;

    c[ImGuiCol_Text] = black;
    // Used for secondary information, so it's darker than the text of disabled controls
    c[ImGuiCol_TextDisabled] = Rgb(0x505050);
    c[ImGuiCol_TextLink] = Rgb(0x0000FF);

    c[ImGuiCol_ChildBg] = none;
    c[ImGuiCol_Border] = shadow;
    c[ImGuiCol_BorderShadow] = none;

    c[ImGuiCol_FrameBg] = white;
    c[ImGuiCol_FrameBgHovered] = white;
    c[ImGuiCol_FrameBgActive] = white;

    c[ImGuiCol_TitleBg] = shadow;
    c[ImGuiCol_TitleBgActive] = navy;
    c[ImGuiCol_TitleBgCollapsed] = shadow;

    c[ImGuiCol_ScrollbarBg] = light;
    c[ImGuiCol_CheckMark] = black;
    c[ImGuiCol_SliderGrab] = shadow;
    c[ImGuiCol_SliderGrabActive] = navy;
    c[ImGuiCol_InputTextCursor] = black;

    c[ImGuiCol_Header] = navy;
    c[ImGuiCol_HeaderHovered] = navy;
    c[ImGuiCol_HeaderActive] = navy;

    c[ImGuiCol_Separator] = shadow;
    c[ImGuiCol_SeparatorHovered] = shadow;
    c[ImGuiCol_SeparatorActive] = shadow;

    c[ImGuiCol_ResizeGrip] = none;
    c[ImGuiCol_ResizeGripHovered] = none;
    c[ImGuiCol_ResizeGripActive] = none;

    c[ImGuiCol_PlotLines] = Rgb(0x00FF00);
    c[ImGuiCol_PlotLinesHovered] = Rgb(0xFFFF00);
    c[ImGuiCol_PlotHistogram] = navy;
    c[ImGuiCol_PlotHistogramHovered] = navy;

    c[ImGuiCol_TableBorderStrong] = shadow;
    c[ImGuiCol_TableBorderLight] = shadow;
    c[ImGuiCol_TableRowBg] = none;
    c[ImGuiCol_TableRowBgAlt] = none;

    c[ImGuiCol_TreeLines] = shadow;
    c[ImGuiCol_TextSelectedBg] = navy;
    c[ImGuiCol_DragDropTarget] = navy;
    c[ImGuiCol_NavCursor] = black;
    c[ImGuiCol_NavWindowingHighlight] = navy;
    c[ImGuiCol_NavWindowingDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.2f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.4f);
}

void DrawFrame(ImDrawList* drawList, const ImRect& rect, Frame frame, bool fill)
{
    ImRect inner = rect;
    Color background = Color::Face;

    switch (frame)
    {
    case Frame::Window:
    case Frame::ArrowButton:
        inner = Edge(drawList, rect, Color::Face, Color::Dark);
        inner = Edge(drawList, inner, Color::Highlight, Color::Shadow);
        break;

    case Frame::ButtonDefault:
        inner = Edge(drawList, rect, Color::Dark, Color::Dark);
        inner = Edge(drawList, inner, Color::Highlight, Color::Dark);
        inner = Edge(drawList, inner, Color::Face, Color::Shadow);
        break;

    case Frame::Button:
        inner = Edge(drawList, rect, Color::Highlight, Color::Dark);
        inner = Edge(drawList, inner, Color::Face, Color::Shadow);
        break;

    case Frame::ButtonPressed:
        inner = Edge(drawList, rect, Color::Dark, Color::Dark);
        inner = Edge(drawList, inner, Color::Shadow, Color::Shadow);
        break;

    case Frame::ArrowButtonPressed:
        inner = Edge(drawList, rect, Color::Shadow, Color::Shadow);
        break;

    case Frame::Field:
    case Frame::FieldDisabled:
    case Frame::FieldDark:
        inner = Edge(drawList, rect, Color::Shadow, Color::Highlight);
        inner = Edge(drawList, inner, Color::Dark, Color::Face);
        background = frame == Frame::Field ? Color::Field : frame == Frame::FieldDark ? Color::FieldDark : Color::Face;
        break;

    case Frame::Popup:
        inner = Edge(drawList, rect, Color::Dark, Color::Dark);
        background = Color::Field;
        break;

    case Frame::Tooltip:
        inner = Edge(drawList, rect, Color::Dark, Color::Dark);
        background = Color::Tooltip;
        break;

    case Frame::StatusPane:
        inner = Edge(drawList, rect, Color::Shadow, Color::Highlight);
        break;

    case Frame::Groove:
        inner = Edge(drawList, rect, Color::Shadow, Color::Highlight);
        inner = Edge(drawList, inner, Color::Highlight, Color::Shadow);
        break;
    }

    if (fill)
        Fill(drawList, inner.Min.x, inner.Min.y, inner.Max.x, inner.Max.y, GetColor(background));
}

void DrawButton(ImDrawList* drawList, const ImRect& rect, bool pressed, bool focused)
{
    DrawFrame(drawList, rect, pressed ? Frame::ButtonPressed : s_defaultButton ? Frame::ButtonDefault : Frame::Button);

    if (focused)
    {
        ImRect inner = rect;
        inner.Expand(-Units(4.0f));
        DrawFocusRect(drawList, inner, GetColor(Color::Dark));
    }
}

void DrawFocusRect(ImDrawList* drawList, const ImRect& rect, ImU32 color)
{
    const float u = Units(1.0f);
    const int w = (int) (rect.GetWidth() / u);
    const int h = (int) (rect.GetHeight() / u);

    if (w < 2 || h < 2)
        return;

    auto dot = [&](int x, int y)
    {
        if (((x + y) & 1) == 0)
            Fill(drawList, rect.Min.x + x * u, rect.Min.y + y * u, rect.Min.x + (x + 1) * u, rect.Min.y + (y + 1) * u,
                 color);
    };

    for (int x = 0; x < w; x++)
    {
        dot(x, 0);
        dot(x, h - 1);
    }

    for (int y = 1; y < h - 1; y++)
    {
        dot(0, y);
        dot(w - 1, y);
    }
}

void DrawGroove(ImDrawList* drawList, float x1, float x2, float y)
{
    const float u = Units(1.0f);
    Fill(drawList, x1, y, x2 - u, y + u, GetColor(Color::Shadow));
    Fill(drawList, x2 - u, y, x2, y + u, GetColor(Color::Highlight));
    Fill(drawList, x1, y + u, x2, y + 2.0f * u, GetColor(Color::Highlight));
}

void DrawGroupBox(ImDrawList* drawList, const ImRect& rect, float gapMinX, float gapMaxX)
{
    DrawFrame(drawList, rect, Frame::Groove, false);

    if (gapMaxX > gapMinX)
        Fill(drawList, gapMinX, rect.Min.y, gapMaxX, rect.Min.y + Units(2.0f), GetColor(Color::Face));
}

void DrawSprite(ImDrawList* drawList, ImVec2 pos, Sprite sprite, ImU32 color)
{
    const auto& data = GetSprite(sprite);
    const float u = Units(1.0f);

    for (int y = 0; y < data.height; y++)
    {
        const char* row = data.rows[y];

        for (int x = 0; x < data.width;)
        {
            int end = x + 1;
            while (end < data.width && row[end] == row[x])
                end++;

            if (row[x] == '#')
                Fill(drawList, pos.x + x * u, pos.y + y * u, pos.x + end * u, pos.y + (y + 1) * u, color);

            x = end;
        }
    }
}

void DrawSpriteCentered(ImDrawList* drawList, const ImRect& rect, Sprite sprite, bool pressed)
{
    const auto& data = GetSprite(sprite);
    const float u = Units(1.0f);

    ImVec2 pos(rect.Min.x + ImFloor((rect.GetWidth() / u - (float) data.width) * 0.5f) * u,
               rect.Min.y + ImFloor((rect.GetHeight() / u - (float) data.height) * 0.5f) * u);

    if (pressed)
        pos += ImVec2(u, u);

    if ((GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0)
    {
        DrawSprite(drawList, pos + ImVec2(u, u), sprite, GetColor(Color::Highlight));
        DrawSprite(drawList, pos, sprite, GetColor(Color::Shadow));
        return;
    }

    DrawSprite(drawList, pos, sprite, GetColor(Color::Dark));
}

void DrawCheckbox(ImDrawList* drawList, ImVec2 pos, bool checked, bool mixed, bool pressed)
{
    const bool disabled = (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
    const ImU32 markColor = GetColor(disabled ? Color::Shadow : Color::Dark);

    DrawFrame(drawList, ImRect(pos, pos + ImVec2(Units(CheckboxSize), Units(CheckboxSize))),
              disabled || pressed ? Frame::FieldDisabled : Frame::Field);

    if (mixed)
        Fill(drawList, pos.x + Units(4.0f), pos.y + Units(4.0f), pos.x + Units(9.0f), pos.y + Units(9.0f), markColor);
    else if (checked)
        DrawSprite(drawList, pos + ImVec2(Units(3.0f), Units(3.0f)), Sprite::Check, markColor);
}

void DrawRadioButton(ImDrawList* drawList, ImVec2 pos, bool active, bool pressed)
{
    static constexpr const char* ring[] = {
        "....ssss....", "..ss####ss..", ".s##WWWW##W.", ".s#WWWWWWlW.", "s#WWWWWWWWlW", "s#WWWWWWWWlW",
        "s#WWWWWWWWlW", "s#WWWWWWWWlW", ".s#WWWWWWlW.", ".sllWWWWllW.", "..WWllllWW..", "....WWWW....",
    };
    static constexpr const char* ringDisabled[] = {
        "....ssss....", "..ss####ss..", ".s##____##W.", ".s#______lW.", "s#________lW", "s#________lW",
        "s#________lW", "s#________lW", ".s#______lW.", ".sll____llW.", "..WWllllWW..", "....WWWW....",
    };

    const bool disabled = (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;

    DrawPixels(drawList, pos, disabled || pressed ? ringDisabled : ring, (int) std::size(ring));

    if (active)
    {
        static constexpr const char* dot[] = { ".##.", "####", "####", ".##." };
        static constexpr const char* dotDisabled[] = { ".ss.", "ssss", "ssss", ".ss." };
        DrawPixels(drawList, pos + ImVec2(Units(4.0f), Units(4.0f)), disabled ? dotDisabled : dot,
                   (int) std::size(dot));
    }
}

void DrawTreeToggle(ImDrawList* drawList, ImVec2 pos, bool open)
{
    static constexpr const char* plus[] = { "sssssssss", "sWWWWWWWs", "sWWW#WWWs", "sWWW#WWWs", "sW#####Ws",
                                            "sWWW#WWWs", "sWWW#WWWs", "sWWWWWWWs", "sssssssss" };
    static constexpr const char* minus[] = { "sssssssss", "sWWWWWWWs", "sWWWWWWWs", "sWWWWWWWs", "sW#####Ws",
                                             "sWWWWWWWs", "sWWWWWWWs", "sWWWWWWWs", "sssssssss" };

    DrawPixels(drawList, pos, open ? minus : plus, (int) std::size(plus));
}

void DrawSlider(ImDrawList* drawList, const ImRect& track, float grabCenterX)
{
    const float u = Units(1.0f);

    // The channel
    const float channelY = track.Min.y + 7.0f * u;
    const ImRect channel(track.Min.x, channelY, track.Max.x, channelY + 4.0f * u);
    const ImRect inner = Edge(drawList, channel, Color::Shadow, Color::Highlight);
    Edge(drawList, inner, Color::Dark, Color::Light);

    static constexpr const char* grab[] = {
        "WWWWWWWWWW#", "Wlllllllls#", "Wl_______s#", "Wl_______s#", "Wl_______s#", "Wl_______s#", "Wl_______s#",
        "Wl_______s#", "Wl_______s#", "Wl_______s#", "Wl_______s#", "Wl_______s#", "Wl_______s#", "Wl_______s#",
        "Wl_______s#", "Wl_______s#", ".Wl_____s#.", "..Wl___s#..", "...Wl_s#...", "....Ws#....", ".....#.....",
    };

    const float x = track.Min.x + ImFloor((grabCenterX - track.Min.x) / u - SliderGrabSize * 0.5f + 0.5f) * u;
    DrawPixels(drawList, ImVec2(x, track.Min.y), grab, (int) std::size(grab));
}

void DrawScrollbarTrack(ImDrawList* drawList, const ImRect& rect)
{
    Fill(drawList, rect.Min.x, rect.Min.y, rect.Max.x, rect.Max.y, GetColor(Color::Face));

    const ImVec4 clip(rect.Min.x, rect.Min.y, rect.Max.x, rect.Max.y);
    const float step = Units((float) ditherSize);

    for (float y = rect.Min.y; y < rect.Max.y; y += step)
    {
        for (float x = rect.Min.x; x < rect.Max.x; x += step)
            s_font->RenderChar(drawList, Units(FontSize()), ImVec2(x, y), GetColor(Color::Highlight), ditherChar,
                               &clip);
    }
}

ImU32 EtchedText(ImDrawList* drawList, ImFont* font, float fontSize, const ImVec2& pos, const char* text,
                 const char* textEnd, float wrapWidth, const ImVec4* clipRect)
{
    const float u = Units(1.0f);
    drawList->AddText(font, fontSize, pos + ImVec2(u, u), GetColor(Color::Highlight), text, textEnd, wrapWidth,
                      clipRect);

    return GetColor(Color::Shadow);
}

bool IsFocused(ImGuiID id) { return id != 0 && GImGui->NavId == id; }

bool IsComboPopup(const ImGuiWindow* window)
{
    return (window->Flags & ImGuiWindowFlags_Popup) != 0 && strncmp(window->Name, "##Combo_", 8) == 0;
}

bool DrawListItem(ImGuiWindow* window, ImGuiID id, const ImRect& rect, bool hovered, bool selected)
{
    if (!IsComboPopup(window))
    {
        if (hovered || selected)
            Fill(window->DrawList, rect.Min.x, rect.Min.y, rect.Max.x, rect.Max.y, GetColor(Color::Select));

        return hovered || selected;
    }

    // The highlight starts at the selected item, follows the mouse and stays where it was when the mouse leaves
    auto& storage = window->StateStorage;
    const ImGuiID key = ImHashStr("#Highlighted");

    if (window->Appearing)
        storage.SetInt(key, 0);

    if (hovered)
        storage.SetInt(key, (int) id);

    const ImGuiID last = (ImGuiID) storage.GetInt(key, 0);
    const bool mouseInside = GImGui->HoveredWindow == window;
    const bool highlighted = hovered || (!mouseInside && (last != 0 ? last == id : selected));

    if (highlighted)
    {
        // From border to border, the list keeps some space next to the text
        const float u = Units(1.0f);
        const ImRect inner = window->InnerRect;

        window->DrawList->PushClipRect(ImVec2(inner.Min.x + u, inner.Min.y + u),
                                       ImVec2(inner.Max.x - u, inner.Max.y - u), false);
        Fill(window->DrawList, inner.Min.x, rect.Min.y, inner.Max.x, rect.Max.y, GetColor(Color::Select));
        window->DrawList->PopClipRect();
    }

    return highlighted;
}

void ListSeparator()
{
    auto window = ImGui::GetCurrentWindow();
    const float u = Units(1.0f);
    const float y = window->DC.CursorPos.y;

    ImGui::ItemSize(ImVec2(0.0f, 3.0f * u));
    Fill(window->DrawList, window->InnerRect.Min.x + u, y + u, window->InnerRect.Max.x - u, y + 2.0f * u,
         GetColor(Color::Shadow));
}

void SetItemHighlighted(bool highlighted) { s_itemHighlighted = highlighted; }
bool IsItemHighlighted() { return s_active && s_itemHighlighted; }

ImRect SliderTrack(ImGuiID id, const ImRect& frame, float valueWidth)
{
    // Only ever grows, so the track doesn't change its size while the value does
    auto storage = ImGui::GetStateStorage();
    const ImGuiID key = ImHashStr("#ValueWidth", 0, id);
    valueWidth = std::max(valueWidth, storage->GetFloat(key, 0.0f));
    storage->SetFloat(key, valueWidth);

    const float space = std::min(valueWidth + Units(6.0f), ImFloor(frame.GetWidth() * 0.6f));
    return ImRect(frame.Min, ImVec2(frame.Max.x - space, frame.Max.y));
}

static void DrawSliderTicks(ImDrawList* drawList, const ImRect& track, int stepCount)
{
    if (stepCount < 2)
        return;

    // Same range as ImGui's slider uses, which keeps 2 pixels free on both sides
    const float u = Units(1.0f);
    const float first = track.Min.x + 2.0f + Units(SliderGrabSize) * 0.5f;
    const float travel = track.GetWidth() - 4.0f - Units(SliderGrabSize);

    // Too many of them would turn into a solid line
    if (travel / (float) (stepCount - 1) < 3.0f * u)
        return;

    for (int step = 0; step < stepCount; step++)
    {
        const float x = ImFloor(first + travel * (float) step / (float) (stepCount - 1) - u * 0.5f);
        Fill(drawList, x, track.Min.y + 17.0f * u, x + u, track.Min.y + 20.0f * u, GetColor(Color::Dark));
    }
}

// Lines of the regular look, wherever the slider switches to the next step
static void DrawSliderStepMarks(ImDrawList* drawList, const ImRect& frame, int stepCount)
{
    if (stepCount < 2)
        return;

    constexpr float grabPadding = 2.0f; // Hardcoded in ImGui as well
    const float sliderSize = frame.GetWidth() - grabPadding * 2.0f;
    const float grabSize =
        std::min(std::max(sliderSize / (float) stepCount, ImGui::GetStyle().GrabMinSize), sliderSize);
    const float firstGrabCenter = frame.Min.x + grabPadding + grabSize * 0.5f;
    const float grabTravel = (sliderSize - grabSize) / (float) (stepCount - 1);
    const float inset = frame.GetHeight() * 0.2f;
    const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text, 0.35f);

    for (int step = 1; step < stepCount; step++)
    {
        // Snapped to the pixel grid to keep the 1 px line sharp, AddLine already centers it on the pixel
        const float x = std::floor(firstGrabCenter + grabTravel * ((float) step - 0.5f));
        drawList->AddLine(ImVec2(x, frame.Min.y + inset), ImVec2(x, frame.Max.y - inset), color);
    }
}

bool StepSlider(const char* label, int& step, int stepCount, const std::function<std::string(int)>& stepName)
{
    // Step under the grab during a drag, -1 when not dragging
    auto storage = ImGui::GetStateStorage();
    const ImGuiID id = ImGui::GetID(label);
    const int draggedStep = storage->GetInt(id, -1);
    int shownStep = draggedStep >= 0 ? draggedStep : step;

    auto drawList = ImGui::GetWindowDrawList();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImRect frame(pos, pos + ImVec2(ImGui::CalcItemWidth(), ImGui::GetFrameHeight()));

    // Drawn first, the grab covers them
    if (s_active)
        DrawSliderTicks(drawList, SliderTrack(id, frame, 0.0f), stepCount);

    ImGui::SliderInt(label, &shownStep, 0, stepCount - 1, stepName(shownStep).c_str(), ImGuiSliderFlags_NoInput);

    if (!s_active)
        DrawSliderStepMarks(drawList, frame, stepCount);

    // The click itself moves the grab on the activation frame, that's the only change applied immediately
    const bool apply = (ImGui::IsItemActivated() || ImGui::IsItemDeactivated()) && shownStep != step;

    if (ImGui::IsItemActive())
        storage->SetInt(id, shownStep);
    else if (draggedStep >= 0)
        storage->SetInt(id, -1);

    if (!apply)
        return false;

    step = shownStep;
    return true;
}

int Spinner(const ImRect& field)
{
    auto window = ImGui::GetCurrentWindow();
    auto drawList = window->DrawList;
    const bool disabled = (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;

    // Extends the border of the input around the buttons
    const float u = Units(1.0f);
    const float left = field.Max.x - Units(SpinnerWidth);
    Fill(drawList, left - 2.0f * u, field.Min.y + 2.0f * u, left, field.Max.y - 2.0f * u,
         GetColor(disabled ? Color::Face : Color::Field));
    Fill(drawList, left, field.Min.y, field.Max.x, field.Max.y, GetColor(Color::Face));
    DrawFrame(drawList, field, Frame::Field, false);

    ImGui::ItemSize(ImVec2(Units(SpinnerWidth), field.GetHeight()), GImGui->Style.FramePadding.y);

    const ImRect area(left, field.Min.y + 2.0f * u, field.Max.x - 2.0f * u, field.Max.y - 2.0f * u);
    const float height = ImFloor(area.GetHeight() / u * 0.5f) * u;
    const ImRect rects[] = { ImRect(area.Min, ImVec2(area.Max.x, area.Min.y + height)),
                             ImRect(ImVec2(area.Min.x, area.Max.y - height), area.Max) };
    const char* ids[] = { "#Up", "#Down" };
    int result = 0;

    ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);

    for (int i = 0; i < 2; i++)
    {
        const ImGuiID id = window->GetID(ids[i]);
        if (!ImGui::ItemAdd(rects[i], id))
            continue;

        bool hovered, held;
        if (ImGui::ButtonBehavior(rects[i], id, &hovered, &held, ImGuiButtonFlags_NoNavFocus))
            result = i == 0 ? 1 : -1;

        const bool pressed = hovered && held;
        DrawFrame(drawList, rects[i], pressed ? Frame::ArrowButtonPressed : Frame::ArrowButton);
        DrawSpriteCentered(drawList, rects[i], i == 0 ? Sprite::SpinUp : Sprite::SpinDown, pressed);

        // Only for the keyboard and gamepad, the mouse doesn't move the focus here
        if (IsFocused(id) && GImGui->NavCursorVisible)
        {
            ImRect focus = rects[i];
            focus.Expand(-u);
            DrawFocusRect(drawList, focus, GetColor(Color::Dark));
        }
    }

    ImGui::PopItemFlag();

    return result;
}

int SpinBox(const char* label, const char* text)
{
    auto window = ImGui::GetCurrentWindow();
    if (window->SkipItems)
        return 0;

    const auto& style = GImGui->Style;
    const bool disabled = (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
    const float u = Units(1.0f);

    ImGui::BeginGroup();
    ImGui::PushID(label);

    const ImVec2 pos = window->DC.CursorPos;
    const ImVec2 size(ImGui::CalcItemWidth(), ImGui::GetFrameHeight());
    const ImRect field(pos, pos + size);

    DrawFrame(window->DrawList, field, disabled ? Frame::FieldDisabled : Frame::Field);

    // OPTISCALER_I18N: Translate display value drawn directly via DrawList->AddText.
    const char* valueText = text;
    const char* valueEnd = nullptr;
    ImGui::TranslateTextHook(valueText, valueEnd, false);

    const ImVec4 clip(field.Min.x, field.Min.y, field.Max.x - Units(SpinnerWidth), field.Max.y);
    window->DrawList->AddText(ImGui::GetFont(), ImGui::GetFontSize(), pos + style.FramePadding - ImVec2(u, u),
                              GetColor(disabled ? Color::Shadow : Color::Text), valueText, valueEnd, 0.0f, &clip);

    ImGui::ItemSize(ImVec2(size.x - Units(SpinnerWidth), size.y), style.FramePadding.y);
    ImGui::SameLine(0.0f, 0.0f);

    const int direction = Spinner(field);

    if (const char* labelEnd = ImGui::FindRenderedTextEnd(label); labelEnd != label)
    {
        ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
        const char* displayBegin = label;
        const char* displayEnd = nullptr;
        if (!ImGui::TranslateTextHook(displayBegin, displayEnd, true)) // OPTISCALER_I18N
            displayEnd = labelEnd;
        ImGuiTextTranslateSuppressGuard suppress(ImGui::GetTextTranslateHooks()); // OPTISCALER_I18N
        ImGui::TextEx(displayBegin, displayEnd);
    }

    ImGui::PopID();
    ImGui::EndGroup();

    return direction;
}

bool ColorDropdown(const char* label, float col[4], ImGuiColorEditFlags flags)
{
    auto window = ImGui::GetCurrentWindow();
    if (window->SkipItems)
        return false;

    auto& g = *GImGui;
    const bool disabled = (g.CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
    const float u = Units(1.0f);

    ImGui::BeginGroup();
    ImGui::PushID(label);

    const ImVec2 pos = window->DC.CursorPos;
    const ImRect button(pos, pos + ImVec2(Units(ColorDropdownWidth), ImGui::GetFrameHeight()));
    const ImGuiID id = window->GetID("#Color");

    auto toColor = [](const float* c) { return ImGui::GetColorU32(ImVec4(c[0], c[1], c[2], 1.0f)); };

    ImGui::ItemSize(button, g.Style.FramePadding.y);

    if (ImGui::ItemAdd(button, id))
    {
        bool hovered, held;
        if (ImGui::ButtonBehavior(button, id, &hovered, &held))
            ImGui::OpenPopup("#Palette");

        auto drawList = window->DrawList;
        const bool pressed = hovered && held;
        const ImVec2 shift = pressed ? ImVec2(u, u) : ImVec2(0.0f, 0.0f);

        DrawFrame(drawList, button, pressed ? Frame::ArrowButtonPressed : Frame::ArrowButton);

        // There is no color to see while it's disabled
        if (!disabled)
        {
            const ImVec2 swatch = pos + ImVec2(5.0f * u, 4.0f * u) + shift;
            Fill(drawList, swatch.x, swatch.y, swatch.x + 22.0f * u, swatch.y + 13.0f * u, GetColor(Color::Dark));
            Fill(drawList, swatch.x + u, swatch.y + u, swatch.x + 21.0f * u, swatch.y + 12.0f * u, toColor(col));
        }

        const ImVec2 line = pos + ImVec2(30.0f * u, 4.0f * u) + shift;
        Fill(drawList, line.x, line.y, line.x + u, line.y + 13.0f * u, GetColor(Color::Shadow));
        Fill(drawList, line.x + u, line.y, line.x + 2.0f * u, line.y + 13.0f * u, GetColor(Color::Highlight));

        const ImVec2 arrow = pos + ImVec2(33.0f * u, 9.0f * u) + shift;
        if (disabled)
            DrawSprite(drawList, arrow + ImVec2(u, u), Sprite::DropDown, GetColor(Color::Highlight));
        DrawSprite(drawList, arrow, Sprite::DropDown, GetColor(disabled ? Color::Shadow : Color::Dark));

        if (IsFocused(id))
        {
            ImRect focus = button;
            focus.Expand(-3.0f * u);
            DrawFocusRect(drawList, focus, GetColor(Color::Dark));
        }
    }

    if (const char* labelEnd = ImGui::FindRenderedTextEnd(label); labelEnd != label)
    {
        ImGui::SameLine(0.0f, g.Style.ItemInnerSpacing.x);
        const char* displayBegin = label;
        const char* displayEnd = nullptr;
        if (!ImGui::TranslateTextHook(displayBegin, displayEnd, true)) // OPTISCALER_I18N
            displayEnd = labelEnd;
        ImGuiTextTranslateSuppressGuard suppress(ImGui::GetTextTranslateHooks()); // OPTISCALER_I18N
        ImGui::TextEx(displayBegin, displayEnd);
    }

    // Opens towards the side with more space
    const bool above = button.Max.y > g.IO.DisplaySize.y * 0.6f;
    ImGui::SetNextWindowPos(ImVec2(button.Min.x, above ? button.Min.y : button.Max.y), ImGuiCond_Always,
                            ImVec2(0.0f, above ? 1.0f : 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Units(4.0f), Units(4.0f)));

    const bool open = ImGui::BeginPopup("#Palette", ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar();

    ImGuiWindow* popup = nullptr;
    bool changed = false;

    if (open)
    {
        popup = ImGui::GetCurrentWindow();

        auto& storage = *ImGui::GetStateStorage();
        const ImGuiID pickerKey = popup->GetID("#ShowPicker");

        if (popup->Appearing)
            storage.SetBool(pickerKey, false);

        if (storage.GetBool(pickerKey, false))
        {
            ImGui::SetNextItemWidth(Units(180.0f));
            changed = ImGui::ColorPicker4("##Picker", col,
                                          (flags & ImGuiColorEditFlags_NoAlpha) | ImGuiColorEditFlags_AlphaBar |
                                              ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoOptions);
        }
        else
        {
            // The 16 VGA colors and the four Windows adds to them
            static constexpr unsigned int colors[] = {
                0xFFFFFF, 0x000000, 0xC0C0C0, 0x808080, 0xFF0000, 0x800000, 0xFFFF00, 0x808000, 0x00FF00, 0x008000,
                0x00FFFF, 0x008080, 0x0000FF, 0x000080, 0xFF00FF, 0x800080, 0xC0DCC0, 0xA6CAF0, 0xFFFBF0, 0xA0A0A4,
            };
            constexpr int columns = 4;

            auto channel = [](float c) { return (unsigned int) (ImSaturate(c) * 255.0f + 0.5f); };
            const unsigned int current = (channel(col[0]) << 16) | (channel(col[1]) << 8) | channel(col[2]);

            const ImVec2 start = popup->DC.CursorPos;
            const ImVec2 cell(Units(16.0f), Units(16.0f));
            const float step = Units(18.0f);

            auto cellRect = [&](int i)
            {
                const ImVec2 cellPos = start + ImVec2((float) (i % columns) * step, (float) (i / columns) * step);
                return ImRect(cellPos, cellPos + cell);
            };

            // The outline follows the mouse, otherwise it's around the current color
            int outlined = -1;

            for (int i = 0; i < (int) std::size(colors); i++)
            {
                if (current == colors[i])
                    outlined = i;
            }

            for (int i = 0; i < (int) std::size(colors); i++)
            {
                const ImRect rect = cellRect(i);
                const ImVec4 color = Rgb(colors[i]);

                ImGui::SetCursorScreenPos(rect.Min);
                ImGui::PushID(i);
                if (ImGui::InvisibleButton("#Cell", cell, ImGuiButtonFlags_EnableNav))
                {
                    col[0] = color.x;
                    col[1] = color.y;
                    col[2] = color.z;
                    changed = true;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopID();

                if (ImGui::IsItemHovered() || (ImGui::IsItemFocused() && g.NavCursorVisible))
                    outlined = i;

                DrawFrame(popup->DrawList, rect, Frame::Field, false);
                Fill(popup->DrawList, rect.Min.x + 2.0f * u, rect.Min.y + 2.0f * u, rect.Max.x - 2.0f * u,
                     rect.Max.y - 2.0f * u, ImGui::GetColorU32(color));
            }

            if (outlined >= 0)
            {
                ImRect rect = cellRect(outlined);
                rect.Expand(u);
                rect = Edge(popup->DrawList, rect, Color::Dark, Color::Dark);
                rect = Edge(popup->DrawList, rect, Color::Highlight, Color::Highlight);
                Edge(popup->DrawList, rect, Color::Dark, Color::Dark);
            }

            const float width = step * (float) (columns - 1) + cell.x;
            DrawGroove(popup->DrawList, start.x, start.x + width, start.y + Units(91.0f));

            // Smaller than regular buttons
            ImGui::SetCursorScreenPos(start + ImVec2(-u, Units(95.0f)));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(g.Style.FramePadding.x, Units(2.5f)));
            const bool other = ImGui::Button("Other...", ImVec2(Units(62.0f), Units(18.0f)));
            ImGui::PopStyleVar();

            if (other)
                storage.SetBool(pickerKey, true);
        }

        ImGui::EndPopup();
    }

    ImGui::PopID();
    ImGui::EndGroup();

    // Same as ImGui's own color edit, the item is active while the picker is being used
    if (popup != nullptr && g.ActiveId != 0 && g.ActiveIdWindow == popup)
        g.LastItemData.ID = g.ActiveId;

    if (changed && g.LastItemData.ID != 0)
        ImGui::MarkItemEdited(g.LastItemData.ID);

    return changed;
}

static ImRect TitleRect(const ImRect& titleBar)
{
    const float border = Units(3.0f);
    return ImRect(titleBar.Min.x + border, titleBar.Min.y + border, titleBar.Max.x - border, titleBar.Max.y);
}

bool DrawWindow(ImGuiWindow* window, const ImRect& titleBar, bool focused)
{
    if ((window->Flags & ImGuiWindowFlags_NoBackground) != 0)
        return false;

    auto drawList = window->DrawList;
    const ImRect rect = window->Rect();

    if ((window->Flags & ImGuiWindowFlags_Tooltip) != 0)
    {
        DrawFrame(drawList, rect, Frame::Tooltip);
        return true;
    }

    if ((window->Flags & ImGuiWindowFlags_ChildWindow) != 0 && (window->Flags & ImGuiWindowFlags_Popup) == 0)
    {
        if (window->WindowBorderSize > 0.0f)
            DrawFrame(drawList, rect, Frame::StatusPane, false);

        return true;
    }

    if (IsComboPopup(window))
    {
        DrawFrame(drawList, rect, Frame::Popup);
        return true;
    }

    DrawFrame(drawList, rect, Frame::Window);

    if ((window->Flags & ImGuiWindowFlags_NoTitleBar) == 0)
    {
        const ImRect title = TitleRect(titleBar);
        Fill(drawList, title.Min.x, title.Min.y, title.Max.x, title.Max.y,
             GetColor(focused ? Color::Title : Color::TitleInactive));
    }

    return true;
}

void DrawWindowTitle(ImGuiWindow* window, const char* name, bool* open)
{
    const ImRect title = TitleRect(window->TitleBarRect());
    float textEnd = title.Max.x - Units(2.0f);

    if (open != nullptr)
    {
        auto& itemFlags = GImGui->CurrentItemFlags;
        const ImGuiItemFlags itemFlagsBackup = itemFlags;
        itemFlags |= ImGuiItemFlags_NoNavDefaultFocus;
        window->DC.NavLayerCurrent = ImGuiNavLayer_Menu;

        if (ImGui::CloseButton(window->GetID("#CLOSE"), ImVec2(title.Max.x - Units(18.0f), title.Min.y + Units(2.0f))))
            *open = false;

        window->DC.NavLayerCurrent = ImGuiNavLayer_Main;
        itemFlags = itemFlagsBackup;

        textEnd -= Units(18.0f);
    }

    // Comes after the title, so this only knows about the one of the last frame
    if (window->StateStorage.GetInt(helpButtonKey, -2) >= GImGui->FrameCount - 1)
        textEnd -= Units(18.0f);

    // OPTISCALER_I18N: Translate window title before stripping ## so context-qualified keys work.
    const char* titleText = name;
    const char* titleEnd = nullptr;
    if (!ImGui::TranslateTextHook(titleText, titleEnd, true))
        titleEnd = ImGui::FindRenderedTextEnd(name);

    const ImVec4 clip(title.Min.x, title.Min.y, textEnd, title.Max.y);
    window->DrawList->AddText(s_boldFont, Units(FontSize()), title.Min + ImVec2(Units(2.0f), Units(2.0f)),
                              GetColor(Color::TitleText), titleText, titleEnd, 0.0f, &clip);
}

float DialogButtonWidth(const char* label)
{
    return std::max(Units(75.0f), ImGui::CalcTextSize(label, nullptr, true).x + Units(20.0f));
}

bool DialogButton(const char* label, bool isDefault)
{
    s_defaultButton = isDefault;
    const bool pressed = ImGui::Button(label, ImVec2(DialogButtonWidth(label), Units(DialogButtonHeight)));
    s_defaultButton = false;

    return pressed;
}

bool TitleHelpButton()
{
    auto window = ImGui::GetCurrentWindow();
    if (window->SkipItems)
        return false;

    const ImRect title = TitleRect(window->TitleBarRect());
    const ImVec2 pos(title.Max.x - Units(window->HasCloseButton ? 36.0f : 18.0f), title.Min.y + Units(2.0f));
    const ImRect rect(pos, pos + ImVec2(Units(16.0f), Units(14.0f)));
    const ImGuiID id = window->GetID("#HELP");

    window->StateStorage.SetInt(helpButtonKey, GImGui->FrameCount);

    ImGui::PushClipRect(title.Min, title.Max, false);

    const auto navLayer = window->DC.NavLayerCurrent;
    window->DC.NavLayerCurrent = ImGuiNavLayer_Menu;

    bool clicked = false;
    if (ImGui::ItemAdd(rect, id, nullptr, ImGuiItemFlags_NoNavDefaultFocus))
    {
        bool hovered, held;
        clicked = ImGui::ButtonBehavior(rect, id, &hovered, &held);

        const bool pressed = hovered && held;
        const float shift = Units(pressed ? 1.0f : 0.0f);
        DrawFrame(window->DrawList, rect, pressed ? Frame::ButtonPressed : Frame::Button);
        DrawSprite(window->DrawList, pos + ImVec2(Units(5.0f) + shift, Units(2.0f) + shift), Sprite::Help,
                   GetColor(Color::Dark));
    }

    window->DC.NavLayerCurrent = navLayer;
    ImGui::PopClipRect();

    return clicked;
}

int TabStrip(const ImVector<TabItem>& tabs, int selected, float pageHeight)
{
    auto window = ImGui::GetCurrentWindow();
    auto drawList = window->DrawList;

    const ImVec2 start = window->DC.CursorPos;
    const float width = ImGui::GetContentRegionAvail().x;
    const float tabHeight = Units(18.0f);
    const float raise = Units(2.0f); // The selected tab is larger by this much
    const float padding = Units(6.0f);

    struct Place
    {
        float x;
        float width;
        int row;
    };

    ImVector<Place> places;
    places.resize(tabs.Size);

    // Tabs that don't fit go to another row
    const float rowWidth = width - raise * 2.0f;

    for (int i = 0; i < tabs.Size; i++)
    {
        ImGuiTextTranslateSuppressGuard suppress(ImGui::GetTextTranslateHooks(), !tabs[i].translate); // OPTISCALER_I18N
        const float textWidth = ImGui::CalcTextSize(tabs[i].label, nullptr, true).x;
        places[i] = { 0.0f, std::min(textWidth + padding * 2.0f, rowWidth), 0 };
    }

    auto fillRows = [&](float limit)
    {
        float x = 0.0f;
        int row = 0;

        for (auto& place : places)
        {
            if (x > 0.0f && x + place.width > limit)
            {
                x = 0.0f;
                row++;
            }

            place.x = x;
            place.row = row;
            x += place.width;
        }

        return row + 1;
    };

    const int rows = fillRows(rowWidth);

    // Narrowest limit with the same number of rows, the last one would be nearly empty otherwise
    if (rows > 1)
    {
        float limit = rowWidth;
        while (limit > Units(8.0f) && fillRows(limit - Units(8.0f)) == rows)
            limit -= Units(8.0f);

        fillRows(limit);
    }

    // With more than one row all of them are stretched to the whole width
    if (rows > 1)
    {
        for (int row = 0; row < rows; row++)
        {
            float used = 0.0f;
            int count = 0;

            for (const auto& place : places)
            {
                if (place.row == row)
                {
                    used += place.width;
                    count++;
                }
            }

            const float extra = rowWidth - used;
            int index = 0;

            for (auto& place : places)
            {
                if (place.row != row)
                    continue;

                const float before = ImFloor(extra * (float) index / (float) count);
                const float after = ImFloor(extra * (float) (index + 1) / (float) count);
                place.x += before;
                place.width += after - before;
                index++;
            }
        }
    }

    // The row of the selected tab is the one that touches the page
    const int frontRow = selected >= 0 && selected < tabs.Size ? places[selected].row : rows - 1;
    const float pageTop = start.y + raise + tabHeight * (float) rows;

    s_pageRect = ImRect(start.x, pageTop, start.x + width, std::max(pageTop + Units(8.0f), start.y + pageHeight));
    ImGui::ItemSize(ImVec2(width, pageTop - start.y));

    int clicked = -1;

    auto drawTab = [&](int i)
    {
        const auto& place = places[i];
        const bool isSelected = i == selected;

        // Rows in front of the selected one move behind it
        const int line = (place.row - frontRow - 1 + rows) % rows;

        ImRect rect;
        rect.Min = ImVec2(start.x + raise + place.x, start.y + raise + tabHeight * (float) line);
        rect.Max = ImVec2(rect.Min.x + place.width, rect.Min.y + tabHeight);

        // Tabs can have the same names
        ImGui::PushID(i);
        const ImGuiID id = window->GetID("#Tab");
        ImGui::PopID();

        const bool visible = ImGui::ItemAdd(rect, id);

        bool hovered, held;
        if (ImGui::ButtonBehavior(rect, id, &hovered, &held, ImGuiButtonFlags_PressedOnClick))
            clicked = i;

        // OPTISCALER_I18N: Suppress tooltip and label translation for third-party plugin tabs.
        ImGuiTextTranslateSuppressGuard suppress(ImGui::GetTextTranslateHooks(), !tabs[i].translate);

        if (tabs[i].tooltip != nullptr && tabs[i].tooltip[0] != 0 &&
            ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && ImGui::BeginTooltip())
        {
            ImGui::TextUnformatted(tabs[i].tooltip);
            ImGui::EndTooltip();
        }

        if (!visible)
            return;

        const float u = Units(1.0f);
        ImVec2 textPos(rect.Min.x + padding, rect.Min.y + Units(3.0f));

        if (rows > 1)
            textPos.x =
                rect.Min.x + ImFloor((place.width - ImGui::CalcTextSize(tabs[i].label, nullptr, true).x) * 0.5f);

        if (isSelected)
        {
            rect.Min -= ImVec2(raise, raise);
            rect.Max += ImVec2(raise, u); // Covers the top line of the page
            textPos.y -= raise;
        }

        // Sides are drawn from top to bottom, without the cut corners
        const float x1 = rect.Min.x, y1 = rect.Min.y, x2 = rect.Max.x, y2 = rect.Max.y;
        Fill(drawList, x1 + u, y1 + u, x2 - 2.0f * u, y2, GetColor(Color::Face));
        Fill(drawList, x1 + 2.0f * u, y1, x2 - 2.0f * u, y1 + u, GetColor(Color::Highlight));
        Fill(drawList, x1 + u, y1 + u, x1 + 2.0f * u, y1 + 2.0f * u, GetColor(Color::Highlight));
        Fill(drawList, x1, y1 + 2.0f * u, x1 + u, y2, GetColor(Color::Highlight));
        Fill(drawList, x2 - 2.0f * u, y1 + u, x2 - u, y1 + 2.0f * u, GetColor(Color::Dark));
        Fill(drawList, x2 - 2.0f * u, y1 + 2.0f * u, x2 - u, y2, GetColor(Color::Shadow));
        Fill(drawList, x2 - u, y1 + 2.0f * u, x2, y2, GetColor(Color::Dark));

        // OPTISCALER_I18N: Translate built-in tab label before stripping ## so AddText matches CalcTextSize.
        const char* tabText = tabs[i].label;
        const char* tabEnd = nullptr;
        if (!ImGui::TranslateTextHook(tabText, tabEnd, true))
            tabEnd = ImGui::FindRenderedTextEnd(tabs[i].label);

        const ImVec4 clip(x1, y1, x2 - 2.0f * u, y2);
        drawList->AddText(ImGui::GetFont(), ImGui::GetFontSize(), textPos, GetColor(Color::Text), tabText, tabEnd,
                          0.0f, &clip);

        if (isSelected && IsFocused(id))
        {
            ImRect focus(textPos, textPos + ImGui::CalcTextSize(tabs[i].label, nullptr, true));
            focus.Expand(ImVec2(2.0f * u, u));
            DrawFocusRect(drawList, focus, GetColor(Color::Dark));
        }
    };

    // From the back to the front, the page covers the rows behind it and the selected tab goes over the page
    for (int line = 0; line < rows; line++)
    {
        for (int i = 0; i < tabs.Size; i++)
        {
            if (i != selected && (places[i].row - frontRow - 1 + rows) % rows == line)
                drawTab(i);
        }
    }

    DrawFrame(drawList, s_pageRect, Frame::Button);

    if (selected >= 0 && selected < tabs.Size)
        drawTab(selected);

    return clicked;
}

void BeginPage(const char* id, bool slowRedraw)
{
    const float border = Units(2.0f);
    const ImRect rect = s_pageRect;
    auto& storage = ImGui::GetCurrentWindow()->StateStorage;

    ImGui::SetCursorScreenPos(rect.Min + ImVec2(border, border));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Units(8.0f), Units(8.0f)));
    ImGui::BeginChild(id, rect.GetSize() - ImVec2(border * 2.0f, border * 2.0f),
                      ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
    ImGui::PopStyleVar();

    auto window = ImGui::GetCurrentWindow();
    s_pages.push_back({ rect, window });

    // Another tab, the first page shown doesn't count as a switch
    const ImGuiID shownPage = (ImGuiID) storage.GetInt(shownPageKey, 0);
    if (shownPage != window->ID)
    {
        storage.SetInt(shownPageKey, (int) window->ID);
        storage.SetInt(redrawStepKey, slowRedraw && shownPage != 0 ? 0 : redrawSteps);
        storage.SetFloat(redrawTimeKey, 0.0f);
    }
}

void EndPage()
{
    ImGui::EndChild();

    const Page page = s_pages.back();
    s_pages.pop_back();

    auto& storage = ImGui::GetCurrentWindow()->StateStorage;
    int step = storage.GetInt(redrawStepKey, redrawSteps);

    if (step < redrawSteps)
    {
        step++;
        const float time = storage.GetFloat(redrawTimeKey, 0.0f) + ImGui::GetIO().DeltaTime;
        const float done = std::max((float) step / (float) redrawSteps, time / redrawTimeLimit);

        if (done < 1.0f)
        {
            // Whole rectangles, they have 6 indices
            int left = (int) ((float) CountIndices(page.window) * done) / 6 * 6;
            LimitIndices(page.window, left);
        }
        else
        {
            step = redrawSteps;
        }

        storage.SetInt(redrawStepKey, step);
        storage.SetFloat(redrawTimeKey, time);
    }

    // The border of the page isn't part of the child window
    ImGui::SetCursorScreenPos(ImVec2(page.rect.Min.x, page.rect.Max.y));
    ImGui::Dummy(ImVec2(page.rect.GetWidth(), 0.0f));
}

float StatusPaneHeight() { return Units(19.0f); }

void StatusPane(const char* label, const char* text, const ImVec4& textColor, float width)
{
    auto window = ImGui::GetCurrentWindow();

    if (width <= 0.0f)
        width = ImGui::GetContentRegionAvail().x;

    const ImVec2 pos = window->DC.CursorPos;
    const ImRect rect(pos, pos + ImVec2(width, StatusPaneHeight()));

    ImGui::ItemSize(rect);
    if (!ImGui::ItemAdd(rect, 0))
        return;

    DrawFrame(window->DrawList, rect, Frame::StatusPane, false);

    const ImVec4 clip(rect.Min.x, rect.Min.y, rect.Max.x - Units(2.0f), rect.Max.y);
    ImVec2 textPos = rect.Min + ImVec2(Units(4.0f), Units(3.0f));
    auto font = ImGui::GetFont();
    const float size = ImGui::GetFontSize();

    // OPTISCALER_I18N: Translate label and status text so AddText matches CalcTextSize.
    const char* labelText = label;
    const char* labelEnd = nullptr;
    ImGui::TranslateTextHook(labelText, labelEnd, false);
    const char* valueText = text;
    const char* valueEnd = nullptr;
    ImGui::TranslateTextHook(valueText, valueEnd, false);

    window->DrawList->AddText(font, size, textPos, GetColor(Color::Text), labelText, labelEnd, 0.0f, &clip);
    {
        ImGuiTextTranslateSuppressGuard suppress(ImGui::GetTextTranslateHooks());
        textPos.x += ImGui::CalcTextSize(labelText, labelEnd).x + Units(4.0f);
    }
    window->DrawList->AddText(font, size, textPos, ImGui::GetColorU32(textColor), valueText, valueEnd, 0.0f, &clip);
}
} // namespace ModernTheme
