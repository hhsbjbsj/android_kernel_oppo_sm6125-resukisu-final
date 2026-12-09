// cam_provider_service.cpp — Open-Source Android 17 AIDL ICameraProvider V3 for OPPO A11x (PCHM30 / SM6125 CAMSS)
// Drives real Linux 6.12 Media Controller + V4L2 MPLANE (hi846 -> CSIPHY0 -> CSID0 -> ISPIF0 -> VFE0_RDI0 -> /dev/video0)
// with fast Software ISP (RAW10 unpack + Bayer debayer + Gray-World AWB + Auto-Exposure + JPEG encode) writing directly
// into Gralloc5 pchm30_handle_t dmabufs (NV12 / NV21 / YV12 / RGBA8888 / JPEG BLOB).

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/media.h>
#include <linux/v4l2-mediabus.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>

#include <aidl/android/hardware/camera/common/CameraDeviceStatus.h>
#include <aidl/android/hardware/camera/common/CameraResourceCost.h>
#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/common/VendorTagSection.h>
#include <aidl/android/hardware/camera/device/BnCameraDevice.h>
#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/device/BufferCache.h>
#include <aidl/android/hardware/camera/device/BufferStatus.h>
#include <aidl/android/hardware/camera/device/CameraMetadata.h>
#include <aidl/android/hardware/camera/device/CaptureRequest.h>
#include <aidl/android/hardware/camera/device/CaptureResult.h>
#include <aidl/android/hardware/camera/device/ConfigureStreamsRet.h>
#include <aidl/android/hardware/camera/device/HalStream.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceCallback.h>
#include <aidl/android/hardware/camera/device/NotifyMsg.h>
#include <aidl/android/hardware/camera/device/RequestTemplate.h>
#include <aidl/android/hardware/camera/device/ShutterMsg.h>
#include <aidl/android/hardware/camera/device/Stream.h>
#include <aidl/android/hardware/camera/device/StreamBuffer.h>
#include <aidl/android/hardware/camera/device/StreamConfiguration.h>
#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>
#include <aidl/android/hardware/camera/provider/ICameraProviderCallback.h>
#include <aidl/android/hardware/common/NativeHandle.h>
#include <aidl/android/hardware/common/fmq/MQDescriptor.h>
#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>

#include <system/camera_metadata.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include "pchm30_handle.h"

#define LOG_TAG "pchm30_cam_provider"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace aidl_prov = aidl::android::hardware::camera::provider;
namespace aidl_dev  = aidl::android::hardware::camera::device;
namespace aidl_cam  = aidl::android::hardware::camera::common;
namespace aidl_gfx  = aidl::android::hardware::graphics::common;
namespace aidl_cmn  = aidl::android::hardware::common;
namespace aidl_fmq  = aidl::android::hardware::common::fmq;

using ndk::ScopedAStatus;

static constexpr const char* kProviderName = "android.hardware.camera.provider.ICameraProvider/internal/0";
static constexpr const char* kCam0Id       = "device@1.3/internal/0";
static constexpr const char* kCam1Id       = "device@1.3/internal/1";

static int64_t monotonic_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

static int xioctl(int fd, unsigned long req, void* arg) {
    int r;
    do { r = ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
    return r;
}

static ScopedAStatus camStatus(aidl_cam::Status s) {
    if (s == aidl_cam::Status::OK) return ScopedAStatus::ok();
    return ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(s));
}

// ============================================================================
// Camera Metadata Builder (wraps AOSP system/media/camera camera_metadata_t)
// ============================================================================
class MetaBuilder {
public:
    MetaBuilder(size_t entries = 256, size_t data_bytes = 8192) {
        m_ = allocate_camera_metadata(entries, data_bytes);
    }
    ~MetaBuilder() {
        if (m_) free_camera_metadata(m_);
    }
    void addU8(uint32_t tag, std::initializer_list<uint8_t> vals) {
        std::vector<uint8_t> v(vals);
        add_camera_metadata_entry(m_, tag, v.data(), v.size());
    }
    void addI32(uint32_t tag, std::initializer_list<int32_t> vals) {
        std::vector<int32_t> v(vals);
        add_camera_metadata_entry(m_, tag, v.data(), v.size());
    }
    void addI32Vec(uint32_t tag, const std::vector<int32_t>& v) {
        add_camera_metadata_entry(m_, tag, v.data(), v.size());
    }
    void addI64(uint32_t tag, std::initializer_list<int64_t> vals) {
        std::vector<int64_t> v(vals);
        add_camera_metadata_entry(m_, tag, v.data(), v.size());
    }
    void addI64Vec(uint32_t tag, const std::vector<int64_t>& v) {
        add_camera_metadata_entry(m_, tag, v.data(), v.size());
    }
    void addF32(uint32_t tag, std::initializer_list<float> vals) {
        std::vector<float> v(vals);
        add_camera_metadata_entry(m_, tag, v.data(), v.size());
    }
    void addRat(uint32_t tag, std::initializer_list<camera_metadata_rational_t> vals) {
        std::vector<camera_metadata_rational_t> v(vals);
        add_camera_metadata_entry(m_, tag, v.data(), v.size());
    }
    aidl_dev::CameraMetadata build() {
        sort_camera_metadata(m_);
        size_t sz = get_camera_metadata_size(m_);
        aidl_dev::CameraMetadata out;
        out.metadata.resize(sz);
        memcpy(out.metadata.data(), m_, sz);
        return out;
    }
private:
    camera_metadata_t* m_ = nullptr;
};

