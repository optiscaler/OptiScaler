#include "pch.h"
#include "menu_lang.h"
#include "Util.h"

#include <imgui/imgui_internal.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace MenuLang
{
namespace
{
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr std::chrono::milliseconds mtimeCheckInterval { 1000 };
constexpr std::chrono::milliseconds listScanInterval { 2000 };
constexpr size_t maxFallbacks = 6;

struct PrintfInfo
{
    std::vector<std::string> specs;
    bool hasEscapedPct = false;
    bool hasStrayPct = false;
};

struct CatalogEntry
{
    std::string_view raw;
    std::string_view display;
    bool trHasStrayPct = false;
};

struct Catalog
{
    std::string id;
    std::string fontSpec;
    std::deque<std::string> store; // Never moves elements -> pointers stay valid for catalog lifetime
    std::unordered_map<std::string_view, CatalogEntry> map;
    std::vector<uint32_t> requiredCodePoints;
    size_t entries = 0;
    size_t rejected = 0;
    bool hasNonAscii = false;
    bool needsNonLatinFont = false;
    bool fileLoaded = false;
};

struct PackMeta
{
    fs::file_time_type writeTime {};
    std::string display;
    std::string fontSpec;
};

thread_local int _suppressDepth = 0;
thread_local std::shared_ptr<const Catalog> _tlsCatalog;
std::atomic<bool> _activeAtomic { false };

std::shared_mutex _catalogMutex;
std::shared_ptr<const Catalog> _catalog;
bool _fontCoverageKnown = false;
bool _fontCoversCatalog = true;

bool _syncedOnce = false;
bool _loadedFileExisted = false;
fs::path _loadedDir;
std::string _loadedConfigLang;
std::string _loadedLang;
fs::path _loadedPath;
fs::file_time_type _loadedWriteTime {};
Clock::time_point _lastMtimeCheck = Clock::time_point::min();

std::vector<LangEntry> _cachedLanguages { LangEntry { "", "English", false } };
std::vector<std::string> _cachedPackFonts;
std::unordered_map<std::string, PackMeta> _packMetaCache;
fs::path _lastScannedDir;
Clock::time_point _lastScanTime = Clock::time_point::min();
bool _hasScanned = false;
bool _langListDirty = true;

bool CharIn(std::string_view set, char c) { return set.find(c) != std::string_view::npos; }

std::string AsciiLower(std::string_view s)
{
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i)
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    return out;
}

bool AsciiEq(std::string_view a, std::string_view b) { return a.size() == b.size() && AsciiLower(a) == AsciiLower(b); }

std::string_view TrimAscii(std::string_view s)
{
    const size_t begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos)
        return {};
    const size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(begin, end - begin + 1);
}

std::string PathKey(const fs::path& p)
{
    std::string key = AsciiLower(wstring_to_string(p.lexically_normal().wstring()));
    std::replace(key.begin(), key.end(), '/', '\\');
    return key;
}

