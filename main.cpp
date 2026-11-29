#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <android/log.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define LOG_TAG "MonkePullMod"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

struct Vector3 {
    float x, y, z;
};

static float GetPropFloat(const char* name, float fallback) {
    char prop[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, prop) > 0) {
        char* end = nullptr;
        float val = std::strtof(prop, &end);
        if (end != prop) return val;
    }
    return fallback;
}

typedef void* (*PFN_il2cpp_domain_get)();
typedef void** (*PFN_il2cpp_domain_get_assemblies)(void* domain, size_t* size);
typedef void* (*PFN_il2cpp_assembly_get_image)(void* assembly);
typedef void* (*PFN_il2cpp_class_from_name)(void* image, const char* namespaze, const char* name);
typedef void* (*PFN_il2cpp_class_get_method_from_name)(void* klass, const char* name, int argsCount);
typedef void* (*PFN_il2cpp_class_get_field_from_name)(void* klass, const char* name);
typedef void (*PFN_il2cpp_field_get_value)(void* obj, void* field, void* value);

struct MethodInfo {
    void* methodPointer;
};

typedef Vector3 (*PFN_get_velocity)(void* rigidbody);
typedef void (*PFN_set_velocity)(void* rigidbody, Vector3 value);
typedef void (*PFN_Player_LateUpdate)(void* instance);

static PFN_get_velocity fn_get_velocity = nullptr;
static PFN_set_velocity fn_set_velocity = nullptr;
static PFN_il2cpp_field_get_value fn_il2cpp_field_get_value = nullptr;
static PFN_Player_LateUpdate orig_Player_LateUpdate = nullptr;

static void* field_playerRigidBody = nullptr;
static void* field_wasLeftHandTouching = nullptr;
static void* field_wasRightHandTouching = nullptr;

static bool prevLeftTouching = false;
static bool prevRightTouching = false;

static void Hook_Player_LateUpdate(void* instance) {
    if (orig_Player_LateUpdate) {
        orig_Player_LateUpdate(instance);
    }

    if (!instance || !fn_get_velocity || !fn_set_velocity || !fn_il2cpp_field_get_value) return;

    float pullMult = GetPropFloat("debug.monke.pull", 1.6f);
    bool boostBothHands = GetPropFloat("debug.monke.both", 0.0f) >= 0.5f;

    bool leftTouching = false;
    bool rightTouching = false;

    if (field_wasLeftHandTouching) {
        fn_il2cpp_field_get_value(instance, field_wasLeftHandTouching, &leftTouching);
    }
    if (field_wasRightHandTouching) {
        fn_il2cpp_field_get_value(instance, field_wasRightHandTouching, &rightTouching);
    }

    bool leftReleased = (prevLeftTouching && !leftTouching);
    bool rightReleased = (boostBothHands && prevRightTouching && !rightTouching);

    prevLeftTouching = leftTouching;
    prevRightTouching = rightTouching;

    if ((leftReleased || rightReleased) && pullMult != 1.0f) {
        void* rb = nullptr;
        if (field_playerRigidBody) {
            fn_il2cpp_field_get_value(instance, field_playerRigidBody, &rb);
        }
        if (rb) {
            Vector3 vel = fn_get_velocity(rb);
            float yMult = 1.0f + (pullMult - 1.0f) * 0.65f;
            vel.x *= pullMult;
            vel.y *= yMult;
            vel.z *= pullMult;
            fn_set_velocity(rb, vel);
        }
    }
}

static bool PatchMethodPointer(void* methodInfoPtr, void* newFn, void** outOrigFn) {
    if (!methodInfoPtr) return false;
    auto* info = (MethodInfo*)methodInfoPtr;
    if (!info->methodPointer || info->methodPointer == newFn) return false;

    *outOrigFn = info->methodPointer;
    uintptr_t pageSize = sysconf(_SC_PAGESIZE);
    uintptr_t page = (uintptr_t)&info->methodPointer & ~(pageSize - 1);
    mprotect((void*)page, pageSize, PROT_READ | PROT_WRITE);
    info->methodPointer = newFn;
    return true;
}

static void Hook_Application_Quit(int exitCode) {
    LOGI("Blocked Application.Quit(%d) from closing the game!", exitCode);
}

static void Hook_Application_Quit_0() {
    LOGI("Blocked Application.Quit() from closing the game!");
}

static void* g_il2cppHandle = nullptr;
static bool g_hooksInstalled = false;

