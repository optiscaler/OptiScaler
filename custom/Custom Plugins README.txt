OptiScaler Plugin SDK

DLLs loaded by OptiScaler can add their own tabs to the OptiScaler menu and keep their settings in `OptiScaler.ini`. Two kinds of DLLs get the API:

* ASI plugins in the `plugins` folder, loaded when `LoadAsiPlugins=true`.
* Custom Upscaler and FG/RR DLLs in `custom/<name>/<kind>` (ffx, ffx_vk, ffx_fg, ffx_fg_vk, dlss, dlssg or dlssd).

Each plugin has its own installation steps, below are only the general ones.

More info on Github - https://github.com/optiscaler/OptiScaler/tree/master/plugin_sdk

---

Custom Upscaler DLLs

Put extra Upscaler DLLs in the "custom" subfolder inside the OptiScaler folder, one folder per upscaler. 
The folder name is the name shown in the OptiScaler menu:

`custom\<name>\ffx\<.dll>`      Upscaler using FFX API (e.g. another amd_fidelityfx_upscaler_dx12.dll)
`custom\<name>\ffx_vk\<.dll>`   Upscaler using FFX VK API
`custom\<name>\dlss\<.dll>`     Upscaler using DLSS API

e.g. XMX-SR
`\custom\xmxsr\ffx\amd_fidelityfx_upscaler_dx12.dll` where the DLL is the XMX upscaler
Select `xmxsr` under Upscalers, and FFX Upscaler subsection will have the different presets

Some DLLs come with a "vulkan_requirements.ini", for Vulkan games and for DX12 games on Linux. It belongs next to the DLL, this goes for FG and RR DLLs too.
The one of an ASI plugin is named after it and belongs next to it, e.g. `plugins\MyPlugin.vulkan_requirements.ini` for `MyPlugin.asi`.

---

Custom Frame Generation DLLs

For loading custom FG DLLs

`custom\<name>\dlssg\<.dll>`       FG using Nvngx DLSSG API
`custom\<name>\ffx_fg\<.dll>`      FG using FFX FG API
`custom\<name>\ffx_fg_vk\<.dll>`   FG using FFX FG VK API

Will be shown in the Opti menu as an Nvngx Replacement (FG Nvngx)

e.g. dlssg-to-xefg
`\custom\dlssg-to-xefg\dlssg\dlssg_to_xefg_intel_is_better.dll`
DLSSG via Nvngx (FG Input) -> dlssg-to-xefg (FG Nvngx)
or on RDNA4, DLSSG via Streamline (FG Input) -> Flip Meter (FG Output) -> dlssg-to-xefg (FG Nvngx)

---

Custom Ray Reconstruction/Denoiser DLLs

For loading custom RR DLLs

`\custom\<name>\dlssd\<.dll>`   RR using Nvngx DLSSD API

Will be shown in the Opti menu under DLSSD section

e.g. XMX-RR
`\custom\xmxrr\dlssd\nvngx_dlssd.dll` where the DLL is the XMX core
Select `xmxrr` under Upscalers/DLSSD