bool IsInvisibleCodePoint(uint32_t cp)
{
    return cp == 0x00ADu || cp == 0x034Fu || cp == 0x061Cu || (cp >= 0x200Bu && cp <= 0x200Fu) ||
           (cp >= 0x202Au && cp <= 0x202Eu) || (cp >= 0x2060u && cp <= 0x206Fu) || (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
           cp == 0xFEFFu;
}

// Marks non-ASCII / non-Latin scripts and optionally collects BMP non-ASCII code points for font coverage checks.
void ScanUtf8(std::string_view s, bool& nonAscii, bool& nonLatin, std::vector<uint32_t>* outCodePoints = nullptr)
{
    if (s.empty())
        return;

    const char* p = s.data();
    const char* const end = p + s.size();
    while (p < end)
    {
        if (static_cast<unsigned char>(*p) < 0x80u)
        {
            ++p;
            continue;
        }

        nonAscii = true;
        unsigned int cp = 0;
        const int len = ImTextCharFromUtf8(&cp, p, end);
        p += (len > 0) ? len : 1;
        if (len <= 0 || cp == static_cast<unsigned int>(IM_UNICODE_CODEPOINT_INVALID) || cp > 0xFFFFu ||
            IsInvisibleCodePoint(cp))
            continue;

        if (cp > 0x052Fu && (cp < 0x2000u || cp > 0x2BFFu))
            nonLatin = true;

        if (outCodePoints != nullptr && cp >= 0x80u)
            outCodePoints->push_back(static_cast<uint32_t>(cp));
    }
}

// Extracts printf conversions in strict order. Skips literal "%%" and omits the space flag so "1% low" / "100 %)"
// are stray '%' and unsafe "% s" / "% n" / "%1$s" set hasStrayPct.
PrintfInfo ParsePrintf(std::string_view s)
{
    PrintfInfo info;
    auto skipWidth = [&](size_t& j)
    {
        if (j < s.size() && s[j] == '*')
            ++j;
        else
            while (j < s.size() && s[j] >= '0' && s[j] <= '9')
                ++j;
    };
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] != '%')
            continue;
        if (i + 1 < s.size() && s[i + 1] == '%')
        {
            info.hasEscapedPct = true;
            ++i;
            continue;
        }
        size_t j = i + 1;
        while (j < s.size() && CharIn("-+#0", s[j]))
            ++j;
        skipWidth(j);
        if (j < s.size() && s[j] == '.')
            skipWidth(++j);
        if (j < s.size())
        {
            if (s[j] == 'h' || s[j] == 'l')
            {
                if (j + 1 < s.size() && s[j + 1] == s[j])
                    j += 2;
                else
                    j += 1;
            }
            else if (CharIn("jztL", s[j]))
            {
                ++j;
            }
            else if (s[j] == 'I')
            {
                if (j + 2 < s.size() && ((s[j + 1] == '6' && s[j + 2] == '4') || (s[j + 1] == '3' && s[j + 2] == '2')))
                    j += 3;
                else
                    j += 1;
            }
        }
        if (j < s.size() && CharIn("diouxXeEfgGaAcspn", s[j]))
        {
            info.specs.emplace_back(s.substr(i, j - i + 1));
            i = j;
        }
        else
        {
            info.hasStrayPct = true;
        }
    }
    return info;
}

void Unquote(std::string_view line, size_t from, std::string& out)
{
    const size_t q = line.find('"', from);
    if (q == std::string_view::npos)
        return;

    std::string parsed;
    for (size_t i = q + 1; i < line.size(); ++i)
    {
        if (line[i] == '"')
        {
            out.append(parsed);
            return;
        }
        if (line[i] == '\\' && i + 1 < line.size())
        {
            const char esc = line[++i];
            switch (esc)
            {
            case 'n':
                parsed.push_back('\n');
                break;
            case 'r':
                parsed.push_back('\r');
                break;
            case 't':
                parsed.push_back('\t');
                break;
            case '"':
            case '\\':
                parsed.push_back(esc);
                break;
            default:
                parsed.push_back('\\');
                parsed.push_back(esc);
                break;
            }
        }
        else
        {
            parsed.push_back(line[i]);
        }
    }
}

template <typename Fn> bool ParseGettextFile(const fs::path& path, Fn&& onEntry)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open())
        return false;
    std::string text((std::istreambuf_iterator<char>(file)), {});
    if (file.bad())
        return false;
    if (text.starts_with("\xEF\xBB\xBF"))
        text.erase(0, 3);

    auto matchKw = [](std::string_view l, size_t o, std::string_view kw)
    {
        return o + kw.size() <= l.size() && l.compare(o, kw.size(), kw) == 0 &&
               (o + kw.size() == l.size() || CharIn(" \t\"", l[o + kw.size()]));
    };

    std::string id;
    std::string str;
    int sec = 0; // 1 = msgid, 2 = msgstr
    bool have = false;
    auto flush = [&]()
    {
        if (have)
            onEntry(id, str);
        id.clear();
        str.clear();
        have = false;
        sec = 0;
    };

    for (size_t pos = 0; pos <= text.size();)
    {
        const size_t nl = std::min(text.size(), text.find('\n', pos));
        std::string_view line(text.data() + pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        const size_t b = line.find_first_not_of(" \t");
        if (b == std::string_view::npos || line[b] == '#')
        {
            if (b == std::string_view::npos && sec == 2)
                flush();
            continue;
        }
        if (matchKw(line, b, "msgid"))
        {
            flush();
            sec = 1;
            have = true;
            Unquote(line, b + 5, id);
        }
        else if (matchKw(line, b, "msgstr") && have)
        {
            sec = 2;
            Unquote(line, b + 6, str);
        }
        else if (line[b] == '"' && sec != 0)
        {
            Unquote(line, b, sec == 1 ? id : str);
        }
    }
    flush();
    return true;
}