typedef void* (*PFN_dlsym)(void* handle, const char* symbol);
static PFN_dlsym orig_dlsym = nullptr;

static void* GetRealDlsym(void* handle, const char* symbol) {
    if (!orig_dlsym) {
        orig_dlsym = (PFN_dlsym)dlvsym(RTLD_NEXT, "dlsym", "LIBC");
        if (!orig_dlsym) orig_dlsym = (PFN_dlsym)dlsym(RTLD_NEXT, "dlsym");
    }
    return orig_dlsym ? orig_dlsym(handle, symbol) : nullptr;
}

static void InstallAllIl2CppHooks() {
    if (g_hooksInstalled || !g_il2cppHandle) return;
    g_hooksInstalled = true;

    auto il2cpp_domain_get = (PFN_il2cpp_domain_get)GetRealDlsym(g_il2cppHandle, "il2cpp_domain_get");
    auto il2cpp_domain_get_assemblies = (PFN_il2cpp_domain_get_assemblies)GetRealDlsym(g_il2cppHandle, "il2cpp_domain_get_assemblies");
    auto il2cpp_assembly_get_image = (PFN_il2cpp_assembly_get_image)GetRealDlsym(g_il2cppHandle, "il2cpp_assembly_get_image");
    auto il2cpp_class_from_name = (PFN_il2cpp_class_from_name)GetRealDlsym(g_il2cppHandle, "il2cpp_class_from_name");
    auto il2cpp_class_get_method_from_name = (PFN_il2cpp_class_get_method_from_name)GetRealDlsym(g_il2cppHandle, "il2cpp_class_get_method_from_name");
    auto il2cpp_class_get_field_from_name = (PFN_il2cpp_class_get_field_from_name)GetRealDlsym(g_il2cppHandle, "il2cpp_class_get_field_from_name");
    fn_il2cpp_field_get_value = (PFN_il2cpp_field_get_value)GetRealDlsym(g_il2cppHandle, "il2cpp_field_get_value");

    if (!il2cpp_domain_get || !il2cpp_class_from_name) {
        LOGI("Failed to resolve core IL2CPP symbols");
        return;
    }

    void* domain = il2cpp_domain_get();
    size_t count = 0;
    void** assemblies = domain ? il2cpp_domain_get_assemblies(domain, &count) : nullptr;
    if (!assemblies || count == 0) {
        LOGI("IL2CPP domain has 0 assemblies");
        return;
    }

    LOGI("IL2CPP initialized cleanly on main thread with %zu assemblies!", count);

    void* appClass = nullptr;
    void* playerClass = nullptr;
    void* rbClass = nullptr;

    for (size_t i = 0; i < count; ++i) {
        void* img = il2cpp_assembly_get_image(assemblies[i]);
        if (!img) continue;
        if (!appClass) appClass = il2cpp_class_from_name(img, "UnityEngine", "Application");
        if (!playerClass) playerClass = il2cpp_class_from_name(img, "GorillaLocomotion", "Player");
        if (!rbClass) rbClass = il2cpp_class_from_name(img, "UnityEngine", "Rigidbody");
    }

    if (appClass) {
        void* quit0 = il2cpp_class_get_method_from_name(appClass, "Quit", 0);
        void* quit1 = il2cpp_class_get_method_from_name(appClass, "Quit", 1);
        void* dummyOrig = nullptr;
        if (PatchMethodPointer(quit0, (void*)Hook_Application_Quit_0, &dummyOrig)) {
            LOGI("Hooked UnityEngine.Application::Quit()");
        }
        if (PatchMethodPointer(quit1, (void*)Hook_Application_Quit, &dummyOrig)) {
            LOGI("Hooked UnityEngine.Application::Quit(int)");
        }
    }

    if (rbClass) {
        auto* getVel = (MethodInfo*)il2cpp_class_get_method_from_name(rbClass, "get_velocity", 0);
        auto* setVel = (MethodInfo*)il2cpp_class_get_method_from_name(rbClass, "set_velocity", 1);
        if (getVel) fn_get_velocity = (PFN_get_velocity)getVel->methodPointer;
        if (setVel) fn_set_velocity = (PFN_set_velocity)setVel->methodPointer;
    }

    if (playerClass) {
        field_playerRigidBody = il2cpp_class_get_field_from_name(playerClass, "playerRigidBody");
        field_wasLeftHandTouching = il2cpp_class_get_field_from_name(playerClass, "wasLeftHandTouching");
        field_wasRightHandTouching = il2cpp_class_get_field_from_name(playerClass, "wasRightHandTouching");

        void* lateUpdate = il2cpp_class_get_method_from_name(playerClass, "LateUpdate", 0);
        if (PatchMethodPointer(lateUpdate, (void*)Hook_Player_LateUpdate, (void**)&orig_Player_LateUpdate)) {
            LOGI("SUCCESS: Left-Hand Surface-Release Pull Boost active!");
        }
    } else {
        LOGI("Warning: GorillaLocomotion.Player not found");
    }
}
typedef int (*PFN_il2cpp_init)(const char* domain_name);
typedef int (*PFN_il2cpp_init_utf16)(const uint16_t* domain_name);

