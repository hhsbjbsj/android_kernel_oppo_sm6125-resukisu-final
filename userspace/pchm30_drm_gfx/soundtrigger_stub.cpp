#include <aidl/android/hardware/soundtrigger3/BnSoundTriggerHw.h>
#include <aidl/android/hardware/soundtrigger3/ISoundTriggerHwCallback.h>
#include <aidl/android/hardware/soundtrigger3/ISoundTriggerHwGlobalCallback.h>
#include <aidl/android/media/soundtrigger/ModelParameter.h>
#include <aidl/android/media/soundtrigger/ModelParameterRange.h>
#include <aidl/android/media/soundtrigger/PhraseSoundModel.h>
#include <aidl/android/media/soundtrigger/Properties.h>
#include <aidl/android/media/soundtrigger/RecognitionConfig.h>
#include <aidl/android/media/soundtrigger/SoundModel.h>
#include <aidl/android/media/soundtrigger/Status.h>
#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#include <android/binder_process.h>
#include <android/binder_stability.h>
#include <android/binder_status.h>
#include <android/log.h>

#include <memory>
#include <optional>
#include <string>

#define LOG_TAG "pchm30_soft_soundtrigger"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

using ::aidl::android::hardware::soundtrigger3::BnSoundTriggerHw;
using ::aidl::android::hardware::soundtrigger3::ISoundTriggerHwCallback;
using ::aidl::android::hardware::soundtrigger3::ISoundTriggerHwGlobalCallback;
using ::aidl::android::media::soundtrigger::ModelParameter;
using ::aidl::android::media::soundtrigger::ModelParameterRange;
using ::aidl::android::media::soundtrigger::PhraseSoundModel;
using ::aidl::android::media::soundtrigger::Properties;
using ::aidl::android::media::soundtrigger::RecognitionConfig;
using ::aidl::android::media::soundtrigger::SoundModel;
using ::aidl::android::media::soundtrigger::Status;
using ::ndk::ScopedAStatus;

class SoftSoundTriggerHw : public BnSoundTriggerHw {
  public:
    ScopedAStatus getProperties(Properties* _aidl_return) override {
        if (!_aidl_return) return ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
        Properties p{};
        p.implementor = "PCHM30 Mainline 6.12";
        p.description = "PCHM30 Soft SoundTrigger3 Stub HAL";
        p.version = 1;
        p.uuid = "00000000-0000-0000-0000-000000000001";
        p.supportedModelArch = "";
        p.maxSoundModels = 0;
        p.maxKeyPhrases = 0;
        p.maxUsers = 0;
        p.recognitionModes = 0;
        p.captureTransition = false;
        p.maxBufferMs = 0;
        p.concurrentCapture = false;
        p.triggerInEvent = false;
        p.powerConsumptionMw = 0;
        p.audioCapabilities = 0;
        *_aidl_return = std::move(p);
        return ScopedAStatus::ok();
    }

    ScopedAStatus registerGlobalCallback(
            const std::shared_ptr<ISoundTriggerHwGlobalCallback>& /*callback*/) override {
        return ScopedAStatus::ok();
    }

