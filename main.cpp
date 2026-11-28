#include <dlfcn.h>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <elf.h>
#include <link.h>
#include <unistd.h>
#include <sys/system_properties.h>
#include <android/log.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define LOG_TAG "XRScaleHook"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

typedef int32_t XrResult;
typedef uint64_t XrSpace;
typedef uint64_t XrInstance;
typedef int64_t XrTime;
typedef uint64_t XrFlags64;
typedef void (*PFN_xrVoidFunction)(void);

struct XrQuaternionf { float x, y, z, w; };
struct XrVector3f { float x, y, z; };
struct XrPosef { XrQuaternionf orientation; XrVector3f position; };
struct XrBaseOutStructure { int32_t type; XrBaseOutStructure* next; };

struct XrSpaceLocation {
    int32_t type;
    void* next;
    XrFlags64 locationFlags;
    XrPosef pose;
};

struct XrSpaceVelocity {
    int32_t type;
    void* next;
    XrFlags64 velocityFlags;
    XrVector3f linearVelocity;
    XrVector3f angularVelocity;
};

typedef XrResult (*PFN_xrLocateSpace)(XrSpace, XrSpace, XrTime, XrSpaceLocation*);
typedef XrResult (*PFN_xrGetInstanceProcAddr)(XrInstance, const char*, PFN_xrVoidFunction*);

static float GetPropFloat(const char* name, float fallback) {
    char prop[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, prop) > 0) {
        float val = std::strtof(prop, nullptr);
        if (val > 0.01f) return val;
    }
    return fallback;
}

static PFN_xrLocateSpace orig_xrLocateSpace = nullptr;
static bool unity_oxr_patched = false;
static bool logged_active = false;

static XrResult Hook_xrLocateSpace(XrSpace space, XrSpace baseSpace, XrTime time, XrSpaceLocation* location) {
    if (!logged_active) {
        logged_active = true;
        LOGI("ACTIVE: Hook_xrLocateSpace is running every frame!");
    }

    XrResult res = orig_xrLocateSpace(space, baseSpace, time, location);
    if (res >= 0 && location && space != baseSpace) {
        if (location->locationFlags & 0x2) {
            float scale = GetPropFloat("debug.xr.scale", 1.0f);
            location->pose.position.x *= scale;
            location->pose.position.y *= scale;
            location->pose.position.z *= scale;
        }

        float velScale = GetPropFloat("debug.xr.vel", 1.0f);
        if (velScale != 1.0f) {
            auto* nextStruct = (XrBaseOutStructure*)location->next;
            while (nextStruct) {
                if (nextStruct->type == 1000023000) {
                    auto* vel = (XrSpaceVelocity*)nextStruct;
                    if (vel->velocityFlags & 0x1) {
                        vel->linearVelocity.x *= velScale;
                        vel->linearVelocity.y *= velScale;
                        vel->linearVelocity.z *= velScale;
                    }
                    break;
                }
                nextStruct = nextStruct->next;
            }
        }
    }
    return res;
}
struct PtrSwap {
    void* old_fn;
    void* new_fn;
    int count;
};

static int ScanWritableUnityCallback(struct dl_phdr_info* info, size_t, void* data) {
    if (!info->dlpi_name) return 0;
    if (!std::strstr(info->dlpi_name, "UnityOpenXR")) return 0;

    auto* swap = (PtrSwap*)data;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_W)) {
            uintptr_t start = info->dlpi_addr + ph.p_vaddr;
            uintptr_t end = start + ph.p_memsz;
            start = (start + 7) & ~((uintptr_t)7);
            for (uintptr_t addr = start; addr + sizeof(void*) <= end; addr += sizeof(void*)) {
                void** slot = (void**)addr;
                if (*slot == swap->old_fn) {
                    *slot = swap->new_fn;
                    swap->count++;
                }
            }
        }
    }
    return 0;
}

static void TryPatchUnityOpenXR() {
    if (unity_oxr_patched) return;
    void* oxr = dlopen("libopenxr_loader.so", RTLD_NOLOAD);
    if (!oxr) return;

    void* real_locate = dlsym(oxr, "xrLocateSpace");
    if (!real_locate) {
        auto gipa = (PFN_xrGetInstanceProcAddr)dlsym(oxr, "xrGetInstanceProcAddr");
        if (gipa) {
            PFN_xrVoidFunction fn = nullptr;
            if (gipa(0, "xrLocateSpace", &fn) >= 0 && fn) {
                real_locate = (void*)fn;
            }
        }
    }
    if (!real_locate || real_locate == (void*)Hook_xrLocateSpace) return;

    orig_xrLocateSpace = (PFN_xrLocateSpace)real_locate;
    PtrSwap swap{ real_locate, (void*)Hook_xrLocateSpace, 0 };
    dl_iterate_phdr(ScanWritableUnityCallback, &swap);
    if (swap.count > 0) {
        unity_oxr_patched = true;
        LOGI("Swapped %d xrLocateSpace pointer(s) in UnityOpenXR writable data!", swap.count);
    }
}

