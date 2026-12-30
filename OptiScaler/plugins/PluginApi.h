#pragma once

#include "SysUtils.h"

#include "../../plugin_sdk/optiscaler_plugin.h"

#include <imgui/imgui.h>

#include <optional>

// OptiScaler side of plugin_sdk/optiscaler_plugin.h
class PluginApi
{
  public:
    struct TabInfo
    {
        std::string name;
        std::string description;
    };

    // Name of an ASI plugin: the file name without the extension and the late loading suffix
    static std::string AsiName(const std::filesystem::path& path);

    // Calls OptiPluginInit of a loaded ASI plugin, once per module
    static void InitPlugin(HMODULE module, PFN_OptiPluginInit init, const std::filesystem::path& path);

    // Same for the dll of a custom provider, name is its [Plugin.<name>] section
    static void InitPlugin(HMODULE module, PFN_OptiPluginInit init, const std::string& name, OptiProviderKind kind);

    // True once after a plugin asked for an upscaler re-init
    static bool TakeReInitRequest();

    static std::vector<TabInfo> GetTabs();

    // Draws a registered tab inside of the menu, colorMap adjusts colors for the HDR menu
    static void DrawTab(size_t index, float menuScale, ImVec4 (*colorMap)(const ImVec4&));

  private:
    static void Init(HMODULE module, PFN_OptiPluginInit init, const std::string& name,
                     std::optional<OptiProviderKind> kind);
};
