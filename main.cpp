#include <dlfcn.h>
#include <cstdint>
#include <string>
#include <fstream>
#include <thread>
#include <chrono>
#include <android/log.h>

#define LOG_TAG "MonkePullMod"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

typedef void* (*PFN_il2cpp_domain_get)();
typedef void* (*PFN_il2cpp_thread_attach)(void* domain);
typedef void** (*PFN_il2cpp_domain_get_assemblies)(void* domain, size_t* size);
typedef void* (*PFN_il2cpp_assembly_get_image)(void* assembly);
typedef void* (*PFN_il2cpp_class_from_name)(void* image, const char* namespaze, const char* name);
typedef void* (*PFN_il2cpp_class_get_field_from_name)(void* klass, const char* name);
typedef void (*PFN_il2cpp_field_static_get_value)(void* field, void* value);
typedef void (*PFN_il2cpp_field_set_value)(void* obj, void* field, void* value);
typedef void (*PFN_il2cpp_field_get_value)(void* obj, void* field, void* value);

static bool ApplyPullMultiplier(void* handle, bool& threadAttached) {
    auto il2cpp_domain_get = (PFN_il2cpp_domain_get)dlsym(handle, "il2cpp_domain_get");
    auto il2cpp_thread_attach = (PFN_il2cpp_thread_attach)dlsym(handle, "il2cpp_thread_attach");
    auto il2cpp_domain_get_assemblies = (PFN_il2cpp_domain_get_assemblies)dlsym(handle, "il2cpp_domain_get_assemblies");
    auto il2cpp_assembly_get_image = (PFN_il2cpp_assembly_get_image)dlsym(handle, "il2cpp_assembly_get_image");
    auto il2cpp_class_from_name = (PFN_il2cpp_class_from_name)dlsym(handle, "il2cpp_class_from_name");
    auto il2cpp_class_get_field_from_name = (PFN_il2cpp_class_get_field_from_name)dlsym(handle, "il2cpp_class_get_field_from_name");
    auto il2cpp_field_static_get_value = (PFN_il2cpp_field_static_get_value)dlsym(handle, "il2cpp_field_static_get_value");
    auto il2cpp_field_set_value = (PFN_il2cpp_field_set_value)dlsym(handle, "il2cpp_field_set_value");
    auto il2cpp_field_get_value = (PFN_il2cpp_field_get_value)dlsym(handle, "il2cpp_field_get_value");

    if (!il2cpp_domain_get || !il2cpp_class_from_name || !il2cpp_field_static_get_value || !il2cpp_field_set_value) {
        return false;
    }

    void* domain = il2cpp_domain_get();
    if (!domain) return false;

    if (!threadAttached && il2cpp_thread_attach) {
        il2cpp_thread_attach(domain);
        threadAttached = true;
    }

    size_t count = 0;
    void** assemblies = il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies || count == 0) return false;

    void* playerClass = nullptr;
    for (size_t i = 0; i < count; ++i) {
        void* img = il2cpp_assembly_get_image(assemblies[i]);
        if (img) playerClass = il2cpp_class_from_name(img, "GorillaLocomotion", "Player");
        if (playerClass) break;
    }
    if (!playerClass) return false;

    void* instanceField = il2cpp_class_get_field_from_name(playerClass, "Instance");
    if (!instanceField) instanceField = il2cpp_class_get_field_from_name(playerClass, "_instance");
    if (!instanceField) return false;

    void* playerInstance = nullptr;
    il2cpp_field_static_get_value(instanceField, &playerInstance);
    if (!playerInstance) return false;

    void* jumpMultField = il2cpp_class_get_field_from_name(playerClass, "jumpMultiplier");
    void* maxSpeedField = il2cpp_class_get_field_from_name(playerClass, "maxJumpSpeed");

    float newMultiplier = 2.0f;
    float newMaxSpeed = 14.0f;
    float currentMultiplier = 0.0f;

    if (jumpMultField && il2cpp_field_get_value) {
        il2cpp_field_get_value(playerInstance, jumpMultField, &currentMultiplier);
    }

    // Only write and log when the value isn't already set (handles scene reloads cleanly)
    if (currentMultiplier != newMultiplier) {
        if (jumpMultField) il2cpp_field_set_value(playerInstance, jumpMultField, &newMultiplier);
        if (maxSpeedField) il2cpp_field_set_value(playerInstance, maxSpeedField, &newMaxSpeed);
        LOGI("SUCCESS: Set jumpMultiplier=%.2f and maxJumpSpeed=%.2f!", newMultiplier, newMaxSpeed);
    }

    return true;
}

static void ModThread() {
    while (true) {
        std::ifstream maps("/proc/self/maps");
        std::string line;
        while (std::getline(maps, line)) {
            size_t pos = line.find("/libil2cpp.so");
            if (pos != std::string::npos) {
                size_t start = line.rfind(' ', pos);
                std::string fullPath = (start == std::string::npos) ? line : line.substr(start + 1);
                void* handle = dlopen(fullPath.c_str(), RTLD_NOLOAD | RTLD_NOW);
                if (!handle) handle = dlopen(fullPath.c_str(), RTLD_NOW);
                if (!handle) return;

                std::this_thread::sleep_for(std::chrono::seconds(3));

                bool threadAttached = false;
                while (true) {
                    ApplyPullMultiplier(handle, threadAttached);
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

__attribute__((constructor)) static void EntryPoint() {
    std::thread(ModThread).detach();
}
