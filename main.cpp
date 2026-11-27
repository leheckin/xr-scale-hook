#include <dlfcn.h>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/system_properties.h>
#include <android/log.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define LOG_TAG "XRScaleHook"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// Minimal OpenXR structs (no external OpenXR headers required)
typedef int32_t XrResult;
typedef uint64_t XrSpace;
typedef int64_t XrTime;
typedef uint64_t XrFlags64;

struct XrQuaternionf { float x, y, z, w; };
struct XrVector3f { float x, y, z; };
struct XrPosef { XrQuaternionf orientation; XrVector3f position; };

struct XrBaseOutStructure {
    int32_t type;
    XrBaseOutStructure* next;
};

struct XrSpaceLocation {
    int32_t type;
    void* next;
    XrFlags64 locationFlags;
    XrPosef pose;
};

struct XrSpaceVelocity {
    int32_t type; // XR_TYPE_SPACE_VELOCITY = 1000023000
    void* next;
    XrFlags64 velocityFlags; // 0x1 = LINEAR_VALID, 0x2 = ANGULAR_VALID
    XrVector3f linearVelocity;
    XrVector3f angularVelocity;
};

typedef XrResult (*PFN_xrLocateSpace)(XrSpace, XrSpace, XrTime, XrSpaceLocation*);

static float GetPropFloat(const char* name, float fallback) {
    char prop[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, prop) > 0) {
        float val = std::strtof(prop, nullptr);
        if (val > 0.01f) return val;
    }
    return fallback;
}

// --- Minimal ARM64 Inline Hook for xrLocateSpace ---
static uint8_t orig_bytes[16];
static void* target_addr = nullptr;
static PFN_xrLocateSpace orig_xrLocateSpace = nullptr;
static bool is_hooked = false;

static void PatchMemory(void* addr, const void* data, size_t size) {
    uintptr_t page_size = sysconf(_SC_PAGESIZE);
    uintptr_t page_start = (uintptr_t)addr & ~(page_size - 1);
    mprotect((void*)page_start, page_size * 2, PROT_READ | PROT_WRITE | PROT_EXEC);
    std::memcpy(addr, data, size);
    __builtin___clear_cache((char*)addr, (char*)addr + size);
}

static void WriteAbsJump(void* dst, void* target) {
    uint32_t code[4];
    code[0] = 0x58000050; // ldr x16, #8
    code[1] = 0xD61F0200; // br x16
    std::memcpy(&code[2], &target, sizeof(void*));
    PatchMemory(dst, code, sizeof(code));
}

static XrResult Hook_xrLocateSpace(XrSpace space, XrSpace baseSpace, XrTime time, XrSpaceLocation* location) {
    PatchMemory(target_addr, orig_bytes, sizeof(orig_bytes));
    XrResult res = orig_xrLocateSpace(space, baseSpace, time, location);
    WriteAbsJump(target_addr, (void*)Hook_xrLocateSpace);

    if (res >= 0 && location && space != baseSpace) {
        // 1. Scale position (debug.xr.scale)
        if (location->locationFlags & 0x4) {
            float scale = GetPropFloat("debug.xr.scale", 1.0f);
            location->pose.position.x *= scale;
            location->pose.position.y *= scale;
            location->pose.position.z *= scale;
        }

        // 2. Scale linear velocity if requested in next chain (debug.xr.vel)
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

static void TryInstallHook() {
    if (is_hooked) return;
    void* oxr = dlopen("libopenxr_loader.so", RTLD_NOLOAD);
    if (!oxr) return;

    target_addr = dlsym(oxr, "xrLocateSpace");
    if (target_addr) {
        orig_xrLocateSpace = (PFN_xrLocateSpace)target_addr;
        std::memcpy(orig_bytes, target_addr, sizeof(orig_bytes));
        WriteAbsJump(target_addr, (void*)Hook_xrLocateSpace);
        is_hooked = true;
        LOGI("Successfully hooked xrLocateSpace at %p!", target_addr);
    }
}

__attribute__((constructor))
static void OnLibraryLoaded() {
    LOGI("Vulkan layer loaded!");
    TryInstallHook();
}

// --- Minimal Vulkan Layer Pass-Through Exports ---
static PFN_vkGetInstanceProcAddr next_gipa = nullptr;
static PFN_vkGetDeviceProcAddr next_gdpa = nullptr;

extern "C" {

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_CUSTOM_hook_GetDeviceProcAddr(VkDevice dev, const char* pName) {
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    return next_gdpa ? next_gdpa(dev, pName) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_CUSTOM_hook_GetInstanceProcAddr(VkInstance inst, const char* pName) {
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    return next_gipa ? next_gipa(inst, pName) : nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance) {
    TryInstallHook();
    auto* chain = (VkLayerInstanceCreateInfo*)pCreateInfo->pNext;
    while (chain && (chain->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO || chain->function != VK_LAYER_LINK_INFO))
        chain = (VkLayerInstanceCreateInfo*)chain->pNext;
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;
    next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    return ((PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance"))(pCreateInfo, pAllocator, pInstance);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    auto* chain = (VkLayerDeviceCreateInfo*)pCreateInfo->pNext;
    while (chain && (chain->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO || chain->function != VK_LAYER_LINK_INFO))
        chain = (VkLayerDeviceCreateInfo*)chain->pNext;
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;
    next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    next_gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    return ((PFN_vkCreateDevice)next_gipa(VK_NULL_HANDLE, "vkCreateDevice"))(phys, pCreateInfo, pAllocator, pDevice);
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    if (pVersionStruct->loaderLayerInterfaceVersion >= 2) {
        pVersionStruct->pfnGetInstanceProcAddr = VK_LAYER_CUSTOM_hook_GetInstanceProcAddr;
        pVersionStruct->pfnGetDeviceProcAddr = VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    }
    return VK_SUCCESS;
}

}