std::shared_ptr<Catalog> LoadCatalog(const std::string& id, const fs::path& path)
{
    auto cat = std::make_shared<Catalog>();
    cat->fileLoaded = ParseGettextFile(
        path,
        [&](const std::string& msgid, const std::string& msgstr)
        {
            if (msgid == "@language")
            {
                ScanUtf8(msgstr, cat->hasNonAscii, cat->needsNonLatinFont);
            }
            else if (msgid == "@font")
            {
                cat->fontSpec = msgstr;
            }
            else if (!msgid.empty() && !msgstr.empty() && (msgid != msgstr || msgid.find("##") != std::string::npos))
            {
                const PrintfInfo en = ParsePrintf(msgid);
                const PrintfInfo tr = ParsePrintf(msgstr);
                const bool enPrintf = (!en.specs.empty() || en.hasEscapedPct) && !en.hasStrayPct;
                if (en.specs != tr.specs || (enPrintf && tr.hasStrayPct))
                {
                    ++cat->rejected;
                    LOG_WARN("Rejected translation with mismatched printf specifiers for msgid: {}", msgid);
                    return;
                }
                const std::string& val = cat->store.emplace_back(msgstr);
                const size_t hp = val.find("##");
                const std::string_view disp =
                    hp == std::string::npos ? std::string_view(val) : cat->store.emplace_back(val.substr(0, hp));
                const CatalogEntry entry { val, disp, tr.hasStrayPct };
                if (auto it = cat->map.find(std::string_view(msgid)); it != cat->map.end())
                {
                    it->second = entry;
                }
                else
                {
                    cat->map.emplace(std::string_view(cat->store.emplace_back(msgid)), entry);
                    ++cat->entries;
                }
            }
        });
    if (cat->fileLoaded)
    {
        cat->id = id;
        for (const auto& [_, entry] : cat->map)
            ScanUtf8(entry.raw, cat->hasNonAscii, cat->needsNonLatinFont, &cat->requiredCodePoints);
        std::sort(cat->requiredCodePoints.begin(), cat->requiredCodePoints.end());
        cat->requiredCodePoints.erase(std::unique(cat->requiredCodePoints.begin(), cat->requiredCodePoints.end()),
                                      cat->requiredCodePoints.end());
    }
    return cat;
}

bool HasLangLocked() { return _catalog && _catalog->fileLoaded && !_catalog->id.empty(); }

bool SuspendedLocked()
{
    if (!HasLangLocked() || _catalog->requiredCodePoints.empty())
        return false;
    return _fontCoverageKnown ? !_fontCoversCatalog : _catalog->needsNonLatinFont;
}

void UpdateActiveFlagLocked()
{
    _activeAtomic.store(HasLangLocked() && !SuspendedLocked() && !_catalog->map.empty(), std::memory_order_relaxed);
}

