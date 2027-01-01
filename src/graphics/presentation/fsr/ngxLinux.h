#pragma once

// The part of the NVIDIA NGX interface that DlssBridge uses, for Linux builds. The names and meanings are those of
// the NGX SDK, but the functions come at run time from the driver's own library (libnvidia-ngx.so.1), so a Linux
// build needs neither the SDK nor an import library. The model (libnvidia-ngx-dlss.so.<version>) is the player's own
// file and is never shipped: NGX looks for it in KYTY_DLSS_DIR, else in the folder "dlss" next to the emulator.
//
// The parameter object's vtable order and the entry points follow KytyPS5's Linux DLSS (GPL-2.0-or-later,
// src/graphics/host_gpu/renderer/upscaler/dlss.{h,cpp}).

#include "graphics/host_gpu/vulkanCommon.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#define NVSDK_CONV

enum NVSDK_NGX_Result : uint32_t {
	NVSDK_NGX_Result_Success                         = 0x1,
	NVSDK_NGX_Result_Fail                            = 0xBAD00000,
	NVSDK_NGX_Result_FAIL_FeatureNotSupported        = 0xBAD00001,
	NVSDK_NGX_Result_FAIL_PlatformError              = 0xBAD00002,
	NVSDK_NGX_Result_FAIL_FeatureNotFound            = 0xBAD00004,
	NVSDK_NGX_Result_FAIL_UnableToInitializeFeature  = 0xBAD0000B,
	NVSDK_NGX_Result_FAIL_OutOfDate                  = 0xBAD0000C,
	NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath = 0xBAD0000F,
	NVSDK_NGX_Result_FAIL_Denied                     = 0xBAD00011,
};
enum NVSDK_NGX_PerfQuality_Value : int {
	NVSDK_NGX_PerfQuality_Value_MaxPerf,
	NVSDK_NGX_PerfQuality_Value_Balanced,
	NVSDK_NGX_PerfQuality_Value_MaxQuality,
	NVSDK_NGX_PerfQuality_Value_UltraPerformance,
	NVSDK_NGX_PerfQuality_Value_UltraQuality,
	NVSDK_NGX_PerfQuality_Value_DLAA,
};
enum NVSDK_NGX_Feature : int { NVSDK_NGX_Feature_SuperSampling = 1 };
enum NVSDK_NGX_EngineType : int { NVSDK_NGX_ENGINE_TYPE_CUSTOM = 0 };
enum NVSDK_NGX_Logging_Level : int { NVSDK_NGX_LOGGING_LEVEL_OFF, NVSDK_NGX_LOGGING_LEVEL_ON, NVSDK_NGX_LOGGING_LEVEL_VERBOSE };
enum : int {
	NVSDK_NGX_DLSS_Feature_Flags_IsHDR         = 1 << 0,
	NVSDK_NGX_DLSS_Feature_Flags_MVLowRes      = 1 << 1,
	NVSDK_NGX_DLSS_Feature_Flags_DepthInverted = 1 << 3,
	NVSDK_NGX_DLSS_Feature_Flags_AutoExposure  = 1 << 6,
};
constexpr int NVSDK_NGX_Version_API = 0x15;

constexpr const char* NVSDK_NGX_Parameter_SuperSampling_Available             = "SuperSampling.Available";
constexpr const char* NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver    = "SuperSampling.NeedsUpdatedDriver";
constexpr const char* NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor = "SuperSampling.MinDriverVersionMajor";
constexpr const char* NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor = "SuperSampling.MinDriverVersionMinor";
constexpr const char* NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult     = "SuperSampling.FeatureInitResult";

struct NVSDK_NGX_Handle;
struct ID3D11Resource;
struct ID3D12Resource;

// The driver's parameter object; the declaration order is its vtable.
class NVSDK_NGX_Parameter {
public:
	virtual void             Set(const char* name, unsigned long long value)        = 0;
	virtual void             Set(const char* name, float value)                     = 0;
	virtual void             Set(const char* name, double value)                    = 0;
	virtual void             Set(const char* name, unsigned int value)              = 0;
	virtual void             Set(const char* name, int value)                       = 0;
	virtual void             Set(const char* name, ID3D11Resource* value)           = 0;
	virtual void             Set(const char* name, ID3D12Resource* value)           = 0;
	virtual void             Set(const char* name, void* value)                     = 0;
	virtual NVSDK_NGX_Result Get(const char* name, unsigned long long* value) const = 0;
	virtual NVSDK_NGX_Result Get(const char* name, float* value) const              = 0;
	virtual NVSDK_NGX_Result Get(const char* name, double* value) const             = 0;
	virtual NVSDK_NGX_Result Get(const char* name, unsigned int* value) const       = 0;
	virtual NVSDK_NGX_Result Get(const char* name, int* value) const                = 0;
	virtual NVSDK_NGX_Result Get(const char* name, ID3D11Resource** value) const    = 0;
	virtual NVSDK_NGX_Result Get(const char* name, ID3D12Resource** value) const    = 0;
	virtual NVSDK_NGX_Result Get(const char* name, void** value) const              = 0;
	virtual void             Reset()                                                = 0;

protected:
	~NVSDK_NGX_Parameter() = default;
};

