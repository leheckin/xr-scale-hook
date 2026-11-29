#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <thread>
#include <chrono>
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

static void* OpenIl2CppFromMaps() {
    while (true) {
        FILE* fp = std::fopen("/proc/self/maps", "r");
        if (fp) {
            char line;
            while (std::fgets(line, sizeof(line), fp)) {
                char* path = std::strstr(line, "/libil2cpp.so");
                if (path) {
                    char* start = path;
                    while (start > line && *(start - 1) != ' ') --start;
                    char* nl = std::strchr(start, '\n');
                    if (nl) *nl = '\0';
                    std::fclose(fp);
                    LOGI("Found libil2cpp at: %s", start);
                    void* handle = dlopen(start, RTLD_NOLOAD | RTLD_NOW);
                    if (!handle) handle = dlopen(start, RTLD_NOW);
                    return handle;
                }
            }
            std::fclose(fp);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}
static void InitIl2CppHooks() {
    void* il2cpp = OpenIl2CppFromMaps();
    if (!il2cpp) {
        LOGI("dlopen failed for libil2cpp.so: %s", dlerror());
        return;
    }

    // Give Unity 250ms to finish il2cpp_init() before querying assemblies
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    auto il2cpp_domain_get = (PFN_il2cpp_domain_get)dlsym(il2cpp, "il2cpp_domain_get");
    auto il2cpp_domain_get_assemblies = (PFN_il2cpp_domain_get_assemblies)dlsym(il2cpp, "il2cpp_domain_get_assemblies");
    auto il2cpp_assembly_get_image = (PFN_il2cpp_assembly_get_image)dlsym(il2cpp, "il2cpp_assembly_get_image");
    auto il2cpp_class_from_name = (PFN_il2cpp_class_from_name)dlsym(il2cpp, "il2cpp_class_from_name");
    auto il2cpp_class_get_method_from_name = (PFN_il2cpp_class_get_method_from_name)dlsym(il2cpp, "il2cpp_class_get_method_from_name");
    auto il2cpp_class_get_field_from_name = (PFN_il2cpp_class_get_field_from_name)dlsym(il2cpp, "il2cpp_class_get_field_from_name");
    fn_il2cpp_field_get_value = (PFN_il2cpp_field_get_value)dlsym(il2cpp, "il2cpp_field_get_value");

    if (!il2cpp_domain_get || !il2cpp_class_from_name) {
        LOGI("Failed to resolve core IL2CPP symbols");
        return;
    }

    void* domain = nullptr;
    while (!(domain = il2cpp_domain_get())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    size_t count = 0;
    void** assemblies = il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies || count == 0) {
        LOGI("No IL2CPP assemblies found");
        return;
    }

    LOGI("IL2CPP ready with %zu assemblies", count);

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

__attribute__((constructor)) static void OnLibraryLoaded() {
    dlopen("libVkLayer_custom.so", RTLD_NOLOAD | RTLD_NODELETE);
    LOGI("MonkePullMod loaded! Starting IL2CPP hook thread...");
    std::thread(InitIl2CppHooks).detach();
}

static PFN_vkGetInstanceProcAddr next_gipa = nullptr;
static PFN_vkGetDeviceProcAddr next_gdpa = nullptr;

extern "C" {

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
