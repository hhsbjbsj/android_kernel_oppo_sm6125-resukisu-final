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
#include <android/binder_manager.h>
#include <android/binder_process.h>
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

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    ABinderProcess_startThreadPool();

    auto svc_def = ndk::SharedRefBase::make<SoftSoundTriggerHw>();
    const std::string inst_def = std::string(SoftSoundTriggerHw::descriptor) + "/default";
    binder_status_t st1 = AServiceManager_addService(svc_def->asBinder().get(), inst_def.c_str());
    ALOGI("addService(%s) -> %d", inst_def.c_str(), static_cast<int>(st1));

    auto svc_mock = ndk::SharedRefBase::make<SoftSoundTriggerHw>();
    const std::string inst_mock = std::string(SoftSoundTriggerHw::descriptor) + "/mock";
    binder_status_t st2 = AServiceManager_addService(svc_mock->asBinder().get(), inst_mock.c_str());
    ALOGI("addService(%s) -> %d", inst_mock.c_str(), static_cast<int>(st2));

    if (st1 != STATUS_OK && st2 != STATUS_OK) {
        ALOGE("Failed to register SoundTrigger3 service!");
        return 1;
    }

    ABinderProcess_joinThreadPool();
    return 0;
}
