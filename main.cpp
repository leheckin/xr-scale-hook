#include <dlfcn.h>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <sys/system_properties.h>
#include <android/log.h>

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

struct ovrMatrix4f {
    float m0, m1, m2, m3;
    float m4, m5, m6, m7;
    float m8, m9, m10, m11;
    float m12, m13, m14, m15;
};

struct ovrEyeTracking {
    ovrMatrix4f ProjectionMatrix;
    ovrMatrix4f ViewMatrix;
};

struct ovrTracking2 {
    unsigned int Status;
    uint32_t _pad;
    ovrRigidBodyPosef HeadPose;
    ovrEyeTracking Eye0;
    ovrEyeTracking Eye1;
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

static PFN_vrapi_GetPredictedTracking2 real_GetPredictedTracking2 = nullptr;
static PFN_vrapi_GetInputTrackingState real_GetInputTrackingState = nullptr;
static bool logged_head = false;
static bool logged_ctrl = false;

static void EnsureRealVrApi() {
    if (real_GetPredictedTracking2 && real_GetInputTrackingState) return;
    void* vrapi = dlopen("libvrapi.so", RTLD_LAZY | RTLD_LOCAL);
    if (!vrapi) return;
    if (!real_GetPredictedTracking2) {
        real_GetPredictedTracking2 = (PFN_vrapi_GetPredictedTracking2)dlsym(vrapi, "vrapi_GetPredictedTracking2");
    }
    if (!real_GetInputTrackingState) {
        real_GetInputTrackingState = (PFN_vrapi_GetInputTrackingState)dlsym(vrapi, "vrapi_GetInputTrackingState");
    }
}
__attribute__((constructor)) static void OnPreloadInit() {
    LOGI("LD_PRELOAD XRScaleHook loaded!");
    EnsureRealVrApi();
}

extern "C" {

__attribute__((visibility("default")))
ovrTracking2 vrapi_GetPredictedTracking2(void* ovr, double absTimeInSeconds) {
    EnsureRealVrApi();
    ovrTracking2 tr = real_GetPredictedTracking2(ovr, absTimeInSeconds);
    if (!logged_head) {
        logged_head = true;
        LOGI("ACTIVE: vrapi_GetPredictedTracking2 (head) running!");
    }
    float scale = GetPropFloat("debug.xr.scale", 1.0f);
    float vel = GetPropFloat("debug.xr.vel", 1.0f);
    ScaleRigidBody(tr.HeadPose, scale, vel);
    return tr;
}

__attribute__((visibility("default")))
int vrapi_GetInputTrackingState(void* ovr, double absTimeInSeconds, uint32_t deviceID, ovrTracking* tracking) {
    EnsureRealVrApi();
    int res = real_GetInputTrackingState(ovr, absTimeInSeconds, deviceID, tracking);
    if (res >= 0 && tracking) {
        if (!logged_ctrl) {
            logged_ctrl = true;
            LOGI("ACTIVE: vrapi_GetInputTrackingState (controllers) running!");
        }
        float scale = GetPropFloat("debug.xr.scale", 1.0f);
        float vel = GetPropFloat("debug.xr.vel", 1.0f);
        ScaleRigidBody(tracking->HeadPose, scale, vel);
    }
    return res;
}

}