bool HookTranslateText(const char* text, const char* textEnd, bool hideAfterHash, const char** outBegin,
                       const char** outEnd)
{
    if (text == nullptr || _suppressDepth > 0 || !_activeAtomic.load(std::memory_order_relaxed))
        return false;
    const char* fullEnd = text;
    while ((textEnd == nullptr || fullEnd < textEnd) && *fullEnd != '\0')
        ++fullEnd;
    if (fullEnd == text)
        return false;

    const std::string_view full(text, static_cast<size_t>(fullEnd - text));
    const size_t hashPos = hideAfterHash ? full.find("##") : std::string_view::npos;
    if (hashPos == 0)
        return false;

    std::shared_ptr<const Catalog> retired;
    std::shared_lock lock(_catalogMutex);
    if (!_catalog || _catalog->map.empty() || SuspendedLocked())
        return false;

    auto emit = [&](std::string_view r)
    {
        if (r.empty())
            return false;
        if (_tlsCatalog != _catalog)
        {
            retired = std::move(_tlsCatalog);
            _tlsCatalog = _catalog;
        }
        if (outBegin != nullptr)
            *outBegin = r.data();
        if (outEnd != nullptr)
            *outEnd = r.data() + r.size();
        return true;
    };
    if (!hideAfterHash)
    {
        const auto it = _catalog->map.find(full);
        return it != _catalog->map.end() && emit(it->second.raw);
    }
    if (hashPos != std::string_view::npos)
    {
        if (const auto it = _catalog->map.find(full); it != _catalog->map.end() && emit(it->second.display))
            return true;
    }
    const std::string_view key = hashPos != std::string_view::npos ? full.substr(0, hashPos) : full;
    const auto it = _catalog->map.find(key);
    return it != _catalog->map.end() && emit(it->second.display);
}

const char* HookTranslateFormat(const char* fmt, bool* outSuppressResult)
{
    if (outSuppressResult != nullptr)
        *outSuppressResult = false;
    if (fmt == nullptr || *fmt == '\0' || _suppressDepth > 0 || !_activeAtomic.load(std::memory_order_relaxed) ||
        (fmt[0] == '%' && fmt[1] == 's' && fmt[2] == '\0'))
        return fmt;
    if (outSuppressResult != nullptr)
        *outSuppressResult = true;

    std::shared_ptr<const Catalog> retired;
    std::shared_lock lock(_catalogMutex);
    if (!_catalog || _catalog->map.empty() || SuspendedLocked())
        return fmt;
    const auto it = _catalog->map.find(std::string_view(fmt));
    // Unconditionally reject any stray or space-flagged '%' (e.g. "% s", "% n", "%1$s") before vsnprintf.
    if (it == _catalog->map.end() || it->second.trHasStrayPct)
        return fmt;
    if (_tlsCatalog != _catalog)
    {
        retired = std::move(_tlsCatalog);
        _tlsCatalog = _catalog;
    }
    return it->second.raw.data();
}

int HookFormatTextV(char* buf, size_t bufSize, const char* fmt, va_list args, bool* outSuppressResult)
{
    if (outSuppressResult != nullptr)
        *outSuppressResult = false;
    if (buf == nullptr || bufSize == 0)
        return 0;
    if (fmt == nullptr || *fmt == '\0' || _suppressDepth > 0 || !_activeAtomic.load(std::memory_order_relaxed) ||
        (fmt[0] == '%' && fmt[1] == 's' && fmt[2] == '\0'))
        return std::vsnprintf(buf, bufSize, fmt != nullptr ? fmt : "", args);

    if (outSuppressResult != nullptr)
        *outSuppressResult = true;

    std::shared_ptr<const Catalog> snap;
    bool suspended = false;
    {
        std::shared_lock lock(_catalogMutex);
        snap = _catalog;
        suspended = SuspendedLocked();
    }

    const char* resolvedFmt = fmt;
    if (snap && !snap->map.empty() && !suspended)
    {
        const auto it = snap->map.find(std::string_view(fmt));
        // Unconditionally reject any stray or space-flagged '%' (e.g. "% s", "% n", "%1$s") before vsnprintf.
        if (it != snap->map.end() && !it->second.trHasStrayPct)
            resolvedFmt = it->second.raw.data();
    }

    return std::vsnprintf(buf, bufSize, resolvedFmt, args);
}

void HookPushSuppress() { ++_suppressDepth; }
void HookPopSuppress() { _suppressDepth = std::max(0, _suppressDepth - 1); }

const ImGuiTextTranslateHooks _imguiHooks {
    &HookTranslateText, &HookTranslateFormat, &HookFormatTextV, &HookPushSuppress, &HookPopSuppress,
};
} // namespace

