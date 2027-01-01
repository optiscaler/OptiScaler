<!-- SPDX-License-Identifier: MIT -->
# OptiScaler plugin SDK

Dlls loaded by OptiScaler can add their own tabs to the OptiScaler menu and keep their settings in `OptiScaler.ini`. Two kinds of dlls get the API:

- **ASI plugins** in the `plugins` folder, loaded when `LoadAsiPlugins=true`.
- **Custom upscaler and FG dlls** in `custom/<name>/<kind>` (`ffx`, `ffx_vk`, `ffx_fg`, `ffx_fg_vk`, `dlss`, `dlssg`, `dlssd` or `fg_input`).

Both use the API the same way. Below, "plugin" means either kind.

- The API is a plain C function table defined in [`optiscaler_plugin.h`](optiscaler_plugin.h). This header is all you need: you don't link against OptiScaler or ImGui.
- Plugins don't have to be rebuilt for newer OptiScaler versions. Fields are only ever appended to `OptiPluginApi`, so before you use a field added after version 1, check it with `OPTI_API_HAS(api, Field)`.

## Getting started

1. Export `OptiPluginInit` from your dll:

   ```cpp
   extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin)
   {
       api->RegisterTab(plugin, "My Plugin", "Tooltip in the sidebar", DrawTab, nullptr);
       return true;
   }
   ```

   OptiScaler calls it once per dll:
   - ASI plugins: right after `InitializeASI`, when the game starts (or after `LateAsiPluginsDelay` for `-loadlate` plugins).
   - Custom upscaler and FG dlls: when OptiScaler loads the dll, the first time that upscaler or FG is used. This can be well after the game started.

   Tabs registered here show up once it returns `true`. Return `false` to opt out; the tabs you registered are then dropped and `RegisterTab` fails from then on.
2. Install the dll:
   - ASI plugin: put the `.asi` file in the `plugins` folder and set `LoadAsiPlugins=true` in `OptiScaler.ini`.
   - Custom upscaler, FG or ray reconstruction: put the dll in `custom/<name>/<kind>` and select `<name>` as the upscaler, FG or ray reconstruction upscaler in the menu.
3. Your tabs appear under **PLUGINS** in the menu sidebar.

## Drawing

Inside a draw callback you can use `Section`, `Text`, `Checkbox`, `SliderFloat`/`SliderInt`, `Combo`, `InputText`, `ColorEdit`, `Button`, `SameLine`, `Disabled`, `ItemTooltip` and `ItemDeactivatedAfterEdit`.

- `Section` starts a card like the ones in OptiScaler's own tabs.
- `Combo` takes an optional array of bools that greys out items. `ItemDeactivatedAfterEdit` is true on the frame a slider is released, for values that should apply once instead of on every frame of a drag.
- Cards, disabled blocks and IDs are closed by OptiScaler after the callback, so a plugin can't leave ImGui in a broken state.
- Widget functions do nothing when called outside a draw callback or from another thread.
- Draw callbacks run on the render thread while the menu is open. Keep them fast, don't call D3D/Vulkan from them, and protect any data you share with your own threads.
- If a callback crashes, OptiScaler disables that tab and logs it, instead of crashing the game.

## Settings

Settings are stored in the `[Plugin.<name>]` section of `OptiScaler.ini`, where `<name>` is:

- for an ASI plugin, the file name without the extension and without a `-loadlate` suffix;
- for a custom upscaler or FG dll, the `<name>` folder in `custom`, not the dll's file name.

- `Get*` returns the default when the key is missing or set to `auto`.
- `Set*` only changes the value in memory. `SaveSettings`, or **Save INI** in the menu, writes the file.
- `ResetValue` removes the key.

## Providers

An ASI plugin can be an upscaler or FG itself, without a dll in `custom`. Register it from `OptiPluginInit`:

```cpp
static void* GetProc(void* userData, const char* exportName)
{
    if (strcmp(exportName, "ffxCreateContext") == 0)
        return (void*) MyCreateContext;
    // ffxDestroyContext, ffxConfigure, ffxQuery, ffxDispatch ...
    return nullptr;
}

if (OPTI_API_HAS(api, RegisterProvider))
    api->RegisterProvider(plugin, "My Upscaler", OptiProvider_Ffx, GetProc, nullptr);
```

