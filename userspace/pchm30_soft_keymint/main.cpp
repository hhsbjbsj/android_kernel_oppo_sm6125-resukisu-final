// SPDX-License-Identifier: Apache-2.0
// Pure-software Android 17 KeyMint V5 + SecureClock V1 + SharedSecret V1 + RKP V3
// HAL service for OPPO PCHM30 (SM6125) on mainline Linux 6.12 (no /dev/qseecom).
//
// Reuses the device's own ABI-exact /system/lib64/libkeymint_fake_latest.so via
// dlopen/dlsym so zero AOSP checkout or proprietary blobs are required.

#include <android/binder_interface_utils.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>
#include <dlfcn.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#define LOG_TAG "pchm30_soft_keymint"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

// AOSP KeyMint SecurityLevel enum (int32_t):
// SOFTWARE = 0, TRUSTED_ENVIRONMENT = 1, STRONGBOX = 2
constexpr int32_t kSecurityLevelTrustedEnvironment = 1;

// Verify ndk::SharedRefBase size matches libkeymint_fake_latest.so (0x50 = 80 bytes
// on AArch64 Bionic; AndroidSecureClock stores impl_ at offset +0x50).
static_assert(sizeof(ndk::SharedRefBase) <= 80, "Unexpected SharedRefBase size");

// Opaque dynamic object holder inheriting ndk::ICInterface so SharedRefBase::make
// initializes mThis cleanly before we placement-construct the real Bn* subclass
// from libkeymint_fake_latest.so into the same address.
struct DynamicAidlBridge : public ndk::ICInterface {
    // Generous zeroed tail storage for AndroidSecureClock (88B), AndroidSharedSecret (88B),
    // and AndroidRemotelyProvisionedComponentDevice (<= 160B).
    alignas(16) uint8_t payload[512];

    using CtorFn = void (*)(void* self, const std::shared_ptr<ndk::ICInterface>& keymint);

    DynamicAidlBridge(CtorFn ctor, const std::shared_ptr<ndk::ICInterface>& keymint) {
        std::memset(payload, 0, sizeof(payload));
        // Overwrite this (which already has SharedRefBase constructed) via the real
        // subclass C1 constructor. Note: the subclass C1 constructor calls Bn*::C2(),
        // which initializes the base SharedRefBase fields (mBinder=null, mutex, mThis=empty)
        // — so we re-bind mThis right after make() via SharedRefBase::make semantics below!
        ctor(this, keymint);
    }

    // Never invoked because ctor replaces the vptr with the real Bn* vtable.
    ndk::SpAIBinder asBinder() override { return ndk::SpAIBinder(nullptr); }
    bool isRemote() override { return false; }
    binder_status_t dump(int, const char**, uint32_t) override { return STATUS_OK; }
    ndk::SpAIBinder createBinder() override { return ndk::SpAIBinder(nullptr); }
};

template <typename CtorFn>
std::shared_ptr<ndk::ICInterface> makeAndRegister(
        void* handle,
        const char* ctor_sym,
        const char* service_name,
        const std::shared_ptr<ndk::ICInterface>& keymint) {
    auto ctor = reinterpret_cast<CtorFn>(dlsym(handle, ctor_sym));
    if (!ctor) {
        LOGE("dlsym(%s) failed: %s", ctor_sym, dlerror());
        return nullptr;
    }
    // SharedRefBase::make<T> constructs T, wraps it in shared_ptr, and THEN sets
    // t->mThis = thiz AFTER T's constructor returns — so even though ctor() ran
    // Bn*::C2(), SharedRefBase::make() properly populates mThis right afterward!
    auto obj = ndk::SharedRefBase::make<DynamicAidlBridge>(ctor, keymint);
    if (!obj) {
        LOGE("Failed to allocate %s", service_name);
        return nullptr;
    }
    // Call virtual asBinder() through the real Bn* vtable installed by ctor().
    auto binder = obj->asBinder();
    if (!binder.get()) {
        LOGE("asBinder() returned null for %s", service_name);
        return nullptr;
    }
    binder_status_t st = AServiceManager_addService(binder.get(), service_name);
    LOGI("AServiceManager_addService(%s) -> %d", service_name, static_cast<int>(st));
    return obj;
}

}  // namespace

int main() {
    LOGI("Starting PCHM30 pure-software KeyMint V5 service (sizeof(SharedRefBase)=%zu)",
         sizeof(ndk::SharedRefBase));

    ABinderProcess_setThreadPoolMaxThreadCount(0);

    void* handle = dlopen("/system/lib64/libkeymint_fake_latest.so", RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        LOGE("dlopen(/system/lib64/libkeymint_fake_latest.so) failed: %s", dlerror());
        return 1;
    }

    using CreateKmFn = std::shared_ptr<ndk::ICInterface> (*)(int32_t security_level);
    auto create_km = reinterpret_cast<CreateKmFn>(
            dlsym(handle,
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

    auto km_binder = keymint->asBinder();
    if (!km_binder.get()) {
        LOGE("keymint->asBinder() returned null");
        return 1;
    }

    const char* km_name = "android.hardware.security.keymint.IKeyMintDevice/default";
    binder_status_t st = AServiceManager_addService(km_binder.get(), km_name);
    LOGI("AServiceManager_addService(%s) -> %d", km_name, static_cast<int>(st));
    if (st != STATUS_OK) {
        LOGE("KeyMint registration failed (%d); continuing anyway", static_cast<int>(st));
    }

    // Register companion SecureClock, SharedSecret, and RKP services if available.
    auto sc = makeAndRegister<DynamicAidlBridge::CtorFn>(
            handle,
            "_ZN4aidl7android8hardware8security11secureclock18AndroidSecureClockC1ERKNSt3__110shared_ptrINS2_7keymint20AndroidKeyMintDeviceEEE",
            "android.hardware.security.secureclock.ISecureClock/default",
            keymint);

    auto ss = makeAndRegister<DynamicAidlBridge::CtorFn>(
            handle,
            "_ZN4aidl7android8hardware8security12sharedsecret19AndroidSharedSecretC1ERKNSt3__110shared_ptrINS2_7keymint20AndroidKeyMintDeviceEEE",
            "android.hardware.security.sharedsecret.ISharedSecret/default",
            keymint);

    auto rkp = makeAndRegister<DynamicAidlBridge::CtorFn>(
            handle,
            "_ZN4aidl7android8hardware8security7keymint41AndroidRemotelyProvisionedComponentDeviceC1ERKNSt3__110shared_ptrINS3_20AndroidKeyMintDeviceEEE",
            "android.hardware.security.keymint.IRemotelyProvisionedComponent/default",
            keymint);

    (void)sc;
    (void)ss;
    (void)rkp;

    LOGI("PCHM30 soft KeyMint V5 ready — joining binder thread pool");
    ABinderProcess_joinThreadPool();
    return 0;
}