ScopedSuspend::ScopedSuspend() { HookPushSuppress(); }
ScopedSuspend::~ScopedSuspend() { HookPopSuppress(); }

fs::path LangDir()
{
    if (auto* cfg = Config::Instance();
        cfg != nullptr && cfg->MainDllPath.has_value() && !cfg->MainDllPath.value().empty())
        return fs::path(cfg->MainDllPath.value()) / L"lang";
    return Util::DllPath().parent_path() / L"lang";
}

const std::vector<LangEntry>& ListLanguages(bool forceRefresh)
{
    const fs::path dir = LangDir();
    const auto now = Clock::now();
    if (_hasScanned && !forceRefresh && !_langListDirty && dir == _lastScannedDir &&
        (now - _lastScanTime) < listScanInterval)
        return _cachedLanguages;

    _lastScanTime = now;
    _lastScannedDir = dir;
    _hasScanned = true;
    _langListDirty = false;

    std::vector<std::pair<LangEntry, std::string>> packs;
    std::error_code ec;
    if (fs::is_directory(dir, ec) && !ec)
    {
        for (const auto& item : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec))
        {
            std::error_code eec;
            if (ec || !item.is_regular_file(eec) || eec ||
                !AsciiEq(wstring_to_string(item.path().extension().wstring()), ".txt"))
                continue;
            const std::string stem = wstring_to_string(item.path().stem().wstring());
            if (stem.empty() || AsciiEq(stem, "english") || AsciiEq(stem, "readme"))
                continue;

            const auto mtime = item.last_write_time(eec);
            const fs::file_time_type stamp = eec ? fs::file_time_type {} : mtime;
            auto& meta = _packMetaCache[PathKey(item.path())];
            if (meta.writeTime != stamp || meta.display.empty())
            {
                meta = PackMeta { stamp, {}, {} };
                ParseGettextFile(item.path(),
                                 [&](const std::string& k, const std::string& v)
                                 {
                                     if (k == "@language")
                                         meta.display = v;
                                     else if (k == "@font")
                                         meta.fontSpec = v;
                                 });
                if (meta.display.empty())
                    meta.display = stem;
            }
            const bool nonAscii = std::any_of(meta.display.begin(), meta.display.end(),
                                              [](char c) { return static_cast<unsigned char>(c) >= 0x80; });
            packs.push_back({ { stem, meta.display, nonAscii }, meta.fontSpec });
        }
    }

    std::sort(packs.begin(), packs.end(),
              [](const auto& a, const auto& b)
              {
                  const std::string la = AsciiLower(a.first.id);
                  const std::string lb = AsciiLower(b.first.id);
                  if (la != lb)
                      return la < lb;
                  return a.first.id < b.first.id;
              });

    _cachedPackFonts.clear();
    _cachedLanguages.assign(1, LangEntry { "", "English", false });
    _cachedLanguages.reserve(1 + packs.size());
    for (auto& [entry, font] : packs)
    {
        if (!font.empty())
            _cachedPackFonts.push_back(std::move(font));
        _cachedLanguages.push_back(std::move(entry));
    }
    return _cachedLanguages;
}

bool HasLanguagePacks() { return ListLanguages(false).size() > 1; }