static aidl_dev::CameraMetadata buildStaticCharacteristics(bool is_front) {
    MetaBuilder mb(256, 16384);

    // Hardware level & capabilities
    mb.addU8(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, {ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED});
    mb.addU8(ANDROID_REQUEST_AVAILABLE_CAPABILITIES, {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});
    mb.addI32(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {0, 3, 1}); // raw=0, proc=3, stall=1
    mb.addI32(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, {0});
    mb.addI32(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, {1});
    mb.addU8(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, {4});

    // Lens & sensor geometry
    // Rear (internal/0): HI846 8MP binned 1632x1224 -> 816x612 SoftISP
    // Front (internal/1): S5K3P9SP 16MP binned 2320x1744 -> 1160x872 SoftISP
    const int32_t sens_w = is_front ? 2320 : 1632;
    const int32_t sens_h = is_front ? 1744 : 1224;
    mb.addU8(ANDROID_LENS_FACING, {uint8_t(is_front ? ANDROID_LENS_FACING_FRONT : ANDROID_LENS_FACING_BACK)});
    mb.addF32(ANDROID_LENS_INFO_AVAILABLE_APERTURES, {is_front ? 2.0f : 2.3f});
    mb.addF32(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, {is_front ? 3.41f : 1.66f});
    mb.addF32(ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, {0.0f});
    mb.addU8(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    mb.addF32(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, {0.5f});
    mb.addF32(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, {0.0f}); // Fixed focus
    mb.addU8(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, {ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED});

    mb.addI32(ANDROID_SENSOR_ORIENTATION, {is_front ? 270 : 90});
    mb.addI32(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, {0, 0, sens_w, sens_h});
    mb.addI32(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, {0, 0, sens_w, sens_h});
    mb.addI32(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {sens_w, sens_h});
    mb.addF32(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, {is_front ? 4.64f : 3.67f, is_front ? 3.49f : 2.75f});
    mb.addI32(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE, {100, 1600});
    mb.addI64(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE, {100000LL, 100000000LL});
    mb.addI64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, {100000000LL});
    mb.addU8(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, {ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN});
    mb.addI32(ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY, {1600});
    mb.addI32(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES, {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});

    // Supported stream configurations (format, width, height, OUTPUT=0)
    std::vector<std::pair<int32_t, int32_t>> sizes;
    if (is_front) sizes.push_back({2320, 1744});
    sizes.push_back({1632, 1224});
    sizes.push_back({1280, 960});
    sizes.push_back({1280, 720});
    sizes.push_back({800, 600});
    sizes.push_back({640, 480});
    sizes.push_back({320, 240});
    const int32_t fmts[] = {
        PCHM30_FMT_IMPLEMENTATION_DEFINED, // 34
        PCHM30_FMT_YCBCR_420_888,          // 35
        PCHM30_FMT_BLOB                    // 33 (JPEG)
    };
    std::vector<int32_t> stream_cfgs;
    std::vector<int64_t> min_durs;
    std::vector<int64_t> stall_durs;
    for (int32_t f : fmts) {
        for (const auto& s : sizes) {
            stream_cfgs.push_back(f);
            stream_cfgs.push_back(s.first);
            stream_cfgs.push_back(s.second);
            stream_cfgs.push_back(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);

            min_durs.push_back(f);
            min_durs.push_back(s.first);
            min_durs.push_back(s.second);
            min_durs.push_back(33333333LL); // 30fps

            stall_durs.push_back(f);
            stall_durs.push_back(s.first);
            stall_durs.push_back(s.second);
            stall_durs.push_back(f == PCHM30_FMT_BLOB ? 50000000LL : 0LL);
        }
    }
    mb.addI32Vec(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, stream_cfgs);
    mb.addI64Vec(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, min_durs);
    mb.addI64Vec(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stall_durs);
    mb.addF32(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, {4.0f});
    mb.addU8(ANDROID_SCALER_CROPPING_TYPE, {ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY});

    // Control / 3A
    mb.addU8(ANDROID_CONTROL_AVAILABLE_MODES, {ANDROID_CONTROL_MODE_OFF, ANDROID_CONTROL_MODE_AUTO});
    mb.addU8(ANDROID_CONTROL_AE_AVAILABLE_MODES, {ANDROID_CONTROL_AE_MODE_OFF, ANDROID_CONTROL_AE_MODE_ON});
    mb.addI32(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, {15, 30, 30, 30});
    mb.addI32(ANDROID_CONTROL_AE_COMPENSATION_RANGE, {-6, 6});
    mb.addRat(ANDROID_CONTROL_AE_COMPENSATION_STEP, {{1, 3}});
    mb.addU8(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, {
        ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF,
        ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ,
        ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ,
        ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO
    });
    mb.addU8(ANDROID_CONTROL_AE_LOCK_AVAILABLE, {ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE});
    mb.addU8(ANDROID_CONTROL_AF_AVAILABLE_MODES, {ANDROID_CONTROL_AF_MODE_OFF});
    mb.addU8(ANDROID_CONTROL_AWB_AVAILABLE_MODES, {ANDROID_CONTROL_AWB_MODE_OFF, ANDROID_CONTROL_AWB_MODE_AUTO});
    mb.addU8(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, {ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE});
    mb.addU8(ANDROID_CONTROL_AVAILABLE_EFFECTS, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    mb.addU8(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    mb.addU8(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    mb.addI32(ANDROID_CONTROL_MAX_REGIONS, {0, 0, 0});
    mb.addF32(ANDROID_CONTROL_ZOOM_RATIO_RANGE, {1.0f, 4.0f});

    // Flash / JPEG / Sync / Stats
    mb.addU8(ANDROID_FLASH_INFO_AVAILABLE, {ANDROID_FLASH_INFO_AVAILABLE_FALSE});
    mb.addI32(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, {0, 0, 160, 120});
    mb.addI32(ANDROID_JPEG_MAX_SIZE, {4 * 1024 * 1024});
    mb.addI32(ANDROID_SYNC_MAX_LATENCY, {ANDROID_SYNC_MAX_LATENCY_UNKNOWN});
    mb.addU8(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    mb.addI32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, {0});
    mb.addU8(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, {ANDROID_NOISE_REDUCTION_MODE_OFF});
    mb.addU8(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF});
    mb.addU8(ANDROID_SHADING_AVAILABLE_MODES, {ANDROID_SHADING_MODE_OFF});
    mb.addU8(ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES, {ANDROID_HOT_PIXEL_MODE_OFF});
    mb.addU8(ANDROID_EDGE_AVAILABLE_EDGE_MODES, {ANDROID_EDGE_MODE_OFF});

    // Advertise available request/result/characteristics keys
    std::vector<int32_t> req_keys = {
        ANDROID_CONTROL_MODE, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
        ANDROID_CONTROL_ZOOM_RATIO, ANDROID_FLASH_MODE, ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_ORIENTATION, ANDROID_JPEG_THUMBNAIL_SIZE, ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_SCALER_CROP_REGION, ANDROID_STATISTICS_FACE_DETECT_MODE,
    };
    mb.addI32Vec(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, req_keys);

    std::vector<int32_t> res_keys = req_keys;
    res_keys.push_back(ANDROID_SENSOR_TIMESTAMP);
    res_keys.push_back(ANDROID_SENSOR_EXPOSURE_TIME);
    res_keys.push_back(ANDROID_SENSOR_SENSITIVITY);
    res_keys.push_back(ANDROID_CONTROL_AE_STATE);
    res_keys.push_back(ANDROID_CONTROL_AF_STATE);
    res_keys.push_back(ANDROID_CONTROL_AWB_STATE);
    res_keys.push_back(ANDROID_FLASH_STATE);
    res_keys.push_back(ANDROID_LENS_STATE);
    res_keys.push_back(ANDROID_LENS_FOCAL_LENGTH);
    res_keys.push_back(ANDROID_LENS_APERTURE);
    mb.addI32Vec(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, res_keys);

    std::vector<int32_t> char_keys = {
        ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
        ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS,
        ANDROID_REQUEST_PARTIAL_RESULT_COUNT, ANDROID_REQUEST_PIPELINE_MAX_DEPTH,
        ANDROID_LENS_FACING, ANDROID_LENS_INFO_AVAILABLE_APERTURES, ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS,
        ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
        ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE,
        ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
        ANDROID_SENSOR_ORIENTATION, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_PHYSICAL_SIZE, ANDROID_SENSOR_INFO_SENSITIVITY_RANGE,
        ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE, ANDROID_SENSOR_INFO_MAX_FRAME_DURATION,
        ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY,
        ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
        ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM,
        ANDROID_SCALER_CROPPING_TYPE, ANDROID_CONTROL_AVAILABLE_MODES, ANDROID_CONTROL_AE_AVAILABLE_MODES,
        ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, ANDROID_CONTROL_AE_COMPENSATION_RANGE,
        ANDROID_CONTROL_AE_COMPENSATION_STEP, ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
        ANDROID_CONTROL_AE_LOCK_AVAILABLE, ANDROID_CONTROL_AF_AVAILABLE_MODES,
        ANDROID_CONTROL_AWB_AVAILABLE_MODES, ANDROID_CONTROL_AWB_LOCK_AVAILABLE,
        ANDROID_CONTROL_AVAILABLE_EFFECTS, ANDROID_CONTROL_AVAILABLE_SCENE_MODES,
        ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, ANDROID_CONTROL_MAX_REGIONS,
        ANDROID_CONTROL_ZOOM_RATIO_RANGE, ANDROID_FLASH_INFO_AVAILABLE,
        ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, ANDROID_JPEG_MAX_SIZE, ANDROID_SYNC_MAX_LATENCY,
        ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, ANDROID_STATISTICS_INFO_MAX_FACE_COUNT,
    };
    mb.addI32Vec(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, char_keys);

    return mb.build();
}

static aidl_dev::CameraMetadata buildDefaultRequest(aidl_dev::RequestTemplate tpl, bool is_front) {
    MetaBuilder mb(64, 2048);
    uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    switch (tpl) {
        case aidl_dev::RequestTemplate::STILL_CAPTURE: intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE; break;
        case aidl_dev::RequestTemplate::VIDEO_RECORD:  intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD; break;
        case aidl_dev::RequestTemplate::VIDEO_SNAPSHOT:intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT; break;
        case aidl_dev::RequestTemplate::ZERO_SHUTTER_LAG: intent = ANDROID_CONTROL_CAPTURE_INTENT_ZERO_SHUTTER_LAG; break;
        case aidl_dev::RequestTemplate::MANUAL:        intent = ANDROID_CONTROL_CAPTURE_INTENT_MANUAL; break;
        default: break;
    }
    mb.addU8(ANDROID_CONTROL_CAPTURE_INTENT, {intent});
    mb.addU8(ANDROID_CONTROL_MODE, {ANDROID_CONTROL_MODE_AUTO});
    mb.addU8(ANDROID_CONTROL_AE_MODE, {ANDROID_CONTROL_AE_MODE_ON});
    mb.addI32(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, {15, 30});
    mb.addI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, {0});
    mb.addU8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    mb.addU8(ANDROID_CONTROL_AF_MODE, {ANDROID_CONTROL_AF_MODE_OFF});
    mb.addU8(ANDROID_CONTROL_AWB_MODE, {ANDROID_CONTROL_AWB_MODE_AUTO});
    mb.addU8(ANDROID_CONTROL_EFFECT_MODE, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    mb.addU8(ANDROID_CONTROL_SCENE_MODE, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    mb.addU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    mb.addF32(ANDROID_CONTROL_ZOOM_RATIO, {1.0f});
    mb.addU8(ANDROID_FLASH_MODE, {ANDROID_FLASH_MODE_OFF});
    mb.addU8(ANDROID_JPEG_QUALITY, {90});
    mb.addI32(ANDROID_JPEG_ORIENTATION, {0});
    mb.addI32(ANDROID_JPEG_THUMBNAIL_SIZE, {0, 0});
    mb.addU8(ANDROID_JPEG_THUMBNAIL_QUALITY, {80});
    mb.addI32(ANDROID_SCALER_CROP_REGION, {0, 0, is_front ? 2320 : 1632, is_front ? 1744 : 1224});
    mb.addU8(ANDROID_STATISTICS_FACE_DETECT_MODE, {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    return mb.build();
}

static aidl_dev::CameraMetadata buildCaptureResultMeta(int64_t ts_ns, bool is_front) {
    MetaBuilder mb(64, 2048);
    mb.addI64(ANDROID_SENSOR_TIMESTAMP, {ts_ns});
    mb.addI64(ANDROID_SENSOR_EXPOSURE_TIME, {16000000LL});
    mb.addI32(ANDROID_SENSOR_SENSITIVITY, {200});
    mb.addU8(ANDROID_CONTROL_MODE, {ANDROID_CONTROL_MODE_AUTO});
    mb.addU8(ANDROID_CONTROL_AE_MODE, {ANDROID_CONTROL_AE_MODE_ON});
    mb.addU8(ANDROID_CONTROL_AE_STATE, {ANDROID_CONTROL_AE_STATE_CONVERGED});
    mb.addI32(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, {15, 30});
    mb.addI32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, {0});
    mb.addU8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    mb.addU8(ANDROID_CONTROL_AF_MODE, {ANDROID_CONTROL_AF_MODE_OFF});
    mb.addU8(ANDROID_CONTROL_AF_STATE, {ANDROID_CONTROL_AF_STATE_INACTIVE});
    mb.addU8(ANDROID_CONTROL_AWB_MODE, {ANDROID_CONTROL_AWB_MODE_AUTO});
    mb.addU8(ANDROID_CONTROL_AWB_STATE, {ANDROID_CONTROL_AWB_STATE_CONVERGED});
    mb.addU8(ANDROID_CONTROL_CAPTURE_INTENT, {ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW});
    mb.addU8(ANDROID_CONTROL_EFFECT_MODE, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    mb.addU8(ANDROID_CONTROL_SCENE_MODE, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    mb.addU8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    mb.addF32(ANDROID_CONTROL_ZOOM_RATIO, {1.0f});
    mb.addU8(ANDROID_FLASH_MODE, {ANDROID_FLASH_MODE_OFF});
    mb.addU8(ANDROID_FLASH_STATE, {ANDROID_FLASH_STATE_UNAVAILABLE});
    mb.addU8(ANDROID_LENS_STATE, {ANDROID_LENS_STATE_STATIONARY});
    mb.addF32(ANDROID_LENS_FOCAL_LENGTH, {is_front ? 3.41f : 1.66f});
    mb.addF32(ANDROID_LENS_APERTURE, {is_front ? 2.0f : 2.3f});
    mb.addI32(ANDROID_SCALER_CROP_REGION, {0, 0, is_front ? 2320 : 1632, is_front ? 1744 : 1224});
    mb.addU8(ANDROID_STATISTICS_FACE_DETECT_MODE, {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    mb.addU8(ANDROID_JPEG_QUALITY, {90});
    mb.addI32(ANDROID_JPEG_ORIENTATION, {0});
    mb.addI32(ANDROID_JPEG_THUMBNAIL_SIZE, {0, 0});
    mb.addU8(ANDROID_JPEG_THUMBNAIL_QUALITY, {80});
    return mb.build();
}

// ============================================================================
// Live V4L2 + Media Controller + SoftISP Capture Engine (Rear HI846 + Front S5K3P9SP)
// ============================================================================
class V4L2CamEngine {
public:
    enum class BayerOrder { GBRG, GRBG, RGGB };

    struct SensorSpec {
        bool is_front;
        const char* entity_prefix;
        uint32_t raw_w;
        uint32_t raw_h;
        uint32_t rgb_w;
        uint32_t rgb_h;
        uint32_t mbus_code;
        uint32_t v4l2_pixfmt;
        BayerOrder bayer;
        bool rot180;
        int exp_min;
        int exp_max;
        int exp_init;
        int exp_step;
        int gain_min;
        int gain_max;
        int gain_step;
        int gain_init;
    };

    static constexpr SensorSpec kRearSpec = {
        false, "hi846", 1632, 1224, 816, 612,
        MEDIA_BUS_FMT_SGBRG10_1X10, V4L2_PIX_FMT_SGBRG10P,
        BayerOrder::GBRG, true,
        40, 2500, 1800, 160,
        0, 240, 16, 64
    };
    static constexpr SensorSpec kFrontSpec = {
        true, "s5k3p9sp", 2320, 1744, 1160, 872,
        MEDIA_BUS_FMT_SRGGB10_1X10, V4L2_PIX_FMT_SRGGB10P,
        BayerOrder::GRBG, false,
        16, 1840, 900, 120,
        32, 512, 24, 64
    };

    V4L2CamEngine() {
        for (int i = 0; i < 1024; ++i) {
            float v = std::max(0.0f, float(i - 64) / 959.0f);
            gamma_lut_[i] = uint8_t(std::min(255.0f, std::round(std::pow(v, 1.0f / 2.2f) * 255.0f)));
        }
        latest_w_ = kRearSpec.rgb_w;
        latest_h_ = kRearSpec.rgb_h;
        latest_rgb_.resize(latest_w_ * latest_h_ * 3, 64);
    }

    ~V4L2CamEngine() { stop(); }

    bool start(bool want_front) {
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        if (running_.load()) {
            if (want_front_ == want_front) return true;
            running_.store(false);
            if (worker_.joinable()) worker_.join();
        }
        want_front_ = want_front;
        running_.store(true);
        worker_ = std::thread(&V4L2CamEngine::runLoop, this);
        return true;
    }

    void stop() {
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        if (!running_.load()) return;
        running_.store(false);
        if (worker_.joinable()) worker_.join();
    }

    // Waits briefly for next fresh frame (or returns latest) with matching dimensions
    int64_t getLatestRgb(std::vector<uint8_t>& dst, uint32_t& out_w, uint32_t& out_h, uint64_t& last_seq) {
        std::unique_lock<std::mutex> lk(frame_mu_);
        frame_cv_.wait_for(lk, std::chrono::milliseconds(60), [&]() {
            return frame_seq_ != last_seq || !running_.load();
        });
        last_seq = frame_seq_;
        dst = latest_rgb_;
        out_w = latest_w_;
        out_h = latest_h_;
        return frame_ts_ns_ ? frame_ts_ns_ : monotonic_ns();
    }

private:
    struct Entity {
        uint32_t id = 0;
        std::string name;
        std::string devpath;
    };

    static std::string findDevnode(uint32_t maj, uint32_t min) {
        char lp[128], tgt[256];
        snprintf(lp, sizeof(lp), "/sys/dev/char/%u:%u", maj, min);
        ssize_t n = readlink(lp, tgt, sizeof(tgt) - 1);
        if (n > 0) {
            tgt[n] = 0;
            const char* b = strrchr(tgt, '/');
            if (b) return std::string("/dev/") + (b + 1);
        }
        return "";
    }

    static int setupLink(int mfd, const Entity& s, uint16_t sp, const Entity& d, uint16_t dp, bool enable) {
        struct media_link_desc l{};
        l.source.entity = s.id; l.source.index = sp; l.source.flags = MEDIA_PAD_FL_SOURCE;
        l.sink.entity = d.id;   l.sink.index = dp;   l.sink.flags = MEDIA_PAD_FL_SINK;
        l.flags = enable ? MEDIA_LNK_FL_ENABLED : 0;
        return xioctl(mfd, MEDIA_IOC_SETUP_LINK, &l);
    }

    static void setSubdevFmt(const Entity& e, uint32_t pad, uint32_t w, uint32_t h, uint32_t code) {
        if (e.devpath.empty()) return;
        int fd = open(e.devpath.c_str(), O_RDWR);
        if (fd < 0) return;
        struct v4l2_subdev_format f{};
        f.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        f.pad = pad;
        f.format.width = w;
        f.format.height = h;
        f.format.code = code;
        f.format.field = V4L2_FIELD_NONE;
        xioctl(fd, VIDIOC_SUBDEV_S_FMT, &f);
        close(fd);
    }

    // Fast MIPI RAW10 (SGBRG10P or SRGGB10P) -> half-res RGB888 with smooth Gray-World AWB + AE luma stats
    float debayerAndStats(const uint8_t* raw, uint32_t stride, const SensorSpec& sp, std::vector<uint8_t>& rgb) {
        const uint32_t rgbW = sp.rgb_w;
        const uint32_t rgbH = sp.rgb_h;
        rgb.resize(rgbW * rgbH * 3);
        uint64_t sumR = 1, sumG = 1, sumB = 1;
        uint64_t lumaSum = 0;

        float gR = awb_r_;
        float gG = awb_g_;
        float gB = awb_b_;

        for (uint32_t by = 0; by < rgbH; ++by) {
            const uint8_t* r0 = raw + (by * 2) * stride;
            const uint8_t* r1 = raw + (by * 2 + 1) * stride;
            uint32_t dstY = sp.rot180 ? (rgbH - 1 - by) : by;
            uint8_t* out = rgb.data() + dstY * rgbW * 3;
            for (uint32_t bx = 0; bx < rgbW; bx += 2) {
                const uint8_t* p0 = r0 + (bx / 2) * 5;
                const uint8_t* p1 = r1 + (bx / 2) * 5;
                uint8_t l0 = p0[4], l1 = p1[4];

                int c00_0 = ((int(p0[0]) << 2) | ((l0 >> 0) & 3));
                int c01_0 = ((int(p0[1]) << 2) | ((l0 >> 2) & 3));
                int c10_0 = ((int(p1[0]) << 2) | ((l1 >> 0) & 3));
                int c11_0 = ((int(p1[1]) << 2) | ((l1 >> 2) & 3));

                int c00_1 = ((int(p0[2]) << 2) | ((l0 >> 4) & 3));
                int c01_1 = ((int(p0[3]) << 2) | ((l0 >> 6) & 3));
                int c10_1 = ((int(p1[2]) << 2) | ((l1 >> 4) & 3));
                int c11_1 = ((int(p1[3]) << 2) | ((l1 >> 6) & 3));

                int r_0, g_0, b_0, r_1, g_1, b_1;
                if (sp.bayer == BayerOrder::RGGB) {
                    // RGGB: row0 = R G, row1 = G B
                    r_0 = c00_0; g_0 = (c01_0 + c10_0) >> 1; b_0 = c11_0;
                    r_1 = c00_1; g_1 = (c01_1 + c10_1) >> 1; b_1 = c11_1;
                } else if (sp.bayer == BayerOrder::GRBG) {
                    // GRBG: row0 = G R, row1 = B G (verified on OPPO PCHM30 S5K3P9SP)
                    g_0 = (c00_0 + c11_0) >> 1; r_0 = c01_0; b_0 = c10_0;
                    g_1 = (c00_1 + c11_1) >> 1; r_1 = c01_1; b_1 = c10_1;
                } else {
                    // GBRG: row0 = G B, row1 = R G (verified on OPPO PCHM30 HI846)
                    g_0 = (c00_0 + c11_0) >> 1; b_0 = c01_0; r_0 = c10_0;
                    g_1 = (c00_1 + c11_1) >> 1; b_1 = c01_1; r_1 = c10_1;
                }

                int r0c = std::max(0, r_0 - 64), g0c = std::max(0, g_0 - 64), b0c = std::max(0, b_0 - 64);
                int r1c = std::max(0, r_1 - 64), g1c = std::max(0, g_1 - 64), b1c = std::max(0, b_1 - 64);

                if ((by & 7) == 0) {
                    sumR += r0c + r1c;
                    sumG += g0c + g1c;
                    sumB += b0c + b1c;
                }

                uint32_t dx0 = sp.rot180 ? ((rgbW - 1) - bx) : bx;
                uint32_t dx1 = sp.rot180 ? (dx0 - 1) : (bx + 1);

                int ir0 = std::min(1023, int(r0c * gR) + 64);
                int ig0 = std::min(1023, int(g0c * gG) + 64);
                int ib0 = std::min(1023, int(b0c * gB) + 64);
                out[dx0 * 3 + 0] = gamma_lut_[ir0];
                out[dx0 * 3 + 1] = gamma_lut_[ig0];
                out[dx0 * 3 + 2] = gamma_lut_[ib0];

                int ir1 = std::min(1023, int(r1c * gR) + 64);
                int ig1 = std::min(1023, int(g1c * gG) + 64);
                int ib1 = std::min(1023, int(b1c * gB) + 64);
                out[dx1 * 3 + 0] = gamma_lut_[ir1];
                out[dx1 * 3 + 1] = gamma_lut_[ig1];
                out[dx1 * 3 + 2] = gamma_lut_[ib1];

                if ((by & 7) == 0) {
                    lumaSum += out[dx0 * 3 + 1] + out[dx1 * 3 + 1];
                }
            }
        }

        double avg = (double(sumR) + double(sumG) + double(sumB)) / 3.0;
        if (avg > 5000.0) {
            float tR = std::clamp(float(avg / sumR), 0.7f, 2.2f);
            float tG = std::clamp(float(avg / sumG), 0.7f, 1.5f);
            float tB = std::clamp(float(avg / sumB), 0.7f, 2.2f);
            awb_r_ = awb_r_ * 0.85f + tR * 0.15f;
            awb_g_ = awb_g_ * 0.85f + tG * 0.15f;
            awb_b_ = awb_b_ * 0.85f + tB * 0.15f;
        }

        double samples = double((rgbH / 8) * rgbW);
        return float(lumaSum / std::max(1.0, samples));
    }

    void runLoop() {
        SensorSpec sp = want_front_ ? kFrontSpec : kRearSpec;
        if (!openPipeline(sp)) {
            if (sp.is_front) {
                ALOGW("Front S5K3P9SP unavailable; falling back to Rear HI846");
                sp = kRearSpec;
                if (!openPipeline(sp)) {
                    ALOGE("V4L2CamEngine fallback Rear HI846 openPipeline failed");
                    return;
                }
            } else {
                ALOGE("V4L2CamEngine openPipeline failed");
                return;
            }
        }

        awb_r_ = 1.2f; awb_g_ = 1.0f; awb_b_ = 1.3f;

        for (uint32_t i = 0; i < bufs_.size(); ++i) {
            struct v4l2_buffer b{};
            struct v4l2_plane pl{};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            b.memory = V4L2_MEMORY_MMAP;
            b.index = i;
            b.length = 1;
            b.m.planes = &pl;
            xioctl(vfd_, VIDIOC_QBUF, &b);
        }

        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (xioctl(vfd_, VIDIOC_STREAMON, &type) < 0) {
            ALOGE("STREAMON failed (%s): %s", sp.entity_prefix, strerror(errno));
            closePipeline();
            return;
        }
        ALOGI("V4L2CamEngine streaming %s (%s) %ux%u -> %ux%u RGB SoftISP",
              sp.entity_prefix, sp.is_front ? "FRONT" : "REAR", sp.raw_w, sp.raw_h, sp.rgb_w, sp.rgb_h);

        std::vector<uint8_t> tmp_rgb;
        int ae_tick = 0;
        while (running_.load()) {
            struct pollfd pfd{vfd_, POLLIN, 0};
            int pr = poll(&pfd, 1, 200);
            if (pr <= 0) continue;

            struct v4l2_buffer b{};
            struct v4l2_plane pl{};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            b.memory = V4L2_MEMORY_MMAP;
            b.length = 1;
            b.m.planes = &pl;
            if (xioctl(vfd_, VIDIOC_DQBUF, &b) < 0) continue;

            const uint8_t* raw = static_cast<const uint8_t*>(bufs_[b.index].ptr);
            float mean_luma = debayerAndStats(raw, stride_, sp, tmp_rgb);
            xioctl(vfd_, VIDIOC_QBUF, &b);

            int64_t ts = monotonic_ns();
            {
                std::lock_guard<std::mutex> lk(frame_mu_);
                latest_rgb_.swap(tmp_rgb);
                latest_w_ = sp.rgb_w;
                latest_h_ = sp.rgb_h;
                frame_ts_ns_ = ts;
                frame_seq_++;
            }
            frame_cv_.notify_all();

            // Smooth Auto-Exposure every 3 frames (target luma ~105/255)
            if (sfd_ >= 0 && (++ae_tick % 3) == 0) {
                if (mean_luma < 85.0f) {
                    if (cur_exp_ < sp.exp_max - 40) cur_exp_ = std::min(sp.exp_max, cur_exp_ + sp.exp_step);
                    else cur_gain_ = std::min(sp.gain_max, cur_gain_ + sp.gain_step);
                } else if (mean_luma > 135.0f) {
                    if (cur_gain_ > sp.gain_min) cur_gain_ = std::max(sp.gain_min, cur_gain_ - sp.gain_step);
                    else cur_exp_ = std::max(sp.exp_min, cur_exp_ - sp.exp_step);
                }
                struct v4l2_control c1{V4L2_CID_EXPOSURE, cur_exp_};
                xioctl(sfd_, VIDIOC_S_CTRL, &c1);
                int gval = sp.is_front ? cur_gain_ : (cur_gain_ & ~7);
                struct v4l2_control c2{V4L2_CID_ANALOGUE_GAIN, gval};
                xioctl(sfd_, VIDIOC_S_CTRL, &c2);
            }
        }

        xioctl(vfd_, VIDIOC_STREAMOFF, &type);
        closePipeline();
        ALOGI("V4L2CamEngine stopped & closed %s cleanly", sp.entity_prefix);
    }

    struct Buf { void* ptr = nullptr; size_t len = 0; };

    void closePipeline() {
        for (auto& b : bufs_) {
            if (b.ptr && b.ptr != MAP_FAILED) munmap(b.ptr, b.len);
        }
        bufs_.clear();
        if (vfd_ >= 0) { close(vfd_); vfd_ = -1; }
        if (sfd_ >= 0) { close(sfd_); sfd_ = -1; }
        if (mfd_ >= 0) { close(mfd_); mfd_ = -1; }
    }

    bool openPipeline(const SensorSpec& sp) {
        closePipeline();
        mfd_ = open("/dev/media0", O_RDWR);
        if (mfd_ < 0) {
            ALOGE("open /dev/media0 failed: %s", strerror(errno));
            return false;
        }
        std::vector<Entity> ents;
        struct media_entity_desc ed{};
        ed.id = MEDIA_ENT_ID_FLAG_NEXT;
        while (xioctl(mfd_, MEDIA_IOC_ENUM_ENTITIES, &ed) == 0) {
            Entity e{ed.id, ed.name, (ed.dev.major || ed.dev.minor) ? findDevnode(ed.dev.major, ed.dev.minor) : ""};
            ents.push_back(e);
            ed.id |= MEDIA_ENT_ID_FLAG_NEXT;
        }
        auto findEnt = [&](const char* pfx) -> const Entity* {
            for (const auto& e : ents) if (e.name.rfind(pfx, 0) == 0) return &e;
            return nullptr;
        };
        const Entity* hi846  = findEnt("hi846");
        const Entity* s5k    = findEnt("s5k3p9sp");
        const Entity* sensor = sp.is_front ? s5k : hi846;
        const Entity* other  = sp.is_front ? hi846 : s5k;
        const Entity* csiphy = findEnt("msm_csiphy0");
        const Entity* csid   = findEnt("msm_csid0");
        const Entity* ispif  = findEnt("msm_ispif0");
        const Entity* rdi    = findEnt("msm_vfe0_rdi0");
        const Entity* video  = findEnt("msm_vfe0_video0");
        if (!sensor || !csiphy || !csid || !ispif || !rdi || !video) {
            ALOGE("Missing CAMSS entity for %s (sensor=%p)", sp.entity_prefix, (void*)sensor);
            closePipeline();
            return false;
        }

        // Switch shared CSIPHY0 sink link cleanly: disable inactive sensor first, then enable active sensor
        if (other) setupLink(mfd_, *other, 0, *csiphy, 0, false);
        setupLink(mfd_, *sensor, 0, *csiphy, 0, true);
        setupLink(mfd_, *csiphy, 1, *csid,   0, true);
        setupLink(mfd_, *csid,   1, *ispif,  0, true);
        setupLink(mfd_, *ispif,  1, *rdi,    0, true);

        setSubdevFmt(*sensor, 0, sp.raw_w, sp.raw_h, sp.mbus_code);
        setSubdevFmt(*csiphy, 0, sp.raw_w, sp.raw_h, sp.mbus_code);
        setSubdevFmt(*csiphy, 1, sp.raw_w, sp.raw_h, sp.mbus_code);
        setSubdevFmt(*csid,   0, sp.raw_w, sp.raw_h, sp.mbus_code);
        setSubdevFmt(*csid,   1, sp.raw_w, sp.raw_h, sp.mbus_code);
        setSubdevFmt(*ispif,  0, sp.raw_w, sp.raw_h, sp.mbus_code);
        setSubdevFmt(*ispif,  1, sp.raw_w, sp.raw_h, sp.mbus_code);
        setSubdevFmt(*rdi,    0, sp.raw_w, sp.raw_h, sp.mbus_code);
        setSubdevFmt(*rdi,    1, sp.raw_w, sp.raw_h, sp.mbus_code);

        cur_exp_ = sp.exp_init;
        cur_gain_ = sp.gain_init;
        sfd_ = open(sensor->devpath.c_str(), O_RDWR);
        if (sfd_ >= 0) {
            struct v4l2_control c1{V4L2_CID_EXPOSURE, cur_exp_};
            xioctl(sfd_, VIDIOC_S_CTRL, &c1);
            struct v4l2_control c2{V4L2_CID_ANALOGUE_GAIN, cur_gain_};
            xioctl(sfd_, VIDIOC_S_CTRL, &c2);
        }

        vfd_ = open(video->devpath.c_str(), O_RDWR);
        if (vfd_ < 0) {
            ALOGE("open %s failed: %s", video->devpath.c_str(), strerror(errno));
            closePipeline();
            return false;
        }

        struct v4l2_format vf{};
        vf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        vf.fmt.pix_mp.width = sp.raw_w;
        vf.fmt.pix_mp.height = sp.raw_h;
        vf.fmt.pix_mp.pixelformat = sp.v4l2_pixfmt;
        vf.fmt.pix_mp.field = V4L2_FIELD_NONE;
        vf.fmt.pix_mp.num_planes = 1;
        if (xioctl(vfd_, VIDIOC_S_FMT, &vf) < 0) {
            ALOGE("VIDIOC_S_FMT (%s %ux%u) failed: %s", sp.entity_prefix, sp.raw_w, sp.raw_h, strerror(errno));
            closePipeline();
            return false;
        }
        stride_ = vf.fmt.pix_mp.plane_fmt[0].bytesperline;

        struct v4l2_requestbuffers req{};
        req.count = 4;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        req.memory = V4L2_MEMORY_MMAP;
        if (xioctl(vfd_, VIDIOC_REQBUFS, &req) < 0) {
            ALOGE("REQBUFS failed: %s", strerror(errno));
            closePipeline();
            return false;
        }

        bufs_.resize(req.count);
        for (uint32_t i = 0; i < req.count; ++i) {
            struct v4l2_buffer b{};
            struct v4l2_plane pl{};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            b.memory = V4L2_MEMORY_MMAP;
            b.index = i;
            b.length = 1;
            b.m.planes = &pl;
            if (xioctl(vfd_, VIDIOC_QUERYBUF, &b) < 0) break;
            bufs_[i].len = pl.length;
            bufs_[i].ptr = mmap(nullptr, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd_, pl.m.mem_offset);
        }
        return true;
    }

    int mfd_ = -1;
    int sfd_ = -1;
    int vfd_ = -1;
    uint32_t stride_ = 0;
    int cur_exp_ = 1800;
    int cur_gain_ = 64;
    bool want_front_ = false;
    std::vector<Buf> bufs_;

    uint8_t gamma_lut_[1024]{};
    float awb_r_ = 1.2f, awb_g_ = 1.0f, awb_b_ = 1.3f;
    std::mutex ctrl_mu_;
    std::atomic<bool> running_{false};
    std::thread worker_;

    std::mutex frame_mu_;
    std::condition_variable frame_cv_;
    std::vector<uint8_t> latest_rgb_;
    uint32_t latest_w_ = kRearSpec.rgb_w;
    uint32_t latest_h_ = kRearSpec.rgb_h;
    int64_t frame_ts_ns_ = 0;
    uint64_t frame_seq_ = 0;
};

// ============================================================================
// Pixel format converters (RGB888 816x612 -> Gralloc5 pchm30_handle_t dmabuf)
// ============================================================================
struct camera3_jpeg_blob_t {
    uint16_t jpeg_blob_id; // 0x00FF
    uint32_t jpeg_size;
};

static void stbi_vec_cb(void* ctx, void* data, int size) {
    auto* v = static_cast<std::vector<uint8_t>*>(ctx);
    const auto* p = static_cast<const uint8_t*>(data);
    v->insert(v->end(), p, p + size);
}

static bool writeRgbToGrallocBuffer(const std::vector<uint8_t>& src_rgb, uint32_t sw, uint32_t sh,
                                    int dmabuf_fd, const pchm30_handle_t& ph,
                                    uint32_t stream_w, uint32_t stream_h, int32_t stream_fmt,
                                    int32_t jpeg_orient = 0) {
    uint64_t map_size = pchm30_u64(ph.alloc_size_lo, ph.alloc_size_hi);
    if (dmabuf_fd < 0 || map_size == 0) return false;

    void* base = mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, dmabuf_fd, 0);
    if (base == MAP_FAILED) {
        ALOGE("mmap dmabuf fd=%d size=%llu failed: %s", dmabuf_fd, (unsigned long long)map_size, strerror(errno));
        return false;
    }

    struct dma_buf_sync sync_start{DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE};
    ioctl(dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync_start);

    uint8_t* dst = static_cast<uint8_t*>(base);
    uint32_t dw = ph.width ? ph.width : stream_w;
    uint32_t dh = ph.height ? ph.height : stream_h;

    if (ph.hal_format == PCHM30_FMT_BLOB || stream_fmt == PCHM30_FMT_BLOB) {
        // Scale & rotate RGB according to ANDROID_JPEG_ORIENTATION, encode JPEG, append camera3_jpeg_blob_t
        int32_t rot = ((jpeg_orient % 360) + 360) % 360;
        uint32_t jw = (rot == 90 || rot == 270) ? stream_h : stream_w;
        uint32_t jh = (rot == 90 || rot == 270) ? stream_w : stream_h;
        std::vector<uint8_t> scaled(jw * jh * 3);
        for (uint32_t y = 0; y < jh; ++y) {
            uint8_t* drow = scaled.data() + y * jw * 3;
            for (uint32_t x = 0; x < jw; ++x) {
                uint32_t sx, sy;
                if (rot == 90) {
                    sx = (y * sw) / jh;
                    sy = ((jw - 1 - x) * sh) / jw;
                } else if (rot == 180) {
                    sx = ((jw - 1 - x) * sw) / jw;
                    sy = ((jh - 1 - y) * sh) / jh;
                } else if (rot == 270) {
                    sx = ((jh - 1 - y) * sw) / jh;
                    sy = (x * sh) / jw;
                } else {
                    sx = (x * sw) / jw;
                    sy = (y * sh) / jh;
                }
                const uint8_t* sp = src_rgb.data() + (sy * sw + sx) * 3;
                drow[x * 3 + 0] = sp[0];
                drow[x * 3 + 1] = sp[1];
                drow[x * 3 + 2] = sp[2];
            }
        }
        std::vector<uint8_t> jpg;
        jpg.reserve(256 * 1024);
        stbi_write_jpg_to_func(stbi_vec_cb, &jpg, int(jw), int(jh), 3, scaled.data(), 88);

        size_t max_jpg = (map_size > sizeof(camera3_jpeg_blob_t)) ? (map_size - sizeof(camera3_jpeg_blob_t)) : 0;
        size_t copy_sz = std::min(jpg.size(), max_jpg);
        if (copy_sz > 0) memcpy(dst, jpg.data(), copy_sz);

        if (map_size >= sizeof(camera3_jpeg_blob_t)) {
            camera3_jpeg_blob_t blob{};
            blob.jpeg_blob_id = 0x00FF;
            blob.jpeg_size = static_cast<uint32_t>(copy_sz);
            memcpy(dst + (map_size - sizeof(camera3_jpeg_blob_t)), &blob, sizeof(blob));
        }
        ALOGI("Encoded JPEG %ux%u (rot=%d) -> %zu bytes (buf=%llu)", jw, jh, rot, copy_sz, (unsigned long long)map_size);
    } else if (ph.drm_fourcc == DRM_FORMAT_NV12 || ph.drm_fourcc == DRM_FORMAT_NV21) {
        bool is_nv21 = (ph.drm_fourcc == DRM_FORMAT_NV21);
        uint8_t* y_plane  = dst + ph.plane_offset[0];
        uint8_t* uv_plane = dst + ph.plane_offset[1];
        uint32_t y_stride  = ph.plane_stride[0] ? ph.plane_stride[0] : ph.byte_stride;
        uint32_t uv_stride = ph.plane_stride[1] ? ph.plane_stride[1] : y_stride;

        for (uint32_t y = 0; y < dh; ++y) {
            uint32_t sy = (y * sh) / dh;
            const uint8_t* srow = src_rgb.data() + sy * sw * 3;
            uint8_t* yrow = y_plane + y * y_stride;
            uint8_t* uvrow = ((y & 1) == 0) ? (uv_plane + (y / 2) * uv_stride) : nullptr;
            for (uint32_t x = 0; x < dw; ++x) {
                uint32_t sx = (x * sw) / dw;
                int R = srow[sx * 3 + 0];
                int G = srow[sx * 3 + 1];
                int B = srow[sx * 3 + 2];
                int Y = ((66 * R + 129 * G + 25 * B + 128) >> 8) + 16;
                yrow[x] = uint8_t(std::clamp(Y, 0, 255));
                if (uvrow && (x & 1) == 0) {
                    int U = ((-38 * R - 74 * G + 112 * B + 128) >> 8) + 128;
                    int V = ((112 * R - 94 * G - 18 * B + 128) >> 8) + 128;
                    if (is_nv21) {
                        uvrow[x + 0] = uint8_t(std::clamp(V, 0, 255));
                        uvrow[x + 1] = uint8_t(std::clamp(U, 0, 255));
                    } else {
                        uvrow[x + 0] = uint8_t(std::clamp(U, 0, 255));
                        uvrow[x + 1] = uint8_t(std::clamp(V, 0, 255));
                    }
                }
            }
        }
    } else if (ph.drm_fourcc == DRM_FORMAT_YVU420) {
        uint8_t* y_p = dst + ph.plane_offset[0];
        uint8_t* v_p = dst + ph.plane_offset[1];
        uint8_t* u_p = dst + ph.plane_offset[2];
        for (uint32_t y = 0; y < dh; ++y) {
            uint32_t sy = (y * sh) / dh;
            const uint8_t* srow = src_rgb.data() + sy * sw * 3;
            uint8_t* yrow = y_p + y * ph.plane_stride[0];
            uint8_t* vrow = ((y & 1) == 0) ? (v_p + (y / 2) * ph.plane_stride[1]) : nullptr;
            uint8_t* urow = ((y & 1) == 0) ? (u_p + (y / 2) * ph.plane_stride[2]) : nullptr;
            for (uint32_t x = 0; x < dw; ++x) {
                uint32_t sx = (x * sw) / dw;
                int R = srow[sx * 3 + 0], G = srow[sx * 3 + 1], B = srow[sx * 3 + 2];
                yrow[x] = uint8_t(std::clamp(((66 * R + 129 * G + 25 * B + 128) >> 8) + 16, 0, 255));
                if (vrow && (x & 1) == 0) {
                    vrow[x / 2] = uint8_t(std::clamp(((112 * R - 94 * G - 18 * B + 128) >> 8) + 128, 0, 255));
                    urow[x / 2] = uint8_t(std::clamp(((-38 * R - 74 * G + 112 * B + 128) >> 8) + 128, 0, 255));
                }
            }
        }
    } else {
        // RGBA8888 / RGBX8888 fallback
        uint32_t stride = ph.byte_stride ? ph.byte_stride : dw * 4;
        for (uint32_t y = 0; y < dh; ++y) {
            uint32_t sy = (y * sh) / dh;
            const uint8_t* srow = src_rgb.data() + sy * sw * 3;
            uint8_t* drow = dst + y * stride;
            for (uint32_t x = 0; x < dw; ++x) {
                uint32_t sx = (x * sw) / dw;
                drow[x * 4 + 0] = srow[sx * 3 + 0];
                drow[x * 4 + 1] = srow[sx * 3 + 1];
                drow[x * 4 + 2] = srow[sx * 3 + 2];
                drow[x * 4 + 3] = 255;
            }
        }
    }

    struct dma_buf_sync sync_end{DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE};
    ioctl(dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync_end);
    munmap(base, map_size);
    return true;
}

// ============================================================================
// AIDL ICameraDeviceSession implementation
// ============================================================================
class Pchm30CameraSession : public aidl_dev::BnCameraDeviceSession {
public:
    Pchm30CameraSession(std::shared_ptr<aidl_dev::ICameraDeviceCallback> cb,
                        std::shared_ptr<V4L2CamEngine> cam,
                        bool is_front)
        : cb_(std::move(cb)), cam_(std::move(cam)), is_front_(is_front),
          last_jpeg_orient_(is_front ? 270 : 90) {
        req_running_.store(true);
        req_thread_ = std::thread(&Pchm30CameraSession::requestLoop, this);
    }

    ~Pchm30CameraSession() override { closeInternal(); }

    ScopedAStatus close() override {
        ALOGI("Session::close()");
        closeInternal();
        return ScopedAStatus::ok();
    }

    ScopedAStatus configureStreams(const aidl_dev::StreamConfiguration& cfg,
                                   std::vector<aidl_dev::HalStream>* out) override {
        ALOGI("Session::configureStreams() streams=%zu opMode=%d", cfg.streams.size(), int(cfg.operationMode));
        out->clear();
        {
            std::lock_guard<std::mutex> lk(mu_);
            clearBufferCacheLocked();
            streams_.clear();
            for (const auto& s : cfg.streams) {
                StreamInfo si;
                si.id = s.id;
                si.width = s.width;
                si.height = s.height;
                si.format = static_cast<int32_t>(s.format);
                streams_[s.id] = si;

                aidl_dev::HalStream hs{};
                hs.id = s.id;
                const uint64_t u64 = static_cast<uint64_t>(s.usage);
                const bool is_video = (u64 & static_cast<uint64_t>(aidl_gfx::BufferUsage::VIDEO_ENCODER)) != 0;
                if (s.format == aidl_gfx::PixelFormat::IMPLEMENTATION_DEFINED) {
                    hs.overrideFormat = is_video ? aidl_gfx::PixelFormat::YCBCR_420_888
                                                 : aidl_gfx::PixelFormat::RGBA_8888;
                } else {
                    hs.overrideFormat = s.format;
                }
                hs.producerUsage = static_cast<aidl_gfx::BufferUsage>(
                    static_cast<int64_t>(aidl_gfx::BufferUsage::CPU_WRITE_OFTEN) |
                    static_cast<int64_t>(aidl_gfx::BufferUsage::CAMERA_OUTPUT));
                hs.consumerUsage = static_cast<aidl_gfx::BufferUsage>(0);
                hs.maxBuffers = 4;
                hs.overrideDataSpace = s.dataSpace;
                hs.physicalCameraId = s.physicalCameraId;
                hs.supportOffline = false;
                hs.enableHalBufferManager = false;
                out->push_back(hs);
                ALOGI("  stream id=%d %dx%d fmt=%d -> overrideFmt=%d",
                      s.id, s.width, s.height, int(s.format), int(hs.overrideFormat));
            }
        }
        cam_->start(is_front_);
        return ScopedAStatus::ok();
    }

    ScopedAStatus configureStreamsV2(const aidl_dev::StreamConfiguration& cfg,
                                     aidl_dev::ConfigureStreamsRet* ret) override {
        return configureStreams(cfg, &ret->halStreams);
    }

    ScopedAStatus constructDefaultRequestSettings(aidl_dev::RequestTemplate type,
                                                  aidl_dev::CameraMetadata* out) override {
        *out = buildDefaultRequest(type, is_front_);
        return ScopedAStatus::ok();
    }

    ScopedAStatus flush() override {
        ALOGI("Session::flush()");
        std::unique_lock<std::mutex> lk(req_mu_);
        flushing_.store(true);
        req_cv_.notify_all();
        flush_cv_.wait(lk, [&]() { return pending_.empty(); });
        flushing_.store(false);
        return ScopedAStatus::ok();
    }

    ScopedAStatus getCaptureRequestMetadataQueue(
        aidl_fmq::MQDescriptor<int8_t, aidl_fmq::SynchronizedReadWrite>* out) override {
        *out = {};
        return ScopedAStatus::ok();
    }

    ScopedAStatus getCaptureResultMetadataQueue(
        aidl_fmq::MQDescriptor<int8_t, aidl_fmq::SynchronizedReadWrite>* out) override {
        *out = {};
        return ScopedAStatus::ok();
    }

    ScopedAStatus isReconfigurationRequired(const aidl_dev::CameraMetadata&,
                                            const aidl_dev::CameraMetadata&,
                                            bool* out) override {
        *out = false;
        return ScopedAStatus::ok();
    }

    ScopedAStatus processCaptureRequest(const std::vector<aidl_dev::CaptureRequest>& requests,
                                        const std::vector<aidl_dev::BufferCache>& cachesToRemove,
                                        int32_t* numProcessed) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& rm : cachesToRemove) {
                auto it = buf_cache_.find({rm.streamId, rm.bufferId});
                if (it != buf_cache_.end()) {
                    if (it->second.fd >= 0) ::close(it->second.fd);
                    buf_cache_.erase(it);
                }
            }
        }

        int32_t count = 0;
        for (const auto& req : requests) {
            PendingReq pr;
            pr.frameNumber = req.frameNumber;
            if (!req.settings.metadata.empty()) {
                const auto* meta = reinterpret_cast<const camera_metadata_t*>(req.settings.metadata.data());
                camera_metadata_ro_entry_t ent{};
                if (find_camera_metadata_ro_entry(meta, ANDROID_JPEG_ORIENTATION, &ent) == 0 && ent.count > 0) {
                    last_jpeg_orient_.store(ent.data.i32[0]);
                }
            }
            pr.jpegOrient = last_jpeg_orient_.load();
            for (const auto& ob : req.outputBuffers) {
                PendingBuf pb;
                pb.streamId = ob.streamId;
                pb.bufferId = ob.bufferId;
                pb.acquireFenceFd = (!ob.acquireFence.fds.empty()) ? dup(ob.acquireFence.fds[0].get()) : -1;

                // Import or lookup cached pchm30_handle_t
                if (!ob.buffer.fds.empty() && ob.buffer.ints.size() >= size_t(PCHM30_NUM_INTS)) {
                    CachedBuf cb{};
                    cb.fd = dup(ob.buffer.fds[0].get());
                    cb.handle.base.version = sizeof(native_handle_t);
                    cb.handle.base.numFds = 1;
                    cb.handle.base.numInts = PCHM30_NUM_INTS;
                    cb.handle.dma_buf_fd = cb.fd;
                    memcpy(&cb.handle.magic_gmsm, ob.buffer.ints.data(), PCHM30_NUM_INTS * sizeof(int32_t));
                    std::lock_guard<std::mutex> lk(mu_);
                    auto key = std::make_pair(ob.streamId, ob.bufferId);
                    auto it = buf_cache_.find(key);
                    if (it != buf_cache_.end() && it->second.fd >= 0) ::close(it->second.fd);
                    buf_cache_[key] = cb;
                }
                pr.outputs.push_back(pb);
            }
            {
                std::lock_guard<std::mutex> lk(req_mu_);
                pending_.push_back(std::move(pr));
            }
            req_cv_.notify_one();
            count++;
        }
        *numProcessed = count;
        return ScopedAStatus::ok();
    }

    ScopedAStatus signalStreamFlush(const std::vector<int32_t>&, int32_t) override {
        return ScopedAStatus::ok();
    }

    ScopedAStatus switchToOffline(const std::vector<int32_t>&,
                                  aidl_dev::CameraOfflineSessionInfo*,
                                  std::shared_ptr<aidl_dev::ICameraOfflineSession>*) override {
        return camStatus(aidl_cam::Status::OPERATION_NOT_SUPPORTED);
    }

    ScopedAStatus repeatingRequestEnd(int32_t, const std::vector<int32_t>&) override {
        return ScopedAStatus::ok();
    }

private:
    struct StreamInfo {
        int32_t id = 0, width = 0, height = 0, format = 0;
    };
    struct CachedBuf {
        int fd = -1;
        pchm30_handle_t handle{};
    };
    struct PendingBuf {
        int32_t streamId = 0;
        int64_t bufferId = 0;
        int acquireFenceFd = -1;
    };
    struct PendingReq {
        int32_t frameNumber = 0;
        int32_t jpegOrient = 90;
        std::vector<PendingBuf> outputs;
    };

    void clearBufferCacheLocked() {
        for (auto& kv : buf_cache_) {
            if (kv.second.fd >= 0) ::close(kv.second.fd);
        }
        buf_cache_.clear();
    }

    void closeInternal() {
        if (closed_.exchange(true)) return;
        req_running_.store(false);
        req_cv_.notify_all();
        if (req_thread_.joinable()) req_thread_.join();
        cam_->stop();
        std::lock_guard<std::mutex> lk(mu_);
        clearBufferCacheLocked();
    }

    void requestLoop() {
        uint64_t last_seq = 0;
        std::vector<uint8_t> rgb;
        while (req_running_.load()) {
            PendingReq pr;
            {
                std::unique_lock<std::mutex> lk(req_mu_);
                req_cv_.wait(lk, [&]() { return !pending_.empty() || !req_running_.load(); });
                if (!req_running_.load()) break;
                pr = std::move(pending_.front());
                pending_.pop_front();
            }

            bool is_flush = flushing_.load();
            uint32_t rgb_w = 0, rgb_h = 0;
            int64_t ts = is_flush ? monotonic_ns() : cam_->getLatestRgb(rgb, rgb_w, rgb_h, last_seq);

            // 1. Send SHUTTER notification
            if (!is_flush && cb_) {
                aidl_dev::NotifyMsg msg{};
                aidl_dev::ShutterMsg sh{};
                sh.frameNumber = pr.frameNumber;
                sh.timestamp = ts;
                sh.readoutTimestamp = ts;
                msg.set<aidl_dev::NotifyMsg::shutter>(sh);
                std::vector<aidl_dev::NotifyMsg> msgs;
                msgs.push_back(std::move(msg));
                cb_->notify(msgs);
            }

            // 2. Render into each output buffer & build CaptureResult
            aidl_dev::CaptureResult res{};
            res.frameNumber = pr.frameNumber;
            res.fmqResultSize = 0;
            res.partialResult = 1;
            res.inputBuffer.streamId = -1; // NO_STREAM (0 would dereference null inputStream in cameraserver!)
            res.inputBuffer.bufferId = 0;
            res.inputBuffer.status = aidl_dev::BufferStatus::OK;
            res.result = buildCaptureResultMeta(ts, is_front_);

            for (auto& pb : pr.outputs) {
                if (pb.acquireFenceFd >= 0) {
                    struct pollfd pfd{pb.acquireFenceFd, POLLIN, 0};
                    poll(&pfd, 1, 100);
                    ::close(pb.acquireFenceFd);
                    pb.acquireFenceFd = -1;
                }

                bool ok = false;
                if (!is_flush && !rgb.empty() && rgb_w > 0 && rgb_h > 0) {
                    CachedBuf cb{};
                    StreamInfo si{};
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        auto bit = buf_cache_.find({pb.streamId, pb.bufferId});
                        auto sit = streams_.find(pb.streamId);
                        if (bit != buf_cache_.end() && sit != streams_.end()) {
                            cb = bit->second;
                            si = sit->second;
                        }
                    }
                    if (cb.fd >= 0) {
                        ok = writeRgbToGrallocBuffer(rgb, rgb_w, rgb_h,
                                                     cb.fd, cb.handle, uint32_t(si.width), uint32_t(si.height), si.format,
                                                     pr.jpegOrient);
                    }
                }

                aidl_dev::StreamBuffer sb{};
                sb.streamId = pb.streamId;
                sb.bufferId = pb.bufferId;
                sb.status = ok ? aidl_dev::BufferStatus::OK : aidl_dev::BufferStatus::ERROR;
                res.outputBuffers.push_back(std::move(sb));
            }

            if (cb_) {
                if (pr.frameNumber < 5 || (pr.frameNumber % 60) == 0) {
                    ALOGI("Delivered frame %d (outputs=%zu)", pr.frameNumber, res.outputBuffers.size());
                }
                std::vector<aidl_dev::CaptureResult> results;
                results.push_back(std::move(res));
                cb_->processCaptureResult(results);
            }

            if (flushing_.load()) {
                std::lock_guard<std::mutex> lk(req_mu_);
                if (pending_.empty()) flush_cv_.notify_all();
            }
        }
    }

    std::shared_ptr<aidl_dev::ICameraDeviceCallback> cb_;
    std::shared_ptr<V4L2CamEngine> cam_;
    bool is_front_ = false;
    std::atomic<bool> closed_{false};

    std::mutex mu_;
    std::map<int32_t, StreamInfo> streams_;
    std::map<std::pair<int32_t, int64_t>, CachedBuf> buf_cache_;

    std::mutex req_mu_;
    std::condition_variable req_cv_;
    std::condition_variable flush_cv_;
    std::deque<PendingReq> pending_;
    std::atomic<bool> req_running_{false};
    std::atomic<bool> flushing_{false};
    std::atomic<int32_t> last_jpeg_orient_{90};
    std::thread req_thread_;
};

// ============================================================================
// AIDL ICameraDevice implementation
// ============================================================================
class Pchm30CameraDevice : public aidl_dev::BnCameraDevice {
public:
    Pchm30CameraDevice(std::shared_ptr<V4L2CamEngine> cam, bool is_front)
        : cam_(std::move(cam)), is_front_(is_front), chars_(buildStaticCharacteristics(is_front)) {}

    ScopedAStatus getCameraCharacteristics(aidl_dev::CameraMetadata* out) override {
        *out = chars_;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getPhysicalCameraCharacteristics(const std::string&, aidl_dev::CameraMetadata*) override {
        return camStatus(aidl_cam::Status::ILLEGAL_ARGUMENT);
    }

    ScopedAStatus getResourceCost(aidl_cam::CameraResourceCost* out) override {
        out->resourceCost = 100;
        out->conflictingDevices = {is_front_ ? kCam0Id : kCam1Id};
        return ScopedAStatus::ok();
    }

    ScopedAStatus isStreamCombinationSupported(const aidl_dev::StreamConfiguration& streams, bool* out) override {
        *out = !streams.streams.empty() && streams.streams.size() <= 4;
        return ScopedAStatus::ok();
    }

    ScopedAStatus isStreamCombinationWithSettingsSupported(const aidl_dev::StreamConfiguration& streams, bool* out) override {
        *out = !streams.streams.empty() && streams.streams.size() <= 4;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getSessionCharacteristics(const aidl_dev::StreamConfiguration&,
                                            aidl_dev::CameraMetadata* out) override {
        *out = chars_;
        return ScopedAStatus::ok();
    }

    ScopedAStatus open(const std::shared_ptr<aidl_dev::ICameraDeviceCallback>& cb,
                       std::shared_ptr<aidl_dev::ICameraDeviceSession>* out) override {
        ALOGI("CameraDevice::open(%s)", is_front_ ? "FRONT" : "REAR");
        if (!cb) return camStatus(aidl_cam::Status::ILLEGAL_ARGUMENT);
        *out = ndk::SharedRefBase::make<Pchm30CameraSession>(cb, cam_, is_front_);
        return ScopedAStatus::ok();
    }

    ScopedAStatus openInjectionSession(const std::shared_ptr<aidl_dev::ICameraDeviceCallback>&,
                                       std::shared_ptr<aidl_dev::ICameraInjectionSession>*) override {
        return camStatus(aidl_cam::Status::OPERATION_NOT_SUPPORTED);
    }

    ScopedAStatus setTorchMode(bool) override {
        return camStatus(aidl_cam::Status::OPERATION_NOT_SUPPORTED);
    }

    ScopedAStatus turnOnTorchWithStrengthLevel(int32_t) override {
        return camStatus(aidl_cam::Status::OPERATION_NOT_SUPPORTED);
    }

    ScopedAStatus getTorchStrengthLevel(int32_t*) override {
        return camStatus(aidl_cam::Status::OPERATION_NOT_SUPPORTED);
    }

    ScopedAStatus constructDefaultRequestSettings(aidl_dev::RequestTemplate type,
                                                  aidl_dev::CameraMetadata* out) override {
        *out = buildDefaultRequest(type, is_front_);
        return ScopedAStatus::ok();
    }

private:
    std::shared_ptr<V4L2CamEngine> cam_;
    bool is_front_ = false;
    aidl_dev::CameraMetadata chars_;
};

// ============================================================================
// AIDL ICameraProvider implementation
// ============================================================================
class Pchm30CameraProvider : public aidl_prov::BnCameraProvider {
public:
    Pchm30CameraProvider() : cam_(std::make_shared<V4L2CamEngine>()) {
        dev0_ = ndk::SharedRefBase::make<Pchm30CameraDevice>(cam_, false);
        dev1_ = ndk::SharedRefBase::make<Pchm30CameraDevice>(cam_, true);
    }

    ScopedAStatus setCallback(const std::shared_ptr<aidl_prov::ICameraProviderCallback>& cb) override {
        ALOGI("CameraProvider::setCallback(%p)", cb.get());
        cb_ = cb;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getVendorTags(std::vector<aidl_cam::VendorTagSection>* out) override {
        out->clear();
        return ScopedAStatus::ok();
    }

    ScopedAStatus getCameraIdList(std::vector<std::string>* out) override {
        out->clear();
        if (access("/dev/media0", F_OK) == 0) {
            out->push_back(kCam0Id);
            out->push_back(kCam1Id);
            ALOGI("CameraProvider::getCameraIdList() -> [%s, %s]", kCam0Id, kCam1Id);
        } else {
            ALOGW("CameraProvider::getCameraIdList() -> [] (/dev/media0 missing)");
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus getCameraDeviceInterface(const std::string& name,
                                           std::shared_ptr<aidl_dev::ICameraDevice>* out) override {
        ALOGI("CameraProvider::getCameraDeviceInterface(%s)", name.c_str());
        if (name == kCam0Id) {
            *out = dev0_;
            return ScopedAStatus::ok();
        }
        if (name == kCam1Id) {
            *out = dev1_;
            return ScopedAStatus::ok();
        }
        return camStatus(aidl_cam::Status::ILLEGAL_ARGUMENT);
    }

    ScopedAStatus notifyDeviceStateChange(int64_t) override {
        return ScopedAStatus::ok();
    }

    ScopedAStatus getConcurrentCameraIds(std::vector<aidl_prov::ConcurrentCameraIdCombination>* out) override {
        out->clear();
        return ScopedAStatus::ok();
    }

    ScopedAStatus isConcurrentStreamCombinationSupported(
        const std::vector<aidl_prov::CameraIdAndStreamCombination>&, bool* out) override {
        *out = false;
        return ScopedAStatus::ok();
    }

private:
    std::shared_ptr<V4L2CamEngine> cam_;
    std::shared_ptr<Pchm30CameraDevice> dev0_;
    std::shared_ptr<Pchm30CameraDevice> dev1_;
    std::shared_ptr<aidl_prov::ICameraProviderCallback> cb_;
};

int main() {
    ALOGI("Starting pchm30_cam_provider (%s)...", kProviderName);
    ABinderProcess_setThreadPoolMaxThreadCount(8);
    ABinderProcess_startThreadPool();

    auto prov = ndk::SharedRefBase::make<Pchm30CameraProvider>();
    binder_status_t st = AServiceManager_addService(prov->asBinder().get(), kProviderName);
    if (st != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", kProviderName, st);
        return 1;
    }
    ALOGI("Registered %s successfully! Joining binder thread pool.", kProviderName);
    ABinderProcess_joinThreadPool();
    return 0;
}
