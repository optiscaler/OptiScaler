#pragma once

// "Modern" theme for Dear ImGui: bitmap font, beveled controls and whole number scaling.
// Doesn't depend on anything but Dear ImGui and C++17, only one context can use it at a time.
//
// ImGui can't be styled that far from the outside, so its widgets call into this. Those changes are in imgui.cpp and
// imgui_widgets.cpp, marked with [ModernTheme], and have to be carried over when ImGui gets updated. They do nothing
// unless a Scope is alive, so windows with the theme and with a regular style can be mixed.
//
// Once:            ImFont* font = ModernTheme::EnsureFonts();
//                  ModernTheme::ApplyStyle(ImGui::GetStyle(), scale);
// Every frame:     ModernTheme::Scope scope(true);
//                  ImGui::PushFont(font, ModernTheme::Units(ModernTheme::FontSize()));
//                  ... regular ImGui code and the widgets below ...
//                  ImGui::PopFont();
// With a context:  ModernTheme::ForgetFonts() after destroying it
//
// Sizes passed as "units" are in pixels of the original design, one unit covers Scale() x Scale() pixels.

#include "imgui.h"
#include "imgui_internal.h"

#include <functional>
#include <string>

namespace ModernTheme
{
// SETUP -----------------------------

// Keeps the theme in use for everything drawn during its lifetime, needs the fonts
class Scope
{
  public:
    explicit Scope(bool enable);
    ~Scope();

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

