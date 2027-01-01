// SPDX-License-Identifier: MIT
// Copyright (c) 2026 OptiScaler contributors

/*
 * OptiScaler plugin API
 *
 * Lets an ASI plugin loaded by OptiScaler (plugins folder, LoadAsiPlugins=true) add its own tabs to the
 * OptiScaler menu and keep its settings in OptiScaler.ini.
 *
 * The API is plain C and does not depend on the ImGui version used by OptiScaler, so a plugin built against
 * this header keeps working with newer OptiScaler builds. No OptiScaler library or ImGui is linked.
 *
 * Usage:
 *   Export OptiPluginInit from the plugin. OptiScaler calls it once, right after InitializeASI (if present).
 *   Custom upscaler and FG dlls (custom/<name>/<kind>) can export it too, it's called when OptiScaler loads them,
 *   which can be long after the game started.
 *   An ASI plugin can be an upscaler or FG itself, see RegisterProvider. What it needs from the game's Vulkan device
 *   goes into <plugin>.vulkan_requirements.ini next to it, which is read without loading the plugin.
 *   Keep the api pointer, it stays valid for the lifetime of the process.
 *
 * Compatibility rules:
 *   - Fields are only ever appended to OptiPluginApi, never removed or reordered.
 *   - api->size is sizeof(OptiPluginApi) of the running OptiScaler. Before using a field added after
 *     version 1, check it with OPTI_API_HAS(api, Field).
 *
 * Strings are UTF-8 and copied by OptiScaler when it has to keep them.
 *
 * Threading:
 *   - Widget functions only work inside a tab draw callback, which runs on the render thread while the menu
 *     is open. Outside of it they do nothing and return false.
 *   - Draw callbacks have to be quick and must not call into D3D/Vulkan or present.
 *   - Registration, settings and logging functions can be called from any thread.
 *
 * Settings:
 *   Stored in OptiScaler.ini, in the [Plugin.<name>] section. <name> is the plugin file name without the
 *   extension and without a "-loadlate" suffix, or the folder name for a custom dll. A missing key or the value "auto"
 * returns the default. Set* only changes the value in memory, SaveSettings (or Save INI in the menu) writes the file.
 */