bool Sync()
{
    const fs::path dir = LangDir();
    std::string desired;
    if (auto* cfg = Config::Instance(); cfg != nullptr && cfg->Language.has_value())
    {
        std::string_view s = TrimAscii(cfg->Language.value());
        if (s.size() >= 4 && AsciiEq(s.substr(s.size() - 4), ".txt"))
            s.remove_suffix(4);
        if (!s.empty() && !AsciiEq(s, "auto") && !AsciiEq(s, "english"))
        {
            if (s.find_first_of("/\\:") != std::string_view::npos || s.find("..") != std::string_view::npos)
                LOG_WARN("Ignoring invalid Language setting: {}", std::string(s));
            else
                desired.assign(s);
        }
    }

    const auto now = Clock::now();
    const bool changed = !_syncedOnce || desired != _loadedConfigLang || dir != _loadedDir;
    if (!changed)
    {
        if (desired.empty() ||
            (_lastMtimeCheck != Clock::time_point::min() && (now - _lastMtimeCheck) < mtimeCheckInterval))
            return false;
        _lastMtimeCheck = now;
    }

    std::string resolvedId = desired;
    fs::path filePath;
    if (!desired.empty())
    {
        if (!changed && _loadedFileExisted && !_loadedPath.empty())
        {
            resolvedId = _loadedLang;
            filePath = _loadedPath;
        }
        else
        {
            filePath = dir / fs::path(string_to_wstring(desired + ".txt"));
            std::error_code existEc;
            if (!fs::exists(filePath, existEc) || existEc)
            {
                for (const auto& entry : ListLanguages(changed))
                {
                    if (!entry.id.empty() && AsciiEq(entry.id, desired))
                    {
                        resolvedId = entry.id;
                        filePath = dir / fs::path(string_to_wstring(resolvedId + ".txt"));
                        break;
                    }
                }
            }
        }
    }

    std::error_code ec;
    const bool existed = !desired.empty() && fs::is_regular_file(filePath, ec) && !ec;
    const fs::file_time_type mtime = existed ? fs::last_write_time(filePath, ec) : fs::file_time_type {};
    const fs::file_time_type stamp = ec ? fs::file_time_type {} : mtime;
    if (!changed && existed == _loadedFileExisted && (!existed || stamp == _loadedWriteTime))
        return false;

    std::shared_ptr<Catalog> next;
    if (!desired.empty() && existed)
    {
        next = LoadCatalog(resolvedId, filePath);
        if (next->fileLoaded)
            LOG_INFO("Loaded language '{}' ({} entries, {} rejected)", resolvedId, next->entries, next->rejected);
        else
            LOG_WARN("Failed to read language file: {}", wstring_to_string(filePath.wstring()));
    }
    else if (!desired.empty())
    {
        LOG_WARN("Language file not found: {}", wstring_to_string(filePath.wstring()));
    }

    std::shared_ptr<const Catalog> oldCatalog;
    {
        std::unique_lock lock(_catalogMutex);
        oldCatalog = std::move(_catalog);
        _catalog = std::move(next);
        _fontCoverageKnown = false;
        _fontCoversCatalog = true;
        UpdateActiveFlagLocked();
    }
    _tlsCatalog.reset();

    _syncedOnce = true;
    _loadedDir = dir;
    _loadedConfigLang = desired;
    _loadedLang = resolvedId;
    _loadedPath = existed ? filePath : fs::path {};
    _loadedWriteTime = stamp;
    _loadedFileExisted = existed;
    _lastMtimeCheck = now;
    _langListDirty = true;
    return true;
}

const std::string& CurrentLanguage()
{
    static const std::string empty;
    std::shared_ptr<const Catalog> retired;
    std::shared_lock lock(_catalogMutex);
    if (!HasLangLocked())
    {
        retired = std::move(_tlsCatalog);
        return empty;
    }
    if (_tlsCatalog != _catalog)
    {
        retired = std::move(_tlsCatalog);
        _tlsCatalog = _catalog;
    }
    return _catalog->id;
}

bool IsActive() { return _activeAtomic.load(std::memory_order_relaxed); }

bool NeedsFallbackFont()
{
    {
        std::shared_lock lock(_catalogMutex);
        if (_catalog && (_catalog->hasNonAscii || _catalog->needsNonLatinFont || !_catalog->fontSpec.empty()))
            return true;
    }
    const auto& langs = ListLanguages(false);
    return !_cachedPackFonts.empty() ||
           std::any_of(langs.begin() + 1, langs.end(), [](const LangEntry& e) { return e.hasNonAscii; });
}

