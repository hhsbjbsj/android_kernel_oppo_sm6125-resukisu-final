// SPDX-License-Identifier: Apache-2.0
// Pure-software Android 17 KeyMint V5 + SecureClock V1 + SharedSecret V1 + RKP V3
// HAL service for OPPO PCHM30 (SM6125) on mainline Linux 6.12 (no /dev/qseecom).
//
// Uses zero private platform headers: loads /system/lib64/libbinder_ndk.so and
// /system/lib64/libkeymint_fake_latest.so directly via dlopen/dlsym, matching the
// exact verified AArch64 Bionic ABI of Android 17 (API 37) on this device.

#include <android/log.h>
#include <dlfcn.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>

#define LOG_TAG "pchm30_soft_keymint"
#define LOGI(fmt, ...) do { \
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, fmt, ##__VA_ARGS__); \
    std::fprintf(stderr, "pchm30_soft_keymint: " fmt "\n", ##__VA_ARGS__); \
    std::fflush(stderr); \
} while (0)
#define LOGE(fmt, ...) do { \
    __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, fmt, ##__VA_ARGS__); \
    std::fprintf(stderr, "pchm30_soft_keymint ERROR: " fmt "\n", ##__VA_ARGS__); \
    std::fflush(stderr); \
} while (0)

struct AIBinder;

namespace {

// Matches ndk::SpAIBinder ABI: single AIBinder* with non-trivial destructor so
// AArch64 passes the return slot via indirect x8 register (verified in
// android.hardware.security.keymint-V5-ndk.so @ 0x12674: mov x20, x8).
struct SpAIBinderAbi {
    AIBinder* ptr = nullptr;
    ~SpAIBinderAbi() {
        // Service binders stay registered for the lifetime of this process;
        // avoid calling AIBinder_decStrong on the stack return temporary only
        // after AServiceManager_addService() takes its own strong ref.
    }
};

// Matches ndk::ICInterface vtable slots:
//   vt[0] = ~ICInterface() (D1)
//   vt[1] = ~ICInterface() (D0)
//   vt[2] = virtual SpAIBinder asBinder()
struct ICInterfaceAbi {
    virtual ~ICInterfaceAbi() = default;
    virtual SpAIBinderAbi asBinder() = 0;
};

constexpr int32_t kSecurityLevelTrustedEnvironment = 1;
constexpr size_t kSharedRefBaseMThisOffset = 0x10;

using SetMaxThreadsFn = bool (*)(uint32_t numThreads);
using JoinThreadPoolFn = void (*)(void);
using AddServiceFn = int32_t (*)(AIBinder* binder, const char* instance);
using DecStrongFn = void (*)(AIBinder* binder);

using CreateKmFn = std::shared_ptr<ICInterfaceAbi> (*)(int32_t security_level);
using CompanionCtorFn = void (*)(void* self, const std::shared_ptr<ICInterfaceAbi>& keymint);

std::shared_ptr<ICInterfaceAbi> createAndRegisterCompanion(
        void* km_handle,
        AddServiceFn add_service,
        DecStrongFn dec_strong,
        const char* ctor_sym,
        const char* service_name,
        const std::shared_ptr<ICInterfaceAbi>& keymint) {
    auto ctor = reinterpret_cast<CompanionCtorFn>(dlsym(km_handle, ctor_sym));
    if (!ctor) {
        LOGE("dlsym(%s) failed: %s", ctor_sym, dlerror());
        return nullptr;
    }

    // Allocate generous zero-initialized buffer (AndroidSecureClock/SharedSecret are
    // 0x58 bytes; AndroidRemotelyProvisionedComponentDevice is <= 0xc0 bytes).
    void* raw = ::operator new(512);
    std::memset(raw, 0, 512);

    // Construct the real Bn* implementation in-place (installs real vptr + fields).
    ctor(raw, keymint);

    // Wrap in shared_ptr (no-op deleter: service lives until process exit) and
    // initialize SharedRefBase::mThis at verified offset +0x10.
    std::shared_ptr<ICInterfaceAbi> sp(static_cast<ICInterfaceAbi*>(raw), [](ICInterfaceAbi*) {});
    new (static_cast<uint8_t*>(raw) + kSharedRefBaseMThisOffset) std::weak_ptr<void>(sp);

    SpAIBinderAbi binder = sp->asBinder();
    if (!binder.ptr) {
        LOGE("asBinder() returned null for %s", service_name);
        return nullptr;
    }

    int32_t st = add_service(binder.ptr, service_name);
    LOGI("AServiceManager_addService(%s) -> %d (binder=%p)", service_name, st, binder.ptr);
    if (dec_strong) {
        dec_strong(binder.ptr);
    }
    return sp;
}

}  // namespace