#ifndef OPTISCALER_PLUGIN_H
#define OPTISCALER_PLUGIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define OPTI_PLUGIN_API_VERSION 4

    // Handle of the calling plugin, given to OptiPluginInit
    typedef struct OptiPlugin OptiPlugin;

    // Called every frame while the tab is selected and the menu is open
    typedef void (*OptiDrawTabFn)(void* userData);

    typedef enum OptiLogLevel
    {
        OptiLog_Debug = 0,
        OptiLog_Info = 1,
        OptiLog_Warn = 2,
        OptiLog_Error = 3,
    } OptiLogLevel;

    // Kinds of custom providers, the same as the folders in custom/<name>/<kind>
    typedef enum OptiProviderKind
    {
        OptiProvider_Ffx = 0,     // DX12 FFX API upscaler, also on DX11 and Vulkan through DX12 interop
        OptiProvider_FfxVk = 1,   // Vulkan FFX API upscaler, takes FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_V2
        OptiProvider_FfxFg = 2,   // DX12 FFX API frame generation and its frame generation swapchain
        OptiProvider_FfxFgVk = 3, // Vulkan FFX API frame generation and its swapchain, the V2 backend type
        OptiProvider_Dlss = 4,    // NGX runtime that runs DLSS (NVSDK_NGX_D3D12_* and NVSDK_NGX_VULKAN_*)
        OptiProvider_Dlssg = 5,   // nvngx_dlssg replacement (NVSDK_NGX_D3D12_* and NVSDK_NGX_VULKAN_*)
        OptiProvider_Dlssd =
            6, // nvngx_dlssd replacement, ray reconstruction (NVSDK_NGX_D3D12_* and NVSDK_NGX_VULKAN_*)
        OptiProvider_FgInput = 7, // frame generation input: depth, motion vectors and camera, see "FG input" below
    } OptiProviderKind;

    // Returns the function a dll of that kind exports under exportName (ffxCreateContext,
    // NVSDK_NGX_D3D12_Init_Ext, ...) or NULL when the provider doesn't have it
    typedef void* (*OptiGetProcFn)(void* userData, const char* exportName);

    typedef struct OptiPluginApi
    {
        uint32_t size;    // sizeof(OptiPluginApi) of the running OptiScaler
        uint32_t version; // OPTI_PLUGIN_API_VERSION of the running OptiScaler

        // Registration -------------------------------------------------------------------------------------

        // Adds a tab under the PLUGINS group of the menu sidebar. A plugin can register several tabs.
        // description is shown as the sidebar tooltip and can be NULL.
        bool (*RegisterTab)(OptiPlugin* plugin, const char* name, const char* description, OptiDrawTabFn draw,
                            void* userData);

        // Layout, only inside a draw callback ---------------------------------------------------------------

        // Starts a new card with a title, the previous one is closed. Cards are closed after the callback.
        void (*Section)(const char* title);
        void (*Separator)(void);
        // Places the next widget on the same line as the previous one
        void (*SameLine)(void);
        void (*Spacing)(void);
        // Widgets after Disabled(true) can't be interacted with, until Disabled(false) or the end of the callback
        void (*Disabled)(bool disabled);
        // Shows a tooltip when the previous widget is hovered
        void (*ItemTooltip)(const char* text);
        // True on the frame the previous widget stopped being edited, a slider was released for example.
        // Lets a plugin apply a value once instead of on every frame of a drag.
        bool (*ItemDeactivatedAfterEdit)(void);

        // Text, only inside a draw callback -----------------------------------------------------------------

        void (*Text)(const char* text);
        void (*TextDisabled)(const char* text);
        // r, g, b, a in 0.0 - 1.0. Colors too close to the menu background (light and modern themes for example)
        // are darkened or lightened until they are readable, the hue is kept
        void (*TextColored)(float r, float g, float b, float a, const char* text);

        // Widgets, only inside a draw callback --------------------------------------------------------------
        // Labels have to be unique inside a tab. Text after "##" is not shown, "Scale##2" is drawn as "Scale".
        // format is printf-like for the value shown on the slider, NULL for the default.

        bool (*Button)(const char* label);                // true when clicked
        bool (*Checkbox)(const char* label, bool* value); // true when changed
        bool (*SliderFloat)(const char* label, float* value, float min, float max, const char* format);
        bool (*SliderInt)(const char* label, int32_t* value, int32_t min, int32_t max, const char* format);
        // items is an array of itemCount strings, current is the selected index.
        // itemDisabled is NULL or an array of itemCount bools, true greys out the item. The selected item is
        // shown even when it's disabled.
        bool (*Combo)(const char* label, int32_t* current, const char* const* items, int32_t itemCount,
                      const bool* itemDisabled);
        // buffer is a zero terminated UTF-8 string that is edited in place
        bool (*InputText)(const char* label, char* buffer, size_t bufferSize);
        // rgba is float[4] in 0.0 - 1.0
        bool (*ColorEdit)(const char* label, float* rgba, bool withAlpha);

        // Menu state ----------------------------------------------------------------------------------------

        bool (*IsMenuOpen)(void);

        // Settings in [Plugin.<name>] of OptiScaler.ini ---------------------------------------------------

        bool (*GetBool)(OptiPlugin* plugin, const char* key, bool defaultValue);
        int32_t (*GetInt)(OptiPlugin* plugin, const char* key, int32_t defaultValue);
        float (*GetFloat)(OptiPlugin* plugin, const char* key, float defaultValue);
        // Copies the value to buffer (always zero terminated, truncated if needed).
        // Returns false and copies defaultValue when the key is missing.
        bool (*GetString)(OptiPlugin* plugin, const char* key, char* buffer, size_t bufferSize,
                          const char* defaultValue);

        void (*SetBool)(OptiPlugin* plugin, const char* key, bool value);
        void (*SetInt)(OptiPlugin* plugin, const char* key, int32_t value);
        void (*SetFloat)(OptiPlugin* plugin, const char* key, float value);
        void (*SetString)(OptiPlugin* plugin, const char* key, const char* value);
        // Removes the key, Get* returns the default afterwards
        void (*ResetValue)(OptiPlugin* plugin, const char* key);

        // Writes OptiScaler.ini to the disk
        bool (*SaveSettings)(OptiPlugin* plugin);

        // Misc ------------------------------------------------------------------------------------------------

        // Writes to the OptiScaler log, prefixed with the plugin name
        void (*Log)(OptiPlugin* plugin, OptiLogLevel level, const char* message);

        // Upscaler (version 2) ----------------------------------------------------------------------------------

        // Recreates all active upscalers with their current settings, applied on the next frame with an upscaler.
        // Returns false while the OptiScaler menu isn't initialized, it applies the request.
        // Can be called from any thread. Check with OPTI_API_HAS(api, ReInitUpscalers).
        bool (*ReInitUpscalers)(OptiPlugin* plugin);

        // Providers (version 3) ----------------------------------------------------------------------------------

        // Adds name to the upscaler or FG lists like a custom/<name>/<kind> folder, OptiScaler gets its functions
        // from getProc instead of a dll. A name can be registered once per kind and replaces a folder with the
        // same name. getProc and userData have to stay valid for the lifetime of the process.
        // Register from OptiPluginInit, so an upscaler or FG selected in OptiScaler.ini is found when the game
        // starts. Check with OPTI_API_HAS(api, RegisterProvider).
        bool (*RegisterProvider)(OptiPlugin* plugin, const char* name, OptiProviderKind kind, OptiGetProcFn getProc,
                                 void* userData);

        // Vulkan requirements (version 4) ------------------------------------------------------------------------

        // Whether the device has everything of a set in the plugin's vulkan_requirements.ini. False when the file, the
        // set or the device isn't known. device is the VkDevice of a Vulkan game, or vkd3d-proton's from
        // ID3D12DXVKInteropDevice. Can be called from any thread. Check with OPTI_API_HAS(api, IsVulkanSetEnabled).
        bool (*IsVulkanSetEnabled)(OptiPlugin* plugin, void* device, const char* set);

    } OptiPluginApi;