void UpdateFontCoverage(HasGlyphFn hasGlyph, void* userData)
{
    std::shared_ptr<const Catalog> catalog;
    {
        std::shared_lock lock(_catalogMutex);
        catalog = _catalog;
    }

    bool covered = true;
    if (catalog && catalog->fileLoaded && !catalog->requiredCodePoints.empty())
    {
        if (hasGlyph == nullptr)
        {
            covered = false;
        }
        else
        {
            auto isSymbol = [](uint32_t cp) { return cp >= 0x2000u && cp <= 0x2BFFu; };
            auto isNonLatin = [&](uint32_t cp) { return cp >= 0x0370u && !isSymbol(cp); };
            const bool anyNonLatin =
                std::any_of(catalog->requiredCodePoints.begin(), catalog->requiredCodePoints.end(), isNonLatin);
            const bool anyLetter =
                anyNonLatin || std::any_of(catalog->requiredCodePoints.begin(), catalog->requiredCodePoints.end(),
                                           [&](uint32_t cp) { return !isSymbol(cp); });
            size_t total = 0;
            size_t present = 0;
            for (uint32_t cp : catalog->requiredCodePoints)
            {
                if (anyNonLatin)
                {
                    if (!isNonLatin(cp))
                        continue;
                }
                else if (anyLetter && isSymbol(cp))
                {
                    continue;
                }
                ++total;
                if (hasGlyph(cp, userData))
                    ++present;
            }
            covered = (total == 0) || (present * 5 >= total * 4);
        }
    }

    std::unique_lock lock(_catalogMutex);
    if (_catalog == catalog)
    {
        _fontCoverageKnown = true;
        _fontCoversCatalog = covered;
        UpdateActiveFlagLocked();
    }
}

bool CanFontDisplayText(std::string_view text, HasGlyphFn hasGlyph, void* userData)
{
    if (text.empty())
        return true;

    const char* p = text.data();
    const char* const end = p + text.size();
    while (p < end)
    {
        if (static_cast<unsigned char>(*p) < 0x80u)
        {
            ++p;
            continue;
        }

        unsigned int cp = 0;
        const int len = ImTextCharFromUtf8(&cp, p, end);
        if (len <= 0 || cp == static_cast<unsigned int>(IM_UNICODE_CODEPOINT_INVALID) || cp > 0xFFFFu)
            return false;

        p += len;
        if (IsInvisibleCodePoint(cp))
            continue;

        if (hasGlyph == nullptr || !hasGlyph(static_cast<uint32_t>(cp), userData))
            return false;
    }

    return true;
}

bool IsSuspendedDueToFont()
{
    std::shared_lock lock(_catalogMutex);
    return SuspendedLocked();
}