- `GetProc` returns the functions a dll of that kind would export, under the same names. OptiScaler calls them exactly like the dll's.
- The name shows up in the upscaler or FG lists like a `custom/<name>` folder and can be put in `OptiScaler.ini` (`Dx12Upscaler=My Upscaler`). A registered name replaces a folder with the same name.
- `OptiProvider_Ffx` and `OptiProvider_Dlss` also run in DX11 games through DX12, `OptiProvider_Ffx` in Vulkan games too.
- `OptiProvider_FfxFg` and `OptiProvider_FfxFgVk` are picked as the FSR FG Provider. They create the frame generation swapchain context as well, so the plugin runs its own swapchain.
- `OptiProvider_Dlssd` runs the game's ray reconstruction, it's picked as the RR upscaler (`RRUpscaler=<name>`).
- `OptiProvider_FgInput` is an FG input, see [FG input](#fg-input).
- Vulkan FFX providers take the FFX SDK 2.x backend type, `FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_V2`.
- Extensions and features they need from the game's Vulkan device go into a [file next to the plugin](#asi-plugins).

## Vulkan features for providers

The game creates its Vulkan device long before a custom dll is loaded. What the dll needs from that device goes into a file next to it, `custom/<name>/<kind>/vulkan_requirements.ini`. The dll is never loaded to find out. This works for every kind that runs on Vulkan natively: `ffx_vk`, `ffx_fg_vk`, and `dlss`, `dlssg` and `dlssd` when the dll has the Vulkan NGX exports. NativeScaler reads the same files.

D3D12 dlls that use vkd3d-proton's Vulkan device on Linux can have the file too, see [below](#d3d12-dlls-on-vkd3d-proton). ASI plugins have [their own](#asi-plugins).

```ini
[Base]
ApiVersion=1.3
DeviceExtensions=VK_EXT_descriptor_buffer
Features=VkPhysicalDeviceSynchronization2Features::synchronization2
Features=VkPhysicalDeviceDescriptorBufferFeaturesEXT::descriptorBuffer

[FP8 model]
DeviceExtensions=VK_KHR_cooperative_matrix, VK_EXT_shader_float8
Features=VkPhysicalDeviceCooperativeMatrixFeaturesKHR::cooperativeMatrix, VkPhysicalDeviceShaderFloat8FeaturesEXT::shaderFloat8
```

- Each section is a set, and the device gets all of a set or nothing of it. `[Base]` is what the dll can't run without: when it isn't there, neither are the others, and OptiScaler doesn't use the dll on that device. The names of the other sections are up to you.
- Keys: `ApiVersion`, `InstanceExtensions`, `DeviceExtensions` and `Features`. Lists are separated by commas, and a key can be there several times. Something unknown or misspelled turns its set off.
- The log says which sets are on, and what is missing for the others.
- List every extension you use functions of, also those that are part of a newer Vulkan version by now, and the extensions they depend on.
- Features have the names from the Vulkan headers. Old names of a struct and `VkPhysicalDeviceVulkan12Features` and its siblings work too. A few features are only in those: `drawIndirectCount`, `samplerMirrorClampToEdge`, `samplerFilterMinmax`, `descriptorIndexing`, `shaderOutputLayer`, `shaderOutputViewportIndex` and `pushDescriptor` may be enabled as their extension instead, and `subgroupBroadcastDynamicId` only works in some games.
- Sets of the selected dlls go before others that exclude them. If the driver refuses the device, it is created with only the selected ones, then with none.
- Without the file, a dll gets what OptiScaler enables for its own upscalers.
- Vulkan can't tell what a device was created with. A dll that exports `OptiPluginInit` can ask with `IsVulkanSetEnabled` which of its sets are on, to choose between models for example.
- There is no way to ask for more queues.

### ASI plugins

A plugin that registers providers has one file for all of them next to it, named after the plugin: `plugins/MyPlugin.vulkan_requirements.ini` for `MyPlugin.asi`, and also for `MyPlugin-loadlate.asi`.

- It's read without loading the plugin, so it also works when the plugin is loaded after the game created its device. It needs `LoadAsiPlugins=true` and the `.asi` to be there.
- `[Base]` is what every provider of the plugin needs. When it's off in a Vulkan game, OptiScaler doesn't use any of them. Put what only one of them needs in another set, and ask for it with `IsVulkanSetEnabled`.
- The sets go to the devices of Vulkan games and to vkd3d-proton's, OptiScaler can't know which kinds the plugin will register.

### D3D12 dlls on vkd3d-proton

Under Wine a D3D12 dll can get the Vulkan device behind the game's `ID3D12Device` with `ID3D12DXVKInteropDevice`. vkd3d-proton only enables what it needs itself, the rest comes from the same `vulkan_requirements.ini`. This works for `ffx`, `ffx_fg`, and `dlss`, `dlssg` and `dlssd` when the dll has the D3D12 NGX exports, and for ASI plugins.

- `GetDeviceExtensions` and `GetDeviceFeatures` report what was added, so the dll checks there what it can use.
- OptiScaler uses the dll even when `[Base]` is off, it may have another way to run on D3D12.
- `InstanceExtensions` and `ApiVersion` can't change vkd3d-proton's instance. A set that needs more than it has is off.
- A dll with D3D12 and Vulkan exports has one file for both.
- The file does nothing with other D3D12 drivers, like on Windows.

## FG input

For games without an upscaler or frame generation of their own. The plugin finds the depth and motion vectors itself, and the FG output picked in OptiScaler runs on them. Register it as an `OptiProvider_FgInput`, then set `FGInput=plugin` and, with more than one registered, `CustomFGInput=<name>`.

`GetProc` returns these functions, the contract of each is in [`optiscaler_plugin.h`](optiscaler_plugin.h):

| Function | When | |
| --- | --- | --- |
| `OptiFgInput_Available` | Before the FG swapchain is made. Return `false` to leave the game with a plain one | optional |
| `OptiFgInput_Attach` | First present of the FG swapchain, with the device, queue and swapchain | required |
| `OptiFgInput_FrameEnd` | DX11 games, start of each present, before the back buffer is copied to DX12 | optional |
| `OptiFgInput_Frame` | Each present, before FG runs. Fill in the depth, motion vectors and camera values | required |
| `OptiFgInput_Presented` | After each present, with its result | optional |
| `OptiFgInput_Resize` | Before and after the swapchain's buffers change | optional |
| `OptiFgInput_Detach` | The swapchain goes, let go of everything that belongs to it | required |
| `OptiFgInput_Options` | When the swapchain is made or resized, returns `OptiFgOption_*` | optional |

- FG always runs on DX12. DX11 games go through OptiScaler's DX11 with DX12 swapchain, the plugin's textures have to be on the DX12 device it gets in `OptiFgInput_Attach`. Vulkan games aren't supported.
- OptiScaler copies the textures, they only have to stay unchanged until the next `OptiFgInput_Frame`.
- If one of the functions crashes, OptiScaler turns the input off and logs it, instead of crashing the game.

### Upscaling

The plugin can also have its frames upscaled. `OptiFgAttach` has the functions for it:

- `upscale` runs the DX12 upscaler picked in OptiScaler on the plugin's color, depth and motion vectors. It records on the plugin's command list, the upscaler can be changed in the menu as usual.
- `upscaleRatio` returns the ratio the menu asks for at a quality, with the ratio overrides applied.
- `upscaleRelease` frees the upscaler, once the GPU is done with it.

Check that `size` covers a field before using it, and `features` for what the running OptiScaler supports.

- With `FGOutput=nofg` the plugin still gets its calls, so it can upscale without frame generation. The frames are then presented by XeFG's swapchain, which needs `libxess_fg.dll`.
- `OptiFgPresent_GameUpscales` is set while the game's own upscaler runs through OptiScaler, leave the upscaling to it then.
- With `OptiFgOption_OutputAtWindow`, a DX11 game that is resized below its window keeps an FG swapchain of the window's size. OptiScaler stretches the frame over it, the plugin can write its upscaled one over that in `OptiFgInput_Frame`.

## Sample

[`sample/`](sample) contains a plugin that uses every function of the API. It registers two upscaler providers, "Sample FSR" and "Sample DLSS", whose functions always fail, to show the registration without a real upscaler.

To build it:

1. Install Visual Studio 2022 or newer with the **Desktop development with C++** workload. The free Community edition is enough.
2. Open `sample/SamplePlugin.vcxproj` in Visual Studio (File → Open → Project/Solution).
3. Select the `Release` configuration and the `x64` platform in the toolbar.
4. Build → Build Solution.

The plugin is written to `sample/bin/Release/SamplePlugin.asi`, with its `SamplePlugin.vulkan_requirements.ini`. Copy both to the `plugins` folder next to OptiScaler and set `LoadAsiPlugins=true` in `OptiScaler.ini`.

## License

The SDK files that carry an `SPDX-License-Identifier: MIT` tag are licensed under the [MIT License](LICENSE), so plugins can use them under any license. OptiScaler itself is licensed under the GNU GPL v3.