__attribute__((constructor)) static void OnLibraryLoaded() {
    dlopen("libVkLayer_custom.so", RTLD_NOLOAD | RTLD_NODELETE);
    LOGI("Vulkan layer loaded and pinned!");
}

static PFN_vkGetInstanceProcAddr next_gipa = nullptr;
static PFN_vkGetDeviceProcAddr next_gdpa = nullptr;
static PFN_vkQueuePresentKHR next_QueuePresentKHR = nullptr;

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL Hook_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    if (!unity_oxr_patched) TryPatchUnityOpenXR();
    return next_QueuePresentKHR(queue, pPresentInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount, VkLayerProperties* pProperties) {
    if (pPropertyCount) *pPropertyCount = 1;
    if (pProperties) {
        std::memset(pProperties, 0, sizeof(VkLayerProperties));
        std::strncpy(pProperties->layerName, "VK_LAYER_CUSTOM_hook", VK_MAX_EXTENSION_NAME_SIZE);
        pProperties->specVersion = VK_MAKE_VERSION(1, 1, 0);
        pProperties->implementationVersion = 1;
        std::strncpy(pProperties->description, "Custom OpenXR Pose Scale Hook Layer", VK_MAX_DESCRIPTION_SIZE);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties) {
    if (pLayerName && std::strcmp(pLayerName, "VK_LAYER_CUSTOM_hook") == 0) {
        if (pPropertyCount) *pPropertyCount = 0;
        return VK_SUCCESS;
    }
    return VK_ERROR_LAYER_NOT_PRESENT;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_CUSTOM_hook_GetDeviceProcAddr(VkDevice dev, const char* pName) {
    if (!unity_oxr_patched) TryPatchUnityOpenXR();
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    if (std::strcmp(pName, "vkQueuePresentKHR") == 0 && next_gdpa) {
        next_QueuePresentKHR = (PFN_vkQueuePresentKHR)next_gdpa(dev, pName);
        if (next_QueuePresentKHR) return (PFN_vkVoidFunction)Hook_vkQueuePresentKHR;
    }
    return next_gdpa ? next_gdpa(dev, pName) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_CUSTOM_hook_GetInstanceProcAddr(VkInstance inst, const char* pName) {
    if (!unity_oxr_patched) TryPatchUnityOpenXR();
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetInstanceProcAddr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    if (std::strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0) return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    return next_gipa ? next_gipa(inst, pName) : nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance) {
    if (!unity_oxr_patched) TryPatchUnityOpenXR();
    auto* chain = (VkLayerInstanceCreateInfo*)pCreateInfo->pNext;
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO)) {
        chain = (VkLayerInstanceCreateInfo*)chain->pNext;
    }
    if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

    auto fpCreateInstance = (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!fpCreateInstance) return VK_ERROR_INITIALIZATION_FAILED;
    return fpCreateInstance(pCreateInfo, pAllocator, pInstance);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    if (!unity_oxr_patched) TryPatchUnityOpenXR();
    auto* chain = (VkLayerDeviceCreateInfo*)pCreateInfo->pNext;
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO)) {
        chain = (VkLayerDeviceCreateInfo*)chain->pNext;
    }
    if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    next_gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

    auto fpCreateDevice = (PFN_vkCreateDevice)next_gipa(VK_NULL_HANDLE, "vkCreateDevice");
    if (!fpCreateDevice) return VK_ERROR_INITIALIZATION_FAILED;
    return fpCreateDevice(physicalDevice, pCreateInfo, pAllocator, pDevice);
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    if (pVersionStruct->loaderLayerInterfaceVersion >= 2) {
        pVersionStruct->pfnGetInstanceProcAddr = VK_LAYER_CUSTOM_hook_GetInstanceProcAddr;
        pVersionStruct->pfnGetDeviceProcAddr = VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    }
    return VK_SUCCESS;
}

}
