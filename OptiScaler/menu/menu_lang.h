#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace MenuLang
{
using HasGlyphFn = bool (*)(uint32_t codepoint, void* userData);

struct LangEntry
{
    std::string id;      // file stem without .txt ("" for English)
    std::string display; // @language display name (or file stem)
    bool hasNonAscii = false;
};

struct ScopedSuspend
{
    ScopedSuspend();
    ~ScopedSuspend();
    ScopedSuspend(const ScopedSuspend&) = delete;
    ScopedSuspend& operator=(const ScopedSuspend&) = delete;
};

std::filesystem::path LangDir();
const std::vector<LangEntry>& ListLanguages(bool forceRefresh = false);
bool HasLanguagePacks();
bool Sync();
const std::string& CurrentLanguage();
bool IsActive();
bool NeedsFallbackFont();
void UpdateFontCoverage(HasGlyphFn hasGlyph, void* userData);
bool CanFontDisplayText(std::string_view text, HasGlyphFn hasGlyph, void* userData);
bool IsSuspendedDueToFont();
std::vector<std::string> ResolveFallbackFontPaths();
const char* TranslateDisplay(const char* text, const char* textEnd = nullptr, const char** outEnd = nullptr);
const char* TranslateFormat(const char* fmt, bool* outSuppressResult = nullptr);
void InstallImGuiHooks();
void UninstallImGuiHooks();
} // namespace MenuLang