static PFN_il2cpp_init orig_il2cpp_init = nullptr;
static PFN_il2cpp_init_utf16 orig_il2cpp_init_utf16 = nullptr;

static int Hook_il2cpp_init(const char* domain_name) {
    LOGI("Intercepted il2cpp_init on main thread!");
    int res = orig_il2cpp_init ? orig_il2cpp_init(domain_name) : 0;
    InstallAllIl2CppHooks();
    return res;
}

static int Hook_il2cpp_init_utf16(const uint16_t* domain_name) {
    LOGI("Intercepted il2cpp_init_utf16 on main thread!");
    int res = orig_il2cpp_init_utf16 ? orig_il2cpp_init_utf16(domain_name) : 0;
    InstallAllIl2CppHooks();
    return res;
}

__attribute__((constructor)) static void OnLibraryLoaded() {
    dlopen("libVkLayer_custom.so", RTLD_NOLOAD | RTLD_NODELETE);
    LOGI("MonkePullMod loaded via LD_PRELOAD! Intercepting il2cpp_init...");
}

static PFN_vkGetInstanceProcAddr next_gipa = nullptr;
static PFN_vkGetDeviceProcAddr next_gdpa = nullptr;

extern "C" {

void* dlsym(void* handle, const char* symbol) {
    void* realSym = GetRealDlsym(handle, symbol);
    if (symbol && realSym) {
        if (std::strcmp(symbol, "il2cpp_init") == 0) {
            g_il2cppHandle = handle;
            orig_il2cpp_init = (PFN_il2cpp_init)realSym;
            return (void*)Hook_il2cpp_init;
        }
        if (std::strcmp(symbol, "il2cpp_init_utf16") == 0) {
            g_il2cppHandle = handle;
            orig_il2cpp_init_utf16 = (PFN_il2cpp_init_utf16)realSym;
            return (void*)Hook_il2cpp_init_utf16;
        }
    }
    return realSym;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount, VkLayerProperties* pProperties) {
    if (pPropertyCount) *pPropertyCount = 1;
    if (pProperties) {
        std::memset(pProperties, 0, sizeof(VkLayerProperties));
        std::strncpy(pProperties->layerName, "VK_LAYER_CUSTOM_hook", VK_MAX_EXTENSION_NAME_SIZE);
        pProperties->specVersion = VK_MAKE_VERSION(1, 1, 0);
        pProperties->implementationVersion = 1;
        std::strncpy(pProperties->description, "Monke Left-Hand Pull Layer", VK_MAX_DESCRIPTION_SIZE);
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
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    return next_gdpa ? next_gdpa(dev, pName) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VK_LAYER_CUSTOM_hook_GetInstanceProcAddr(VkInstance inst, const char* pName) {
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetInstanceProcAddr;
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)VK_LAYER_CUSTOM_hook_GetDeviceProcAddr;
    if (std::strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0) return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
    if (std::strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    return next_gipa ? next_gipa(inst, pName) : nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance) {
    auto* chain = (VkLayerInstanceCreateInfo*)pCreateInfo->pNext;
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO)) {
        chain = (VkLayerInstanceCreateInfo*)chain->pNext;
    }
    if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    auto fpCreateInstance = (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    return fpCreateInstance ? fpCreateInstance(pCreateInfo, pAllocator, pInstance) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    auto* chain = (VkLayerDeviceCreateInfo*)pCreateInfo->pNext;
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO)) {
        chain = (VkLayerDeviceCreateInfo*)chain->pNext;
    }
    if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    next_gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    next_gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    auto fpCreateDevice = (PFN_vkCreateDevice)next_gipa(VK_NULL_HANDLE, "vkCreateDevice");
    return fpCreateDevice ? fpCreateDevice(physicalDevice, pCreateInfo, pAllocator, pDevice) : VK_ERROR_INITIALIZATION_FAILED;
}

} // extern "C"