// True when the running OptiScaler has the given field of OptiPluginApi
#define OPTI_API_HAS(api, field)                                                                                       \
    ((api) != NULL && (api)->size >= offsetof(OptiPluginApi, field) + sizeof((api)->field) && (api)->field != NULL)

    // Exported by the plugin. Return false to not use the API (nothing registered is kept).
    typedef bool (*PFN_OptiPluginInit)(const OptiPluginApi* api, OptiPlugin* plugin);

#define OPTI_PLUGIN_INIT_NAME "OptiPluginInit"

    // FG input (OptiProvider_FgInput) ----------------------------------------------------------------------------
    //
    // For games without an upscaler or frame generation of their own: the plugin finds the frame's depth and motion
    // vectors itself and every FG output runs on them. Register with RegisterProvider(plugin, name,
    // OptiProvider_FgInput, getProc, userData), select with [FrameGen] FGInput=Plugin and CustomFGInput=<name> (empty
    // or auto: the first one registered). FG always runs on D3D12, a D3D11 game's frames go through OptiScaler's
    // D3D11 with D3D12 swapchain.
    //
    // OptiScaler gets the functions below from getProc. Attach, Frame and Detach are required, the others optional.
    // Each struct starts with its size, fields are only ever appended. Every call is on the thread that presents
    // (Available: the thread creating the swapchain), never under the loader lock and never while OptiScaler holds its
    // FG mutex. Don't present, resize or release the swapchain from them.