std::vector<std::string> ResolveFallbackFontPaths()
{
    std::vector<std::string> result;
    std::unordered_set<std::string> seenPaths;
    std::unordered_set<std::string> seenNames;
    const fs::path langDir = LangDir();

    wchar_t winDir[MAX_PATH] {};
    const UINT winLen = GetWindowsDirectoryW(winDir, MAX_PATH);
    const fs::path sysFonts =
        (winLen > 0 && winLen < MAX_PATH) ? (fs::path(winDir) / L"Fonts") : fs::path(L"C:\\Windows\\Fonts");

    auto addFont = [&](const fs::path& p) -> bool
    {
        if (result.size() >= maxFallbacks)
            return true;

        std::error_code ec;
        if (!fs::is_regular_file(p, ec) || ec || fs::file_size(p, ec) <= 100u || ec)
            return false;

        const fs::path norm = p.lexically_normal();
        std::string utf8 = wstring_to_string(norm.wstring());
        if (utf8.empty())
            return false;

        if (!seenPaths.insert(PathKey(norm)).second)
            return true;

        seenNames.insert(AsciiLower(wstring_to_string(norm.filename().wstring())));
        result.push_back(std::move(utf8));
        return true;
    };

    auto addSpec = [&](std::string_view spec)
    {
        for (size_t pos = 0; pos < spec.size() && result.size() < maxFallbacks;)
        {
            const size_t sep = std::min(spec.size(), spec.find_first_of(",;", pos));
            std::string_view tok = TrimAscii(spec.substr(pos, sep - pos));
            pos = sep + 1;
            if (tok.size() >= 2 && tok.front() == '"' && tok.back() == '"')
                tok = TrimAscii(tok.substr(1, tok.size() - 2));
            if (tok.empty())
                continue;
            const fs::path p(string_to_wstring(std::string(tok)));
            if (p.is_absolute())
            {
                addFont(p);
            }
            else if (!addFont(langDir / p) && !addFont(langDir / L"fonts" / p) && !sysFonts.empty())
            {
                addFont(sysFonts / p);
            }
        }
    };

    // 1) @font from active pack, 2) @font from discovered packs.
    std::string activeFont;
    {
        std::shared_lock lock(_catalogMutex);
        if (_catalog)
            activeFont = _catalog->fontSpec;
    }
    if (!activeFont.empty())
        addSpec(activeFont);
    if (result.size() >= maxFallbacks)
        return result;

    (void) ListLanguages(false);
    for (const std::string& spec : _cachedPackFonts)
        addSpec(spec);
    if (result.size() >= maxFallbacks)
        return result;

    // 3) .ttf / .otf / .ttc in <LangDir>/fonts/ (NotoSansCJK* first, then sorted).
    std::error_code ec;
    if (const fs::path localDir = langDir / L"fonts"; fs::is_directory(localDir, ec) && !ec)
    {
        std::vector<std::pair<std::string, fs::path>> localFonts;
        for (const auto& item : fs::directory_iterator(localDir, fs::directory_options::skip_permission_denied, ec))
        {
            std::error_code eec;
            if (ec || !item.is_regular_file(eec) || eec)
                continue;
            const std::string ext = wstring_to_string(item.path().extension().wstring());
            if (AsciiEq(ext, ".ttf") || AsciiEq(ext, ".otf") || AsciiEq(ext, ".ttc"))
                localFonts.emplace_back(AsciiLower(wstring_to_string(item.path().filename().wstring())), item.path());
        }
        std::sort(localFonts.begin(), localFonts.end(),
                  [](const auto& a, const auto& b)
                  {
                      const bool aIsNoto = a.first.starts_with("notosanscjk");
                      const bool bIsNoto = b.first.starts_with("notosanscjk");
                      if (aIsNoto != bIsNoto)
                          return aIsNoto;
                      if (a.first != b.first)
                          return a.first < b.first;
                      return a.second < b.second;
                  });
        for (const auto& [_, p] : localFonts)
            addFont(p);
    }
    if (result.size() >= maxFallbacks)
        return result;

    // 4) Windows system fonts.
    if (!seenNames.contains("msyh.ttc") && !addFont(sysFonts / L"msyh.ttc") && !seenNames.contains("simhei.ttf"))
        addFont(sysFonts / L"simhei.ttf");
    if (!seenNames.contains("yugothr.ttc") && !addFont(sysFonts / L"YuGothR.ttc") && !seenNames.contains("meiryo.ttc"))
        addFont(sysFonts / L"meiryo.ttc");
    if (!seenNames.contains("malgun.ttf"))
        addFont(sysFonts / L"malgun.ttf");
    if (!seenNames.contains("segoeui.ttf"))
        addFont(sysFonts / L"segoeui.ttf");

    return result;
}

const char* TranslateDisplay(const char* text, const char* textEnd, const char** outEnd)
{
    const char* begin = nullptr;
    const char* end = nullptr;
    if (HookTranslateText(text, textEnd, true, &begin, &end))
    {
        if (outEnd != nullptr)
            *outEnd = end;
        return begin;
    }
    if (outEnd != nullptr)
        *outEnd = textEnd;
    return text;
}

const char* TranslateFormat(const char* fmt, bool* outSuppressResult)
{
    return HookTranslateFormat(fmt, outSuppressResult);
}

void InstallImGuiHooks() { ImGui::SetTextTranslateHooks(&_imguiHooks); }

void UninstallImGuiHooks()
{
    ImGui::SetTextTranslateHooks(nullptr);
    {
        std::unique_lock lock(_catalogMutex);
        _fontCoverageKnown = false;
        _fontCoversCatalog = true;
        UpdateActiveFlagLocked();
    }
    _tlsCatalog.reset();
    _syncedOnce = false;
    _loadedConfigLang.clear();
    _loadedLang.clear();
    _loadedPath.clear();
    _loadedFileExisted = false;
    _lastMtimeCheck = Clock::time_point::min();
}
} // namespace MenuLang
