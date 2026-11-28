#include <dlfcn.h>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/system_properties.h>
#include <android/log.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define LOG_TAG "XRScaleHook"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

struct ovrVector3f { float x, y, z; };
struct ovrQuatf { float x, y, z, w; };
struct ovrPosef { ovrQuatf Orientation; ovrVector3f Position; };

struct ovrRigidBodyPosef {
    ovrPosef Pose;
    ovrVector3f AngularVelocity;
    ovrVector3f LinearVelocity;
    ovrVector3f AngularAcceleration;
    ovrVector3f LinearAcceleration;
    double TimeInSeconds;
    double PredictionInSeconds;
};

struct ovrTracking {
    unsigned int Status;
    uint32_t _pad;
    ovrRigidBodyPosef HeadPose;
};

struct ovrMatrix4f { float M; };

struct ovrTracking2 {
    unsigned int Status;
    uint32_t _pad;
    ovrRigidBodyPosef HeadPose;
    struct {
        ovrMatrix4f ProjectionMatrix;
        ovrMatrix4f ViewMatrix;
    } Eye;
};

typedef ovrTracking2 (*PFN_vrapi_GetPredictedTracking2)(void* ovr, double absTimeInSeconds);
typedef int (*PFN_vrapi_GetInputTrackingState)(void* ovr, double absTimeInSeconds, uint32_t deviceID, ovrTracking* tracking);

static float GetPropFloat(const char* name, float fallback) {
    char prop[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, prop) > 0) {
        float val = std::strtof(prop, nullptr);
        if (val > 0.01f) return val;
    }
    return fallback;
}

static void ScaleRigidBody(ovrRigidBodyPosef& rb, float posScale, float velScale) {
    rb.Pose.Position.x *= posScale;
    rb.Pose.Position.y *= posScale;
    rb.Pose.Position.z *= posScale;
    rb.LinearVelocity.x *= velScale;
    rb.LinearVelocity.y *= velScale;
    rb.LinearVelocity.z *= velScale;
}

static PFN_vrapi_GetPredictedTracking2 orig_GetPredictedTracking2 = nullptr;
static PFN_vrapi_GetInputTrackingState orig_GetInputTrackingState = nullptr;

static bool vrapi_patched = false;
static bool logged_head = false;
static bool logged_ctrl = false;

static ovrTracking2 Hook_vrapi_GetPredictedTracking2(void* ovr, double absTime) {
    ovrTracking2 tr = orig_GetPredictedTracking2(ovr, absTime);
    if (!logged_head) {
        logged_head = true;
        LOGI("ACTIVE: Hook_vrapi_GetPredictedTracking2 (head) running!");
    }
    float scale = GetPropFloat("debug.xr.scale", 1.0f);
    float vel = GetPropFloat("debug.xr.vel", 1.0f);
    ScaleRigidBody(tr.HeadPose, scale, vel);
    return tr;
}

static int Hook_vrapi_GetInputTrackingState(void* ovr, double absTime, uint32_t deviceID, ovrTracking* tracking) {
    int res = orig_GetInputTrackingState(ovr, absTime, deviceID, tracking);
    if (res >= 0 && tracking) {
        if (!logged_ctrl) {
            logged_ctrl = true;
            LOGI("ACTIVE: Hook_vrapi_GetInputTrackingState (controllers) running!");
        }
        float scale = GetPropFloat("debug.xr.scale", 1.0f);
        float vel = GetPropFloat("debug.xr.vel", 1.0f);
        ScaleRigidBody(tracking->HeadPose, scale, vel);
    }
    return res;
}
struct VrApiTargets {
    void* old_pt2;
    void* new_pt2;
    void* old_inp;
    void* new_inp;
    int hits;
};