using NVSDK_NGX_AppLogCallback = void(NVSDK_CONV*)(const char* message, NVSDK_NGX_Logging_Level level,
                                                   NVSDK_NGX_Feature feature);
struct NVSDK_NGX_PathListInfo {
	const wchar_t* const* Path   = nullptr;
	unsigned int          Length = 0;
};
struct NVSDK_NGX_LoggingInfo {
	NVSDK_NGX_AppLogCallback LoggingCallback          = nullptr;
	NVSDK_NGX_Logging_Level  MinimumLoggingLevel      = NVSDK_NGX_LOGGING_LEVEL_OFF;
	bool                     DisableOtherLoggingSinks = false;
};
struct NVSDK_NGX_FeatureCommonInfo {
	NVSDK_NGX_PathListInfo PathListInfo;
	void*                  InternalData = nullptr;
	NVSDK_NGX_LoggingInfo  LoggingInfo;
};
static_assert(sizeof(NVSDK_NGX_FeatureCommonInfo) == 40);

struct NVSDK_NGX_ImageViewInfo_VK {
	VkImageView             ImageView;
	VkImage                 Image;
	VkImageSubresourceRange SubresourceRange;
	VkFormat                Format;
	unsigned int            Width;
	unsigned int            Height;
};
struct NVSDK_NGX_Resource_VK {
	NVSDK_NGX_ImageViewInfo_VK Resource;
	int                        Type; // 0 is an image view
	bool                       ReadWrite;
};
static_assert(sizeof(NVSDK_NGX_Resource_VK) == 56);

inline NVSDK_NGX_Resource_VK NVSDK_NGX_Create_ImageView_Resource_VK(VkImageView view, VkImage image,
                                                                    VkImageSubresourceRange range, VkFormat format,
                                                                    unsigned int width, unsigned int height,
                                                                    bool read_write) {
	return {{view, image, range, format, width, height}, 0, read_write};
}

struct NVSDK_NGX_Dimensions {
	unsigned int Width;
	unsigned int Height;
};
struct NVSDK_NGX_Feature_Create_Params {
	unsigned int                InWidth;
	unsigned int                InHeight;
	unsigned int                InTargetWidth;
	unsigned int                InTargetHeight;
	NVSDK_NGX_PerfQuality_Value InPerfQualityValue;
};
struct NVSDK_NGX_DLSS_Create_Params {
	NVSDK_NGX_Feature_Create_Params Feature;
	int                             InFeatureCreateFlags;
	bool                            InEnableOutputSubrects;
};
struct NVSDK_NGX_VK_Feature_Eval_Params {
	NVSDK_NGX_Resource_VK* pInColor;
	NVSDK_NGX_Resource_VK* pInOutput;
};
struct NVSDK_NGX_VK_DLSS_Eval_Params {
	NVSDK_NGX_VK_Feature_Eval_Params Feature;
	NVSDK_NGX_Resource_VK*           pInDepth;
	NVSDK_NGX_Resource_VK*           pInMotionVectors;
	float                            InJitterOffsetX;
	float                            InJitterOffsetY;
	NVSDK_NGX_Dimensions             InRenderSubrectDimensions;
	int                              InReset;
	float                            InMVScaleX;
	float                            InMVScaleY;
	float                            InPreExposure;
	float                            InFrameTimeDeltaInMsec;
};

