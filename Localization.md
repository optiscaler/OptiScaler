# Localization

OptiScaler's in-game overlay supports external `.txt` translation packs and live fallback fonts with no game restart required.

## Philosophy

OptiScaler ships in **English only** — no translation packs and no CJK/Unicode fonts are bundled in the repository or official releases. Users and community translators can drop `.txt` language packs (and optional fonts) into the `lang` folder at any time. When no packs are present, the **Language** selector is hidden and localization adds zero runtime overhead.

## Folder Layout

Place language files in `<OptiDllPath>\lang\` (`.\OptiScaler\lang\` when using the `OptiScaler` subfolder, or `.\lang\` beside the OptiScaler DLL), with optional fallback fonts in `<OptiDllPath>\lang\fonts\`:

```text
<OptiDllPath>\
├── OptiScaler.ini
└── lang\
    ├── zh-CN.txt
    └── fonts\
        └── NotoSansCJK-Regular.ttc   (optional; recommended on Linux / Steam Deck)
```

When at least one pack is found, a **Language** dropdown appears in the **Menu** tab. You can also set the language directly in `OptiScaler.ini` (file stem without `.txt`):

```ini
[Menu]
Language=auto
```

`auto`, `English`, or an empty value uses English. `English.txt` and `README.txt` (case-insensitive) inside `lang\` are ignored by the selector.

## Language File Format

Packs are **UTF-8** `.txt` files (with or without BOM) using gettext-style `msgid` / `msgstr` pairs:

- `#` comments and blank lines are ignored.
- Consecutive `"..."` lines continue the preceding `msgid` or `msgstr`.
- C escapes are supported: `\n`, `\t`, `\"`, `\\`.
- Optional metadata entries:
  - `msgid "@language"` — display name in the **Language** dropdown (defaults to the file stem).
  - `msgid "@font"` — optional fallback font filename or comma/semicolon-separated list (checked as an absolute path, in `lang\`, `lang\fonts\`, or `%WINDIR%\Fonts\`).

Example (`lang\zh-CN.txt`):

```po
# Simplified Chinese language pack
msgid "@language"
msgstr "简体中文"

msgid "@font"
msgstr "NotoSansCJK-Regular.ttc"

msgid "Upscaling"
msgstr "超分辨率"

msgid "Scale: %.2f"
msgstr "缩放: %.2f"
```

### Creating Packs, Context (`##`), Safety & Hot Reload

- **Extracting English strings**: Translators can extract English UI strings directly from `OptiScaler/menu/menu_common.cpp` and `ImGui::InsertNotification` messages across the codebase.
- **Context disambiguation (`##`)**: ImGui labels may carry a hidden ID suffix like `"Scale##menu"`. Use `msgid "Scale##menu"` to translate only that widget, or `msgid "Scale"` to translate every occurrence (`"Label##ctx"` takes priority). Internal ImGui widget IDs are never altered.
- **Version compatibility**: Removed or renamed keys are silently ignored; newly added or empty (`msgstr ""`) entries fall back to English.
- **`printf` format safety**: For formatted strings (`%s`, `%d`, `%.2f`, etc.), `msgstr` must have the exact same specifiers in the exact same order, and stray or space-flagged `%` patterns are rejected. Invalid entries automatically fall back to English instead of crashing.
- **Live hot reload**: Saving changes to the active `lang\<name>.txt` reloads in-game within ~1 second. The FPS performance overlay always stays in English.

## Fonts & Live Switching

OptiScaler keeps its default font for Latin text and numbers and dynamically merges fallback fonts using Dear ImGui 1.92 + FreeType `MergeMode` across **both Classic and Modern themes** — switching languages applies immediately with no restart.

Fallback font lookup order:

1. `@font` from the active pack (and discovered packs so non-Latin dropdown names render even while English is selected; `,`/`;`-separated): absolute path → `lang\<font>` → `lang\fonts\<font>` → `%WINDIR%\Fonts\<font>`.
2. `.ttf`, `.otf`, or `.ttc` files in `lang\fonts\` (`NotoSansCJK*` preferred first, then sorted).
3. Windows system fonts in `%WINDIR%\Fonts\`: `msyh.ttc`, `simhei.ttf`, `YuGothR.ttc`, `meiryo.ttc`, `malgun.ttf`, `segoeui.ttf`.

- **Linux / Steam Deck (Proton & Wine)**: Wine/Proton prefixes usually lack Windows CJK system fonts. Drop an open-source `.ttf`/`.otf`/`.ttc` (e.g. Noto Sans CJK) into `lang\fonts\`.
- **Missing-font safeguard**: OptiScaler checks the active font's actual glyph coverage against the loaded language pack. If the active font (including any custom `TTFFontPath` and merged fallback fonts) lacks glyphs for the pack's script, OptiScaler stays in readable English and shows a notice in the **Menu** tab instead of rendering empty boxes (`□□□`).

## Plugin Authors (Plugin API v4)

Third-party ASI plugins and custom providers using [`plugin_sdk/optiscaler_plugin.h`](plugin_sdk/optiscaler_plugin.h) draw their tabs with OptiScaler's dictionary suspended (avoiding partial translation) while automatically inheriting OptiScaler's live merged fallback font.

In **Plugin API v4** (`OPTI_PLUGIN_API_VERSION 4`), plugins can follow the active UI language via `GetLanguage`:

```c
const char* lang = OPTI_API_HAS(api, GetLanguage) ? api->GetLanguage() : "";
```

`GetLanguage()` returns the active language pack stem (e.g. `"zh-CN"`) or `""` for English (including when OptiScaler falls back to English because the active font lacks glyphs for the selected pack). Call it inside the tab draw callback, or copy the returned UTF-8 string if kept across frames.

## Developer Notes

Standard Dear ImGui widgets (`Text`, `Button`, `Checkbox`, `Combo`, `Slider*`, `Input*`, `SeparatorText`, `ColorEdit*`, `ImGuiToast`, etc.) translate automatically while preserving original English widget IDs. Any custom UI code that draws text directly via `ImDrawList::AddText` (bypassing `ImGui::RenderText`) should pass display text through `MenuLang::TranslateDisplay` (or `ImGui::TranslateTextHook` inside `include/imgui/`).