    ScopedAStatus loadSoundModel(const SoundModel& /*soundModel*/,
                                 const std::shared_ptr<ISoundTriggerHwCallback>& /*callback*/,
                                 int32_t* _aidl_return) override {
        if (_aidl_return) *_aidl_return = 0;
        return ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(Status::OPERATION_NOT_SUPPORTED));
    }

    ScopedAStatus loadPhraseSoundModel(const PhraseSoundModel& /*soundModel*/,
                                       const std::shared_ptr<ISoundTriggerHwCallback>& /*callback*/,
                                       int32_t* _aidl_return) override {
        if (_aidl_return) *_aidl_return = 0;
        return ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(Status::OPERATION_NOT_SUPPORTED));
    }

    ScopedAStatus unloadSoundModel(int32_t /*modelHandle*/) override {
        return ScopedAStatus::ok();
    }

    ScopedAStatus startRecognition(int32_t /*modelHandle*/, int32_t /*deviceHandle*/,
                                   int32_t /*ioHandle*/,
                                   const RecognitionConfig& /*config*/) override {
        return ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(Status::OPERATION_NOT_SUPPORTED));
    }

    ScopedAStatus stopRecognition(int32_t /*modelHandle*/) override {
        return ScopedAStatus::ok();
    }

    ScopedAStatus forceRecognitionEvent(int32_t /*modelHandle*/) override {
        return ScopedAStatus::ok();
    }

    ScopedAStatus queryParameter(int32_t /*modelHandle*/, ModelParameter /*modelParam*/,
                                 std::optional<ModelParameterRange>* _aidl_return) override {
        if (_aidl_return) _aidl_return->reset();
        return ScopedAStatus::ok();
    }

    ScopedAStatus getParameter(int32_t /*modelHandle*/, ModelParameter /*modelParam*/,
                               int32_t* _aidl_return) override {
        if (_aidl_return) *_aidl_return = 0;
        return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ScopedAStatus setParameter(int32_t /*modelHandle*/, ModelParameter /*modelParam*/,
                               int32_t /*value*/) override {
        return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
};

// v49 Standby Optimization: inert VINTF-stability raw AIDL stubs that silence the 1Hz
// servicemanager/init/logd lazy-service storm from ColorOS SurfaceFlinger
// (IDisplayColorFeature/default) and system_server FaceService (IVirtualHal/virtual),
// eliminating ~62,500 unnecessary wakeups per night with zero extra daemons!
void* noopStubOnCreate(void* args) { return args; }
void noopStubOnDestroy(void* /*userData*/) {}

binder_status_t noopStubOnTransact(AIBinder* /*binder*/, transaction_code_t code,
                                   const AParcel* /*in*/, AParcel* out) {
    // AIDL generated version/hash meta-transactions
    constexpr transaction_code_t kGetInterfaceVersion = FIRST_CALL_TRANSACTION + 16777214;
    constexpr transaction_code_t kGetInterfaceHash = FIRST_CALL_TRANSACTION + 16777213;
    if (code == kGetInterfaceVersion) {
        AParcel_writeInt32(out, 0);  // EX_NONE
        AParcel_writeInt32(out, 1);  // version 1
        return STATUS_OK;
    }
    if (code == kGetInterfaceHash) {
        AParcel_writeInt32(out, 0);  // EX_NONE
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    AStatus* st = AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    binder_status_t rc = AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
    return rc;
}

binder_status_t vfaceStubOnTransact(AIBinder* /*binder*/, transaction_code_t code,
                                    const AParcel* /*in*/, AParcel* out) {
    constexpr transaction_code_t kGetInterfaceVersion = FIRST_CALL_TRANSACTION + 16777214;
    constexpr transaction_code_t kGetInterfaceHash = FIRST_CALL_TRANSACTION + 16777213;
    if (code == kGetInterfaceVersion) {
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1);
        return STATUS_OK;
    }
    if (code == kGetInterfaceHash) {
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    // FaceSensorConfigurations::getIFace() calls IVirtualHal::getFaceHal() and handles
    // a null IFace cleanly (whereas EX_UNSUPPORTED_OPERATION throws an uncaught Java
    // UnsupportedOperationException in BiometricServiceRegistry!). Return EX_NONE + null binder.
    AParcel_writeInt32(out, 0);  // EX_NONE
    AParcel_writeStrongBinder(out, nullptr);
    return STATUS_OK;
}

AIBinder* registerNoopVintfStub(const char* descriptor, const char* instance,
                                AIBinder_Class_onTransact on_transact) {
    AIBinder_Class* cls = AIBinder_Class_define(descriptor, noopStubOnCreate,
                                                noopStubOnDestroy, on_transact);
    if (!cls) return nullptr;
    AIBinder* binder = AIBinder_new(cls, nullptr);
    if (!binder) return nullptr;
    AIBinder_markVintfStability(binder);
    const std::string full = std::string(descriptor) + "/" + instance;
    binder_status_t st = AServiceManager_addService(binder, full.c_str());
    ALOGI("addService(%s) [v49b 1Hz-storm silencer] -> %d", full.c_str(), static_cast<int>(st));
    return binder;
}

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    auto svc_def = ndk::SharedRefBase::make<SoftSoundTriggerHw>();
    const std::string inst_def = std::string(SoftSoundTriggerHw::descriptor) + "/default";
    binder_status_t st1 = AServiceManager_addService(svc_def->asBinder().get(), inst_def.c_str());
    ALOGI("addService(%s) -> %d", inst_def.c_str(), static_cast<int>(st1));

    auto svc_mock = ndk::SharedRefBase::make<SoftSoundTriggerHw>();
    const std::string inst_mock = std::string(SoftSoundTriggerHw::descriptor) + "/mock";
    binder_status_t st2 = AServiceManager_addService(svc_mock->asBinder().get(), inst_mock.c_str());
    ALOGI("addService(%s) -> %d", inst_mock.c_str(), static_cast<int>(st2));

    // Keep strong binder refs alive for process lifetime
    AIBinder* color_stub = registerNoopVintfStub(
        "vendor.oplus.hardware.displaycolorfeature.IDisplayColorFeature", "default",
        noopStubOnTransact);
    AIBinder* vface_stub = registerNoopVintfStub(
        "android.hardware.biometrics.face.virtualhal.IVirtualHal", "virtual",
        vfaceStubOnTransact);
    (void)color_stub;
    (void)vface_stub;

    if (st1 != STATUS_OK && st2 != STATUS_OK) {
        ALOGE("Failed to register SoundTrigger3 service!");
        return 1;
    }

    ABinderProcess_joinThreadPool();
    return 0;
}