int main() {
    LOGI("Starting PCHM30 pure-software KeyMint V5 HAL service");

    void* binder_handle = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW | RTLD_GLOBAL);
    if (!binder_handle) {
        LOGE("dlopen(libbinder_ndk.so) failed: %s", dlerror());
        return 1;
    }

    auto set_max_threads = reinterpret_cast<SetMaxThreadsFn>(
            dlsym(binder_handle, "ABinderProcess_setThreadPoolMaxThreadCount"));
    auto join_pool = reinterpret_cast<JoinThreadPoolFn>(
            dlsym(binder_handle, "ABinderProcess_joinThreadPool"));
    auto add_service = reinterpret_cast<AddServiceFn>(
            dlsym(binder_handle, "AServiceManager_addService"));
    auto dec_strong = reinterpret_cast<DecStrongFn>(
            dlsym(binder_handle, "AIBinder_decStrong"));

    if (!set_max_threads || !join_pool || !add_service) {
        LOGE("Missing libbinder_ndk symbols: set=%p join=%p add=%p",
             set_max_threads, join_pool, add_service);
        return 1;
    }

    set_max_threads(0);

    void* km_handle = dlopen("/system/lib64/libkeymint_fake_latest.so", RTLD_NOW | RTLD_GLOBAL);
    if (!km_handle) {
        LOGE("dlopen(libkeymint_fake_latest.so) failed: %s", dlerror());
        return 1;
    }

    auto create_km = reinterpret_cast<CreateKmFn>(
            dlsym(km_handle,
                  "_ZN4aidl7android8hardware8security7keymint19CreateKeyMintDeviceENS3_13SecurityLevelE"));
    if (!create_km) {
        LOGE("dlsym(CreateKeyMintDevice) failed: %s", dlerror());
        return 1;
    }

    auto keymint = create_km(kSecurityLevelTrustedEnvironment);
    if (!keymint) {
        LOGE("CreateKeyMintDevice(TRUSTED_ENVIRONMENT) returned null");
        return 1;
    }

    SpAIBinderAbi km_binder = keymint->asBinder();
    if (!km_binder.ptr) {
        LOGE("keymint->asBinder() returned null");
        return 1;
    }

    const char* km_name = "android.hardware.security.keymint.IKeyMintDevice/default";
    int32_t st = add_service(km_binder.ptr, km_name);
    LOGI("AServiceManager_addService(%s) -> %d (binder=%p)", km_name, st, km_binder.ptr);
    if (dec_strong) {
        dec_strong(km_binder.ptr);
    }

    auto sc = createAndRegisterCompanion(
            km_handle, add_service, dec_strong,
            "_ZN4aidl7android8hardware8security11secureclock18AndroidSecureClockC1ERKNSt3__110shared_ptrINS2_7keymint20AndroidKeyMintDeviceEEE",
            "android.hardware.security.secureclock.ISecureClock/default",
            keymint);

    auto ss = createAndRegisterCompanion(
            km_handle, add_service, dec_strong,
            "_ZN4aidl7android8hardware8security12sharedsecret19AndroidSharedSecretC1ERKNSt3__110shared_ptrINS2_7keymint20AndroidKeyMintDeviceEEE",
            "android.hardware.security.sharedsecret.ISharedSecret/default",
            keymint);

    auto rkp = createAndRegisterCompanion(
            km_handle, add_service, dec_strong,
            "_ZN4aidl7android8hardware8security7keymint41AndroidRemotelyProvisionedComponentDeviceC1ERKNSt3__110shared_ptrINS3_20AndroidKeyMintDeviceEEE",
            "android.hardware.security.keymint.IRemotelyProvisionedComponent/default",
            keymint);

    (void)sc;
    (void)ss;
    (void)rkp;

    LOGI("PCHM30 soft KeyMint V5 ready — joining binder thread pool");
    join_pool();
    return 0;
}