  private:
    bool _previous;
};

bool IsActive();
int Scale();
inline float Units(float units) { return units * (float) Scale(); }

// Size the regular font has at 1x
float FontSize();

// The closest size the bitmap font can have, a whole multiple of FontSize()
float SnapFontSize(float size);

// Adds the fonts to the atlas of the current context when they aren't there yet, returns the regular one
// The optional fallback (compressed, base85) has the characters the theme's own font is missing
// OPTISCALER_I18N: Optional extra UTF-8 fallback TTF/OTF/TTC paths merged behind fallbackFontBase85.
// RebuildFonts() replaces existing ModernTheme fonts cleanly (updating io.FontDefault if it pointed
// to the old regular font before calling RemoveFont) and returns the new regular font.
ImFont* EnsureFonts(const char* fallbackFontBase85 = nullptr, const char* const* extraFallbackFontPaths = nullptr,
                    int extraFallbackFontCount = 0);
ImFont* RebuildFonts(const char* fallbackFontBase85 = nullptr, const char* const* extraFallbackFontPaths = nullptr,
                     int extraFallbackFontCount = 0);
void ForgetFonts();

// Sets sizes (already scaled, don't use ScaleAllSizes on top) and colors
// Tone mapping is only applied to the theme's own colors, the ones in the style are left without it
void ApplyStyle(ImGuiStyle& style, int scale, ImVec4 (*toneMap)(const ImVec4&) = nullptr);

// WIDGETS -----------------------------

// Integer slider over [0, stepCount) with a tick for every step and stepName(step) as the shown text
// Clicking a step applies it right away, while dragging only applies the step it's released on,
// so going from the first to the last one doesn't go through everything in between
// Returns true when step got changed. Also works without the theme, with lines between the steps
bool StepSlider(const char* label, int& step, int stepCount, const std::function<std::string(int)>& stepName);

// Text with up and down buttons, for a short list of values. Returns -1 or 1 when one of them got pressed
int SpinBox(const char* label, const char* text);

// Button showing the color, opens a palette. ImGui's color edits turn into this one
constexpr float ColorDropdownWidth = 42.0f;
bool ColorDropdown(const char* label, float col[4], ImGuiColorEditFlags flags);

// Buttons of a dialog, at least as wide as the ones in Windows
constexpr float DialogButtonHeight = 23.0f;
float DialogButtonWidth(const char* label);
bool DialogButton(const char* label, bool isDefault = false);

// Question mark in the title bar of the current window
bool TitleHelpButton();

// Property sheet: the tabs and the page below them. BeginPage has to be called right after TabStrip
struct TabItem
{
    const char* label;
    const char* tooltip = nullptr;
    bool translate = true; // OPTISCALER_I18N: false for third-party plugin tabs
};

// Returns the index of the clicked tab or -1
int TabStrip(const ImVector<TabItem>& tabs, int selected, float pageHeight);

// Pages need different IDs, slowRedraw shows a new one piece by piece like a slow PC would
void BeginPage(const char* id, bool slowRedraw = false);
void EndPage();

// Pane of a status bar, width 0 takes the rest of the line
void StatusPane(const char* label, const char* text, const ImVec4& textColor, float width);
float StatusPaneHeight();

// Whether the last selectable got the selection color as its background, for drawing on top of it
bool IsItemHighlighted();

// DRAWING -----------------------------
enum class Frame
{
    Window, // Raised, border of a window
    Button, // Raised
    ButtonPressed,
    ButtonDefault, // Raised with a black outline
    ArrowButton,   // Raised, the small buttons inside of other controls
    ArrowButtonPressed,
    Field, // Sunken white box
    FieldDisabled,
    FieldDark,
    Popup,
    Tooltip,
    StatusPane, // Thin sunken border
    Groove,     // Etched outline
};

enum class Color
{
    Face,
    Light,
    Highlight,
    Shadow,
    Dark,
    Field,
    FieldDark,
    Text,
    Select,
    SelectText,
    SelectFocus,
    Title,
    TitleInactive,
    TitleText,
    Tooltip,
    COUNT
};

enum class Sprite
{
    Check,
    ArrowUp,
    ArrowDown,
    ArrowLeft,
    ArrowRight,
    SpinUp,
    SpinDown,
    DropDown, // Smaller arrow of a color button
    Close,
    Help,
};

ImU32 GetColor(Color color);

void DrawFrame(ImDrawList* drawList, const ImRect& rect, Frame frame, bool fill = true);
void DrawFocusRect(ImDrawList* drawList, const ImRect& rect, ImU32 color);
void DrawGroove(ImDrawList* drawList, float x1, float x2, float y);
// Title text takes the space between gapMinX and gapMaxX out of the top line
void DrawGroupBox(ImDrawList* drawList, const ImRect& rect, float gapMinX = 0.0f, float gapMaxX = 0.0f);
void DrawSprite(ImDrawList* drawList, ImVec2 pos, Sprite sprite, ImU32 color);
void DrawSpriteCentered(ImDrawList* drawList, const ImRect& rect, Sprite sprite, bool pressed);

// CALLED BY IMGUI -----------------------------
constexpr float CheckboxSize = 13.0f;
constexpr float SliderGrabSize = 11.0f;

void DrawButton(ImDrawList* drawList, const ImRect& rect, bool pressed, bool focused);
void DrawCheckbox(ImDrawList* drawList, ImVec2 pos, bool checked, bool mixed, bool pressed);
void DrawRadioButton(ImDrawList* drawList, ImVec2 pos, bool active, bool pressed);
void DrawTreeToggle(ImDrawList* drawList, ImVec2 pos, bool open);
void DrawSlider(ImDrawList* drawList, const ImRect& track, float grabCenterX);
void DrawScrollbarTrack(ImDrawList* drawList, const ImRect& rect);

// Text of disabled controls is etched into the surface. Draws the light half and returns the color of the other one
ImU32 EtchedText(ImDrawList* drawList, ImFont* font, float fontSize, const ImVec2& pos, const char* text,
                 const char* textEnd, float wrapWidth, const ImVec4* clipRect);

bool IsFocused(ImGuiID id);
bool IsComboPopup(const ImGuiWindow* window);

// Background of a list item. Returns true when it's the highlighted one, its text needs the selection's color then
bool DrawListItem(ImGuiWindow* window, ImGuiID id, const ImRect& rect, bool hovered, bool selected);
void SetItemHighlighted(bool highlighted);

// Line between groups of items in a dropdown
void ListSeparator();

// Area of a slider that isn't used by its value
ImRect SliderTrack(ImGuiID id, const ImRect& frame, float valueWidth);

// Up and down buttons inside the right end of an input, -1 or 1 when one of them got pressed
constexpr float SpinnerWidth = 18.0f;
int Spinner(const ImRect& field);

// Background, border and title bar. Returns false for windows that keep the default look
bool DrawWindow(ImGuiWindow* window, const ImRect& titleBar, bool focused);
void DrawWindowTitle(ImGuiWindow* window, const char* name, bool* open);
} // namespace ModernTheme