namespace Libs::Graphics::NgxLinux {

// The driver's entry points; `ready` only when all of them were found.
struct Api {
	NVSDK_NGX_Result (*required_extensions)(uint32_t*, const char***, uint32_t*, const char***) = nullptr;
	NVSDK_NGX_Result (*init)(const char*, int, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
	                         PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int,
	                         const NVSDK_NGX_FeatureCommonInfo*)                                = nullptr;
	NVSDK_NGX_Result (*shutdown)(VkDevice, int*)                                                = nullptr;
	NVSDK_NGX_Result (*capabilities)(NVSDK_NGX_Parameter**)                                     = nullptr;
	NVSDK_NGX_Result (*allocate)(NVSDK_NGX_Parameter**)                                         = nullptr;
	NVSDK_NGX_Result (*destroy)(NVSDK_NGX_Parameter*)                                           = nullptr;
	NVSDK_NGX_Result (*create)(VkDevice, VkCommandBuffer, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**) = nullptr;
	NVSDK_NGX_Result (*release)(NVSDK_NGX_Handle*)                                              = nullptr;
	NVSDK_NGX_Result (*evaluate)(VkCommandBuffer, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*, void*) = nullptr;
	bool ready = false;
};

inline const Api& Driver() {
	static const Api api = [] {
		Api   a;
		void* lib = ::dlopen("libnvidia-ngx.so.1", RTLD_NOW | RTLD_LOCAL);
		if (lib == nullptr) {
			std::printf("NHL27DLSS linux no driver library: %s\n", ::dlerror());
			std::fflush(stdout);
			return a;
		}
		const auto bind = [lib](auto& function, const char* name) {
			function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(::dlsym(lib, name));
			if (function == nullptr) {
				std::printf("NHL27DLSS linux the driver library has no %s\n", name);
				std::fflush(stdout);
			}
			return function != nullptr;
		};
		a.ready = bind(a.required_extensions, "NVSDK_NGX_VULKAN_RequiredExtensions") &&
		          bind(a.init, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext") &&
		          bind(a.shutdown, "NVSDK_NGX_VULKAN_Shutdown1") &&
		          bind(a.capabilities, "NVSDK_NGX_VULKAN_GetCapabilityParameters") &&
		          bind(a.allocate, "NVSDK_NGX_VULKAN_AllocateParameters") &&
		          bind(a.destroy, "NVSDK_NGX_VULKAN_DestroyParameters") &&
		          bind(a.create, "NVSDK_NGX_VULKAN_CreateFeature1") &&
		          bind(a.release, "NVSDK_NGX_VULKAN_ReleaseFeature") &&
		          bind(a.evaluate, "NVSDK_NGX_VULKAN_EvaluateFeature");
		return a;
	}();
	return api;
}

// The folder of the player's model file: KYTY_DLSS_DIR, else "dlss" next to the emulator.
inline std::filesystem::path ModelDirectory() {
	if (const char* dir = std::getenv("KYTY_DLSS_DIR"); dir != nullptr && dir[0] != '\0') {
		return dir;
	}
	std::error_code error;
	const auto      exe = std::filesystem::read_symlink("/proc/self/exe", error);
	return error ? std::filesystem::path("dlss") : exe.parent_path() / "dlss";
}

// The driver names its extensions; the caller wants VkExtensionProperties that stay valid.
inline NVSDK_NGX_Result Extensions(bool device, uint32_t* count, VkExtensionProperties** out) {
	*count = 0;
	*out   = nullptr;
	if (!Driver().ready) {
		return NVSDK_NGX_Result_FAIL_FeatureNotFound;
	}
	static std::array<std::vector<VkExtensionProperties>, 2> lists;
	std::array<uint32_t, 2>                                  counts {};
	std::array<const char**, 2>                              names {};
	if (const auto result = Driver().required_extensions(&counts[0], &names[0], &counts[1], &names[1]);
	    result != NVSDK_NGX_Result_Success) {
		return result;
	}
	auto& list = lists[device ? 1 : 0];
	list.clear();
	for (uint32_t i = 0; i < counts[device ? 1 : 0]; ++i) {
		VkExtensionProperties p {};
		std::snprintf(p.extensionName, sizeof(p.extensionName), "%s", names[device ? 1 : 0][i]);
		list.push_back(p);
	}
	*count = static_cast<uint32_t>(list.size());
	*out   = list.data();
	return NVSDK_NGX_Result_Success;
}

} // namespace Libs::Graphics::NgxLinux

inline NVSDK_NGX_Result NVSDK_NGX_VULKAN_Init_with_ProjectID(const char* project, NVSDK_NGX_EngineType engine,
                                                             const char* engine_version, const wchar_t* data_path,
                                                             VkInstance instance, VkPhysicalDevice physical,
                                                             VkDevice device, PFN_vkGetInstanceProcAddr gipa,
                                                             PFN_vkGetDeviceProcAddr            gdpa,
                                                             const NVSDK_NGX_FeatureCommonInfo* info) {
	const auto& api = Libs::Graphics::NgxLinux::Driver();
	return api.ready ? api.init(project, engine, engine_version, data_path, instance, physical, device, gipa, gdpa,
	                            NVSDK_NGX_Version_API, info)
	                 : NVSDK_NGX_Result_FAIL_FeatureNotFound;
}
// The calls below run only after a successful Init, so the entry points exist.
inline NVSDK_NGX_Result NVSDK_NGX_VULKAN_GetCapabilityParameters(NVSDK_NGX_Parameter** out) {
	return Libs::Graphics::NgxLinux::Driver().capabilities(out);
}
inline NVSDK_NGX_Result NVSDK_NGX_VULKAN_AllocateParameters(NVSDK_NGX_Parameter** out) {
	return Libs::Graphics::NgxLinux::Driver().allocate(out);
}
inline NVSDK_NGX_Result NVSDK_NGX_VULKAN_DestroyParameters(NVSDK_NGX_Parameter* parameters) {
	return Libs::Graphics::NgxLinux::Driver().destroy(parameters);
}
inline NVSDK_NGX_Result NVSDK_NGX_VULKAN_ReleaseFeature(NVSDK_NGX_Handle* feature) {
	return Libs::Graphics::NgxLinux::Driver().release(feature);
}
inline NVSDK_NGX_Result NVSDK_NGX_VULKAN_Shutdown1(VkDevice device) {
	int in_use = 0;
	return Libs::Graphics::NgxLinux::Driver().shutdown(device, &in_use);
}

inline NVSDK_NGX_Result NGX_VULKAN_CREATE_DLSS_EXT1(VkDevice device, VkCommandBuffer command, unsigned int creation_mask,
                                                    unsigned int visibility_mask, NVSDK_NGX_Handle** out,
                                                    NVSDK_NGX_Parameter*                parameters,
                                                    const NVSDK_NGX_DLSS_Create_Params* create) {
	parameters->Set("CreationNodeMask", creation_mask);
	parameters->Set("VisibilityNodeMask", visibility_mask);
	parameters->Set("Width", create->Feature.InWidth);
	parameters->Set("Height", create->Feature.InHeight);
	parameters->Set("OutWidth", create->Feature.InTargetWidth);
	parameters->Set("OutHeight", create->Feature.InTargetHeight);
	parameters->Set("PerfQualityValue", static_cast<int>(create->Feature.InPerfQualityValue));
	parameters->Set("DLSS.Feature.Create.Flags", create->InFeatureCreateFlags);
	parameters->Set("DLSS.Enable.Output.Subrects", create->InEnableOutputSubrects ? 1 : 0);
	return Libs::Graphics::NgxLinux::Driver().create(device, command, NVSDK_NGX_Feature_SuperSampling, parameters, out);
}

inline NVSDK_NGX_Result NGX_VULKAN_EVALUATE_DLSS_EXT(VkCommandBuffer command, NVSDK_NGX_Handle* feature,
                                                     NVSDK_NGX_Parameter*           parameters,
                                                     NVSDK_NGX_VK_DLSS_Eval_Params* eval) {
	parameters->Set("Color", static_cast<void*>(eval->Feature.pInColor));
	parameters->Set("Output", static_cast<void*>(eval->Feature.pInOutput));
	parameters->Set("Depth", static_cast<void*>(eval->pInDepth));
	parameters->Set("MotionVectors", static_cast<void*>(eval->pInMotionVectors));
	parameters->Set("Jitter.Offset.X", eval->InJitterOffsetX);
	parameters->Set("Jitter.Offset.Y", eval->InJitterOffsetY);
	parameters->Set("Reset", eval->InReset);
	parameters->Set("MV.Scale.X", eval->InMVScaleX == 0.0f ? 1.0f : eval->InMVScaleX);
	parameters->Set("MV.Scale.Y", eval->InMVScaleY == 0.0f ? 1.0f : eval->InMVScaleY);
	parameters->Set("DLSS.Render.Subrect.Dimensions.Width", eval->InRenderSubrectDimensions.Width);
	parameters->Set("DLSS.Render.Subrect.Dimensions.Height", eval->InRenderSubrectDimensions.Height);
	parameters->Set("DLSS.Pre.Exposure", eval->InPreExposure == 0.0f ? 1.0f : eval->InPreExposure);
	parameters->Set("FrameTimeDeltaInMsec", eval->InFrameTimeDeltaInMsec);
	return Libs::Graphics::NgxLinux::Driver().evaluate(command, feature, parameters, nullptr);
}