static int PatchOvrVrApiCallback(struct dl_phdr_info* info, size_t, void* data) {
    if (!info->dlpi_name) return 0;
    // ONLY touch OVRPlugin — never system libs!
    if (!std::strstr(info->dlpi_name, "OVRPlugin")) return 0;

    auto* t = (VrApiTargets*)data;
    uintptr_t page_size = sysconf(_SC_PAGESIZE);

    // 1. Scan ELF GOT / PLT relocations
    const ElfW(Dyn)* dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = (const ElfW(Dyn)*)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (dyn) {
        uintptr_t jmprel = 0, pltrelsz = 0, rela = 0, relasz = 0;
        for (; dyn->d_tag != DT_NULL; ++dyn) {
            if (dyn->d_tag == DT_JMPREL) jmprel = dyn->d_un.d_ptr;
            else if (dyn->d_tag == DT_PLTRELSZ) pltrelsz = dyn->d_un.d_val;
            else if (dyn->d_tag == DT_RELA) rela = dyn->d_un.d_ptr;
            else if (dyn->d_tag == DT_RELASZ) relasz = dyn->d_un.d_val;
        }
        auto scan_rela = [&](uintptr_t addr, size_t sz) {
            if (!addr || !sz) return;
            auto* entries = (ElfW(Rela)*)addr;
            size_t count = sz / sizeof(ElfW(Rela));
            for (size_t i = 0; i < count; ++i) {
                void** slot = (void**)(info->dlpi_addr + entries[i].r_offset);
                void* cur = *slot;
                void* rep = nullptr;
                if (t->old_pt2 && cur == t->old_pt2) rep = t->new_pt2;
                else if (t->old_inp && cur == t->old_inp) rep = t->new_inp;
                if (rep) {
                    uintptr_t page = (uintptr_t)slot & ~(page_size - 1);
                    mprotect((void*)page, page_size, PROT_READ | PROT_WRITE);
                    *slot = rep;
                    t->hits++;
                }
            }
        };
        scan_rela(jmprel, pltrelsz);
        scan_rela(rela, relasz);
    }

    // 2. Also scan OVRPlugin's already-writable .data/.bss segments (if resolved via dlsym)
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_W)) {
            uintptr_t start = (info->dlpi_addr + ph.p_vaddr + 7) & ~((uintptr_t)7);
            uintptr_t end = info->dlpi_addr + ph.p_vaddr + ph.p_memsz;
            for (uintptr_t addr = start; addr + sizeof(void*) <= end; addr += sizeof(void*)) {
                void** slot = (void**)addr;
                void* cur = *slot;
                if (t->old_pt2 && cur == t->old_pt2) { *slot = t->new_pt2; t->hits++; }
                else if (t->old_inp && cur == t->old_inp) { *slot = t->new_inp; t->hits++; }
            }
        }
    }
    return 0;
}

static void TryPatchVrApi() {
    if (vrapi_patched) return;
    void* vrapi = dlopen("libvrapi.so", RTLD_NOLOAD);
    if (!vrapi) return;

    void* fn_pt2 = dlsym(vrapi, "vrapi_GetPredictedTracking2");
    void* fn_inp = dlsym(vrapi, "vrapi_GetInputTrackingState");
    if (!fn_pt2 && !fn_inp) return;

    orig_GetPredictedTracking2 = (PFN_vrapi_GetPredictedTracking2)fn_pt2;
    orig_GetInputTrackingState = (PFN_vrapi_GetInputTrackingState)fn_inp;

    VrApiTargets targets{
        fn_pt2, (void*)Hook_vrapi_GetPredictedTracking2,
        fn_inp, (void*)Hook_vrapi_GetInputTrackingState,
        0
    };
    dl_iterate_phdr(PatchOvrVrApiCallback, &targets);
    if (targets.hits > 0) {
        vrapi_patched = true;
        LOGI("Patched %d VrApi tracking slot(s) in libOVRPlugin.so!", targets.hits);
    }
}

__attribute__((constructor)) static void OnLibraryLoaded() {
    dlopen("libVkLayer_custom.so", RTLD_NOLOAD | RTLD_NODELETE);
    LOGI("Vulkan layer loaded and pinned!");
    TryPatchVrApi();
}

static PFN_vkGetInstanceProcAddr next_gipa = nullptr;
static PFN_vkGetDeviceProcAddr next_gdpa = nullptr;
static PFN_vkQueuePresentKHR next_QueuePresentKHR = nullptr;

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL Hook_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    if (!vrapi_patched) TryPatchVrApi();
    return next_QueuePresentKHR(queue, pPresentInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount, VkLayerProperties* pProperties) {
    if (pPropertyCount) *pPropertyCount = 1;
    if (pProperties) {
        std::memset(pProperties, 0, sizeof(VkLayerProperties));
        std::strncpy(pProperties->layerName, "VK_LAYER_CUSTOM_hook", VK_MAX_EXTENSION_NAME_SIZE);
        pProperties->specVersion = VK_MAKE_VERSION(1, 1, 0);
        pProperties->implementationVersion = 1;
        std::strncpy(pProperties->description, "Custom VrApi Pose Scale Hook Layer", VK_MAX_DESCRIPTION_SIZE);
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
    if (!vrapi_patched) TryPatchVrApi();
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    if (std::strcmp(pName, "vkQueuePresentKHR") == 0 && next_gdpa) {
        next_QueuePresentKHR = (PFN_vkQueuePresentKHR)next_gdpa(dev, pName);
        if (next_QueuePresentKHR) return (PFN_vkVoidFunction)Hook_vkQueuePresentKHR;
    }
    return next_gdpa ? next_gdpa(dev, pName) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_CUSTOM_hook_GetInstanceProcAddr(VkInstance inst, const char* pName) {
    if (!vrapi_patched) TryPatchVrApi();
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetInstanceProcAddr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    if (std::strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0) return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    return next_gipa ? next_gipa(inst, pName) : nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance) {
    if (!vrapi_patched) TryPatchVrApi();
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
    if (!vrapi_patched) TryPatchVrApi();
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