#define OPTI_FGINPUT_AVAILABLE "OptiFgInput_Available"
#define OPTI_FGINPUT_ATTACH "OptiFgInput_Attach"
#define OPTI_FGINPUT_FRAME_END "OptiFgInput_FrameEnd"
#define OPTI_FGINPUT_FRAME "OptiFgInput_Frame"
#define OPTI_FGINPUT_PRESENTED "OptiFgInput_Presented"
#define OPTI_FGINPUT_RESIZE "OptiFgInput_Resize"
#define OPTI_FGINPUT_DETACH "OptiFgInput_Detach"
#define OPTI_FGINPUT_OPTIONS "OptiFgInput_Options"

    typedef enum OptiFgApi
    {
        OptiFgApi_Dx12 = 0,
        OptiFgApi_Dx11 = 1, // FG runs on OptiScaler's D3D12 device, the game's frames are copied to it
    } OptiFgApi;

    // The input's upscaler, see "Upscaling" below
    typedef struct OptiUpscale OptiUpscale;
    typedef struct OptiUpscaleInfo OptiUpscaleInfo;
    typedef uint32_t (*PFN_OptiFgUpscale)(void* context, const OptiUpscale* upscale, OptiUpscaleInfo* info);
    typedef void (*PFN_OptiFgUpscaleRelease)(void* context);
    typedef float (*PFN_OptiFgUpscaleRatio)(void* context, uint32_t quality);

    typedef struct OptiFgAttach
    {
        uint32_t size;      // sizeof(OptiFgAttach) of the running OptiScaler
        uint32_t api;       // OptiFgApi, what the game renders with
        void* d3d12Device;  // ID3D12Device*, the device FG runs on
        void* d3d12Queue;   // ID3D12CommandQueue*, the queue FG reads its inputs on
        void* d3d11Device;  // ID3D11Device*, D3D11 games only
        void* d3d11Context; // ID3D11DeviceContext*, its immediate context, D3D11 games only
        void* swapChain;    // IDXGISwapChain*, the one the game presents with
        void* window;       // HWND
        uint32_t width;     // back buffer
        uint32_t height;
        uint32_t format; // DXGI_FORMAT of the back buffer
        uint32_t output; // the FG output: 1 FSR FG, 2 DLSSG, 3 XeFG, 4 Reprojection, 5 Flip Meter, for logs
        // Upscaling, only there when size covers them
        void* upscaleContext;                    // the first argument of upscale and upscaleRelease
        PFN_OptiFgUpscale upscale;               // NULL: no upscaling for this swapchain
        PFN_OptiFgUpscaleRelease upscaleRelease; // NULL with upscale
        PFN_OptiFgUpscaleRatio upscaleRatio;     // NULL with upscale
        uint32_t features;                       // OptiFgFeature_*
    } OptiFgAttach;

    enum
    {
        OptiFgFeature_GameUpscales = 1u << 0,   // OptiFgPresent_GameUpscales is reported
        OptiFgFeature_OutputAtWindow = 1u << 1, // OptiFgOption_OutputAtWindow is honoured for D3D11 games
        OptiFgFeature_WithoutFg = 1u << 2,      // the input attaches with FGOutput none too (OptiFgPresent_WithoutFg)
        OptiFgFeature_Options = 1u << 3,        // OptiFgInput_Options is asked
    };

    enum
    {
        OptiFgPresent_Generating = 1u << 0,   // the previous present had generated frames
        OptiFgPresent_MenuOpen = 1u << 1,     // OptiScaler's menu is drawn into backBuffer
        OptiFgPresent_GameUpscales = 1u << 2, // the game's own upscaler input ran within the last second
        OptiFgPresent_WithoutFg = 1u << 3,    // FGOutput is none: frames are presented, none are generated
    };

    typedef struct OptiFgPresent
    {
        uint32_t size;
        uint32_t flags;            // OptiFgPresent_*
        uint64_t presentId;        // counts the game's presents
        void* d3d12Queue;          // ID3D12CommandQueue* for this present's work
        void* backBuffer;          // ID3D12Resource*, the image this present shows, NULL in FrameEnd
        uint32_t backBufferState;  // D3D12_RESOURCE_STATES it's in, leave it in that state
        uint32_t framesPerPresent; // frames shown per real frame right now, 1 without FG
        double frameTimeMs;        // since the previous present
    } OptiFgPresent;

    typedef struct OptiFgTexture
    {
        void* resource; // ID3D12Resource* on d3d12Device, NULL for none
        uint32_t state; // D3D12_RESOURCE_STATES it's in when d3d12Queue gets to OptiScaler's work
        uint32_t width;
        uint32_t height;
    } OptiFgTexture;

    enum
    {
        OptiFgFrame_Generate = 1u << 0,      // generate frames for this present, without it FG is held off
        OptiFgFrame_Reset = 1u << 1,         // temporal history starts again
        OptiFgFrame_InvertedDepth = 1u << 2, // 1 is near
        OptiFgFrame_JitteredMV = 1u << 3,    // the motion vectors include the jitter
        OptiFgFrame_CameraMotion = 1u << 4,  // clipToPrevClip and prevClipToClip are set
        OptiFgFrame_Projection = 1u << 5,    // viewToClip and clipToView are set
    };

    typedef struct OptiFgFrame
    {
        uint32_t size;                    // set by OptiScaler, the rest is zero when Frame is called
        uint32_t flags;                   // OptiFgFrame_*
        OptiFgTexture depth;              // one depth value per pixel
        OptiFgTexture motion;             // two channels, current to previous
        float motionScaleX, motionScaleY; // pixels at the motion texture's size = stored value * scale
        float jitterX, jitterY;           // pixels, 0 when the frame isn't jittered
        float cameraNear, cameraFar;      // positive, near < far
        float cameraVerticalFov;          // radians
        float cameraAspect;
        // Row major for row vectors (p' = p * M). Clip space: x right, y up, z the value the depth texture stores, w
        float clipToPrevClip[16];
        float prevClipToClip[16];
        float viewToClip[16];
        float clipToView[16];
    } OptiFgFrame;

    enum
    {
        OptiFgDetach_SwapchainReleased = 0,
        OptiFgDetach_OutputGone = 1,
        OptiFgDetach_Shutdown = 2,
    };

    // Before OptiScaler makes its FG swapchain. False: a plain swapchain, why (UTF-8) is logged and shown in the menu
    typedef bool (*PFN_OptiFgInput_Available)(void* userData, uint32_t api, char* why, size_t whySize);
    // At the FG swapchain's first present. False: the input stays off for this swapchain
    typedef bool (*PFN_OptiFgInput_Attach)(void* userData, const OptiFgAttach* attach);
    // D3D11 games, at the start of the game's present, before OptiScaler copies the back buffer to D3D12. Work recorded
    // on the immediate context here runs before that copy.
    typedef void (*PFN_OptiFgInput_FrameEnd)(void* userData, const OptiFgPresent* present);
    // Every present, before FG dispatches it. Submit your own work to present->d3d12Queue before returning. True: frame
    // holds this present's inputs, without OptiFgFrame_Generate (or without textures) FG is held off. False: nothing
    // for this present, FG stays as it is. OptiScaler copies depth and motion on its own command list, which runs on
    // the same queue after your work, so they only have to stay unchanged until your next Frame call.
    typedef bool (*PFN_OptiFgInput_Frame)(void* userData, const OptiFgPresent* present, OptiFgFrame* frame);
    // After the present, with its result (an HRESULT)
    typedef void (*PFN_OptiFgInput_Presented)(void* userData, const OptiFgPresent* present, int32_t result);
    // done false: the buffers are about to change, let go of anything of the swapchain's. done true: they changed,
    // result is the resize's HRESULT.
    typedef void (*PFN_OptiFgInput_Resize)(void* userData, uint32_t width, uint32_t height, uint32_t format, bool done,
                                           int32_t result);
    // OptiFgDetach_*. Nothing of the swapchain or its devices may be used after it.
    typedef void (*PFN_OptiFgInput_Detach)(void* userData, uint32_t reason);

    enum
    {
        OptiFgOption_KeepFp16 = 1u << 0, // a D3D11 game's FP16 (scRGB) frames are presented as FP16, not HDR10
        // A D3D11 game set below its window's size: the FG swapchain keeps the window's size and the frame is
        // stretched over it, the plugin may write its own upscale over that in Frame
        OptiFgOption_OutputAtWindow = 1u << 1,
    };
    // Optional: OptiFgOption_* bits, asked when a swapchain is made or resized
    typedef uint32_t (*PFN_OptiFgInput_Options)(void* userData);

    // Upscaling (OptiFgAttach::upscale) ----------------------------------------------------------------------------
    //
    // The FG input can be the upscaler input too: OptiScaler runs the D3D12 upscaler picked in its menu or ini
    // (Dx12Upscaler) on the plugin's own colour, depth and motion vectors, for games without an upscaler. The plugin
    // decides the render size, OptiScaler what upscales it; the menu changes the upscaler as for a game's own input.
    // upscaleRatio gives the ratio the menu asks for (its upscale ratio override and quality ratios), for a plugin that
    // has no quality setting of its own to follow.
    // upscale records the work on the plugin's command list, which the plugin executes on d3d12Queue. Call it between
    // Attach and Detach, from one thread at a time, on the thread that presents or the game's render thread; it never
    // calls the plugin. All textures are on OptiFgAttach::d3d12Device.

    enum
    {
        OptiUpscale_Reset = 1u << 0,         // history starts again
        OptiUpscale_InvertedDepth = 1u << 1, // 1 is near
        OptiUpscale_JitteredMV = 1u << 2,    // the motion vectors include the jitter
        OptiUpscale_Hdr = 1u << 3,           // colour holds linear, scene-referred values
        OptiUpscale_AutoExposure = 1u << 4,  // no exposure texture, the upscaler measures it
    };

    typedef enum OptiUpscaleQuality
    {
        OptiUpscaleQuality_Native = 0, // render size is the output size (DLAA)
        OptiUpscaleQuality_UltraQuality = 1,
        OptiUpscaleQuality_Quality = 2,
        OptiUpscaleQuality_Balanced = 3,
        OptiUpscaleQuality_Performance = 4,
        OptiUpscaleQuality_UltraPerformance = 5,
    } OptiUpscaleQuality;

    // Each texture's state is the one it's in on commandList, it's left in it
    struct OptiUpscale
    {
        uint32_t size;          // sizeof(OptiUpscale) of the plugin
        uint32_t flags;         // OptiUpscale_*
        void* commandList;      // ID3D12GraphicsCommandList*, open, recorded on and left open
        OptiFgTexture color;    // the picture in its top left renderWidth x renderHeight
        OptiFgTexture depth;    // render size or larger, the same top left part
        OptiFgTexture motion;   // two channels, current to previous, the depth's size
        OptiFgTexture exposure; // 1x1, resource NULL with OptiUpscale_AutoExposure
        OptiFgTexture output;   // output size, allows unordered access
        uint32_t renderWidth, renderHeight;
        uint32_t quality;                 // OptiUpscaleQuality the render size was picked for
        float motionScaleX, motionScaleY; // pixels at render size = stored value * scale
        float jitterX, jitterY;           // pixels at render size
        float preExposure;                // 1 when unknown
        float cameraNear, cameraFar;      // positive, near < far
        float cameraVerticalFov;          // radians
        float frameTimeMs;
    };

    enum
    {
        OptiUpscaleResult_Evaluated = 0, // the output holds the frame once commandList ran
        OptiUpscaleResult_Skipped = 1,   // not this frame (the upscaler is being made or changed), output untouched
        OptiUpscaleResult_Failed = 2,    // these inputs can't be upscaled, output untouched
    };

    struct OptiUpscaleInfo
    {
        uint32_t size;     // sizeof(OptiUpscaleInfo) of the plugin
        char upscaler[64]; // the upscaler that ran or would run, "XeSS 2.1.0" for example
        char why[128];     // for Skipped and Failed
    };

    // OptiUpscaleResult_*. info can be NULL.
    // uint32_t upscale(void* context, const OptiUpscale* upscale, OptiUpscaleInfo* info)
    // Frees the upscaler, the next upscale makes a new one. Only once the GPU finished every list it was recorded on.
    // void upscaleRelease(void* context)
    // Output size / render size, per axis, for an OptiUpscaleQuality: the menu's upscale ratio override when it's on,
    // else its ratio for that quality (the quality's usual one unless overridden). 1 for Native unless overridden, 0
    // for an unknown quality. Reads settings only, any thread, also before the first upscale.
    // float upscaleRatio(void* context, uint32_t quality)

#ifdef __cplusplus
}
#endif

#endif // OPTISCALER_PLUGIN_H
