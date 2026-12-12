#include <aidl/android/hardware/common/NativeHandle.h>
#include <aidl/android/hardware/drm/HdcpLevels.h>
#include <aidl/android/hardware/graphics/common/BlendMode.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/DisplayDecorationSupport.h>
#include <aidl/android/hardware/graphics/common/FRect.h>
#include <aidl/android/hardware/graphics/common/Hdr.h>
#include <aidl/android/hardware/graphics/common/HdrConversionCapability.h>
#include <aidl/android/hardware/graphics/common/HdrConversionStrategy.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <aidl/android/hardware/graphics/common/Rect.h>
#include <aidl/android/hardware/graphics/common/Transform.h>
#include <aidl/android/hardware/graphics/composer3/BnComposer.h>
#include <aidl/android/hardware/graphics/composer3/BnComposerClient.h>
#include <aidl/android/hardware/graphics/composer3/Capability.h>
#include <aidl/android/hardware/graphics/composer3/ChangedCompositionLayer.h>
#include <aidl/android/hardware/graphics/composer3/ChangedCompositionTypes.h>
#include <aidl/android/hardware/graphics/composer3/ClientTarget.h>
#include <aidl/android/hardware/graphics/composer3/ClockMonotonicTimestamp.h>
#include <aidl/android/hardware/graphics/composer3/ColorMode.h>
#include <aidl/android/hardware/graphics/composer3/CommandError.h>
#include <aidl/android/hardware/graphics/composer3/CommandResultPayload.h>
#include <aidl/android/hardware/graphics/composer3/Composition.h>
#include <aidl/android/hardware/graphics/composer3/ContentType.h>
#include <aidl/android/hardware/graphics/composer3/DisplayAttribute.h>
#include <aidl/android/hardware/graphics/composer3/DisplayCapability.h>
#include <aidl/android/hardware/graphics/composer3/DisplayCommand.h>
#include <aidl/android/hardware/graphics/composer3/DisplayConfiguration.h>
#include <aidl/android/hardware/graphics/composer3/DisplayConnectionType.h>
#include <aidl/android/hardware/graphics/composer3/DisplayContentSample.h>
#include <aidl/android/hardware/graphics/composer3/DisplayContentSamplingAttributes.h>
#include <aidl/android/hardware/graphics/composer3/DisplayIdentification.h>
#include <aidl/android/hardware/graphics/composer3/FormatColorComponent.h>
#include <aidl/android/hardware/graphics/composer3/HdrCapabilities.h>
#include <aidl/android/hardware/graphics/composer3/IComposerCallback.h>
#include <aidl/android/hardware/graphics/composer3/LayerCommand.h>
#include <aidl/android/hardware/graphics/composer3/LayerLifecycleBatchCommandType.h>
#include <aidl/android/hardware/graphics/composer3/Luts.h>
#include <aidl/android/hardware/graphics/composer3/OutputType.h>
#include <aidl/android/hardware/graphics/composer3/OverlayProperties.h>
#include <aidl/android/hardware/graphics/composer3/PerFrameMetadataKey.h>
#include <aidl/android/hardware/graphics/composer3/PowerMode.h>
#include <aidl/android/hardware/graphics/composer3/PresentFence.h>
#include <aidl/android/hardware/graphics/composer3/PresentOrValidate.h>
#include <aidl/android/hardware/graphics/composer3/ReadbackBufferAttributes.h>
#include <aidl/android/hardware/graphics/composer3/ReleaseFences.h>
#include <aidl/android/hardware/graphics/composer3/RenderIntent.h>
#include <aidl/android/hardware/graphics/composer3/VirtualDisplay.h>
#include <aidl/android/hardware/graphics/composer3/VsyncPeriodChangeConstraints.h>
#include <aidl/android/hardware/graphics/composer3/VsyncPeriodChangeTimeline.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "pchm30_handle.h"

#define LOG_TAG "pchm30_drm_hwc3"
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

using namespace ::aidl::android::hardware::graphics::composer3;
using ::aidl::android::hardware::common::NativeHandle;
using ::aidl::android::hardware::drm::HdcpLevels;
using ::aidl::android::hardware::graphics::common::BlendMode;
using ::aidl::android::hardware::graphics::common::Dataspace;
using ::aidl::android::hardware::graphics::common::DisplayDecorationSupport;
using ::aidl::android::hardware::graphics::common::FRect;
using ::aidl::android::hardware::graphics::common::Hdr;
using ::aidl::android::hardware::graphics::common::HdrConversionCapability;
using ::aidl::android::hardware::graphics::common::HdrConversionStrategy;
using ::aidl::android::hardware::graphics::common::PixelFormat;
using ::aidl::android::hardware::graphics::common::Rect;
using ::aidl::android::hardware::graphics::common::Transform;
using ::ndk::ScopedAStatus;
using ::ndk::ScopedFileDescriptor;

static constexpr int64_t kPrimaryDisplayId = 0;
static constexpr int32_t kDefaultConfigId = 0;

static ScopedAStatus make_hwc_error(int32_t code, const char* msg) {
    return ScopedAStatus::fromServiceSpecificErrorWithMessage(code, msg);
}

static int64_t now_monotonic_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

static bool is_identity_matrix(const std::vector<float>& m) {
    if (m.size() != 16) return true;
    static constexpr float kId[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };
    for (int i = 0; i < 16; ++i) {
        if (std::fabs(m[i] - kId[i]) > 1e-4f) return false;
    }
    return true;
}

static uint32_t find_prop_id(int fd, uint32_t obj_id, uint32_t obj_type, const char* name) {
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, obj_id, obj_type);
    if (!props) return 0;
    uint32_t result = 0;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes* p = drmModeGetProperty(fd, props->props[i]);
        if (!p) continue;
        if (strcmp(p->name, name) == 0) {
            result = p->prop_id;
            drmModeFreeProperty(p);
            break;
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return result;
}

static uint64_t get_prop_value(int fd, uint32_t obj_id, uint32_t obj_type, const char* name) {
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, obj_id, obj_type);
    if (!props) return 0;
    uint64_t val = 0;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes* p = drmModeGetProperty(fd, props->props[i]);
        if (!p) continue;
        if (strcmp(p->name, name) == 0) {
            val = props->prop_values[i];
            drmModeFreeProperty(p);
            break;
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return val;
}

struct CachedBuffer {
    int dmabuf_fd = -1;
    uint64_t buffer_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t byte_stride = 0;
    uint32_t drm_fourcc = 0;
    uint32_t num_planes = 1;
    uint32_t plane_offset[3] = {0, 0, 0};
    uint32_t plane_stride[3] = {0, 0, 0};
    uint32_t gem_handle = 0;
    uint32_t fb_id_opaque = 0;
    uint32_t fb_id_alpha = 0;
};

struct DrmPlaneInfo {
    uint32_t plane_id = 0;
    uint64_t type = DRM_PLANE_TYPE_OVERLAY;
    bool is_vig = false;
    std::vector<uint32_t> formats;

    uint32_t prop_fb_id = 0;
    uint32_t prop_crtc_id = 0;
    uint32_t prop_src_x = 0;
    uint32_t prop_src_y = 0;
    uint32_t prop_src_w = 0;
    uint32_t prop_src_h = 0;
    uint32_t prop_crtc_x = 0;
    uint32_t prop_crtc_y = 0;
    uint32_t prop_crtc_w = 0;
    uint32_t prop_crtc_h = 0;
    uint32_t prop_in_fence = 0;
    uint32_t prop_zpos = 0;
    uint32_t prop_alpha = 0;
    uint32_t prop_blend_mode = 0;

    bool has_blend_none = false;
    bool has_blend_premult = false;
    bool has_blend_coverage = false;
    uint64_t blend_none_val = 0;
    uint64_t blend_premult_val = 1;
    uint64_t blend_coverage_val = 2;

    bool supportsFormat(uint32_t fourcc) const {
        return std::find(formats.begin(), formats.end(), fourcc) != formats.end();
    }
};

struct PlaneCommitEntry {
    size_t plane_idx = 0;
    int64_t layer_id = -1;  // -1 for ClientTarget
    CachedBuffer* buf = nullptr;
    int in_fence_fd = -1;   // borrowed for TEST_ONLY, owned/closed on real present
    uint32_t zpos = 0;
    float alpha = 1.0f;
    BlendMode blend = BlendMode::NONE;
    uint32_t src_x_fp16 = 0;
    uint32_t src_y_fp16 = 0;
    uint32_t src_w_fp16 = 0;
    uint32_t src_h_fp16 = 0;
    int32_t crtc_x = 0;
    int32_t crtc_y = 0;
    uint32_t crtc_w = 0;
    uint32_t crtc_h = 0;
};

static bool is_yuv_fourcc(uint32_t fourcc) {
    return fourcc == DRM_FORMAT_NV12 || fourcc == DRM_FORMAT_NV21 || fourcc == DRM_FORMAT_YVU420;
}

static bool has_alpha_fourcc(uint32_t fourcc) {
    return fourcc == DRM_FORMAT_ABGR8888 || fourcc == DRM_FORMAT_ARGB8888;
}

static uint32_t opaque_fourcc_for(uint32_t fourcc) {
    if (fourcc == DRM_FORMAT_ABGR8888) return DRM_FORMAT_XBGR8888;
    if (fourcc == DRM_FORMAT_ARGB8888) return DRM_FORMAT_XRGB8888;
    return fourcc;
}

class DrmDisplay {
  public:
    bool init() {
        const char* nodes[] = {"/dev/dri/card1", "/dev/dri/card0"};
        for (const char* path : nodes) {
            int fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            drmSetMaster(fd);
            drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
            drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1);
            drmModeRes* res = drmModeGetResources(fd);
            if (!res) {
                close(fd);
                continue;
            }
            for (int i = 0; i < res->count_connectors; ++i) {
                drmModeConnector* conn = drmModeGetConnector(fd, res->connectors[i]);
                if (!conn) continue;
                if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
                    drm_fd_ = fd;
                    conn_id_ = conn->connector_id;
                    mode_ = conn->modes[0];
                    for (int m = 0; m < conn->count_modes; ++m) {
                        if (conn->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
                            mode_ = conn->modes[m];
                            break;
                        }
                    }
                    width_ = mode_.hdisplay;
                    height_ = mode_.vdisplay;
                    if (mode_.clock > 0 && mode_.htotal > 0 && mode_.vtotal > 0) {
                        double hz = (static_cast<double>(mode_.clock) * 1000.0) /
                                    (static_cast<double>(mode_.htotal) * mode_.vtotal);
                        if (hz >= 20.0 && hz <= 240.0) {
                            vsync_period_ns_ = static_cast<int32_t>(llround(1e9 / hz));
                        }
                    }

                    if (conn->encoder_id) {
                        drmModeEncoder* enc = drmModeGetEncoder(fd, conn->encoder_id);
                        if (enc) {
                            crtc_id_ = enc->crtc_id;
                            drmModeFreeEncoder(enc);
                        }
                    }
                    if (!crtc_id_ && res->count_crtcs > 0) {
                        crtc_id_ = res->crtcs[0];
                    }
                    for (int c = 0; c < res->count_crtcs; ++c) {
                        if (res->crtcs[c] == crtc_id_) {
                            crtc_index_ = static_cast<uint32_t>(c);
                            break;
                        }
                    }
                    drmModeFreeConnector(conn);
                    break;
                }
                drmModeFreeConnector(conn);
            }
            drmModeFreeResources(res);
            if (drm_fd_ >= 0) {
                ALOGI("Selected %s: conn=%u crtc=%u (idx=%u) mode=%ux%u vsync=%dns",
                      path, conn_id_, crtc_id_, crtc_index_, width_, height_, vsync_period_ns_);
                break;
            }
            close(fd);
        }

        if (drm_fd_ < 0) {
            ALOGE("No connected DRM display found!");
            return false;
        }

        // Discover ALL planes compatible with crtc_index_ (Primary VIG + Overlay DMA pipes)
        drmModePlaneRes* pres = drmModeGetPlaneResources(drm_fd_);
        if (pres) {
            for (uint32_t i = 0; i < pres->count_planes; ++i) {
                drmModePlane* pl = drmModeGetPlane(drm_fd_, pres->planes[i]);
                if (!pl) continue;
                if (pl->possible_crtcs & (1U << crtc_index_)) {
                    DrmPlaneInfo info{};
                    info.plane_id = pl->plane_id;
                    info.type = get_prop_value(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "type");
                    info.formats.assign(pl->formats, pl->formats + pl->count_formats);
                    info.is_vig = info.supportsFormat(DRM_FORMAT_NV12);
                    info.prop_fb_id = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
                    info.prop_crtc_id = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
                    info.prop_src_x = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X");
                    info.prop_src_y = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y");
                    info.prop_src_w = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W");
                    info.prop_src_h = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H");
                    info.prop_crtc_x = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X");
                    info.prop_crtc_y = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
                    info.prop_crtc_w = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W");
                    info.prop_crtc_h = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H");
                    info.prop_in_fence = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD");
                    info.prop_zpos = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "zpos");
                    info.prop_alpha = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "alpha");
                    info.prop_blend_mode = find_prop_id(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "pixel blend mode");

                    if (info.prop_blend_mode) {
                        drmModePropertyRes* bp = drmModeGetProperty(drm_fd_, info.prop_blend_mode);
                        if (bp) {
                            for (int e = 0; e < bp->count_enums; ++e) {
                                if (strcmp(bp->enums[e].name, "None") == 0) {
                                    info.has_blend_none = true;
                                    info.blend_none_val = bp->enums[e].value;
                                } else if (strcmp(bp->enums[e].name, "Pre-multiplied") == 0) {
                                    info.has_blend_premult = true;
                                    info.blend_premult_val = bp->enums[e].value;
                                } else if (strcmp(bp->enums[e].name, "Coverage") == 0) {
                                    info.has_blend_coverage = true;
                                    info.blend_coverage_val = bp->enums[e].value;
                                }
                            }
                            drmModeFreeProperty(bp);
                        }
                    }

                    if (info.type == DRM_PLANE_TYPE_PRIMARY || info.type == DRM_PLANE_TYPE_OVERLAY) {
                        planes_.push_back(std::move(info));
                    }
                }
                drmModeFreePlane(pl);
            }
            drmModeFreePlaneResources(pres);
        }

        // Put PRIMARY plane at index 0, then OVERLAY planes
        std::stable_sort(planes_.begin(), planes_.end(), [](const DrmPlaneInfo& a, const DrmPlaneInfo& b) {
            if (a.type == DRM_PLANE_TYPE_PRIMARY && b.type != DRM_PLANE_TYPE_PRIMARY) return true;
            if (a.type != DRM_PLANE_TYPE_PRIMARY && b.type == DRM_PLANE_TYPE_PRIMARY) return false;
            return a.plane_id < b.plane_id;
        });

        if (planes_.empty() || planes_[0].type != DRM_PLANE_TYPE_PRIMARY) {
            ALOGE("Failed to find DRM primary plane!");
            return false;
        }

        for (size_t i = 0; i < planes_.size(); ++i) {
            const auto& p = planes_[i];
            ALOGI("DPU plane[%zu]: id=%u type=%llu vig=%d fmts=%zu zpos=%u alpha=%u blend=%u(none=%d/pre=%d/cov=%d) infence=%u",
                  i, p.plane_id, static_cast<unsigned long long>(p.type), p.is_vig ? 1 : 0,
                  p.formats.size(), p.prop_zpos, p.prop_alpha, p.prop_blend_mode,
                  p.has_blend_none ? 1 : 0, p.has_blend_premult ? 1 : 0, p.has_blend_coverage ? 1 : 0,
                  p.prop_in_fence);
        }

        prop_conn_crtc_id_ = find_prop_id(drm_fd_, conn_id_, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
        prop_crtc_active_ = find_prop_id(drm_fd_, crtc_id_, DRM_MODE_OBJECT_CRTC, "ACTIVE");
        prop_crtc_mode_id_ = find_prop_id(drm_fd_, crtc_id_, DRM_MODE_OBJECT_CRTC, "MODE_ID");
        prop_crtc_out_fence_ = find_prop_id(drm_fd_, crtc_id_, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR");

        if (drmModeCreatePropertyBlob(drm_fd_, &mode_, sizeof(mode_), &mode_blob_id_) != 0) {
            ALOGE("drmModeCreatePropertyBlob failed: %s", strerror(errno));
            return false;
        }

        DIR* d = opendir("/sys/class/backlight");
        if (d) {
            struct dirent* ent;
            while ((ent = readdir(d)) != nullptr) {
                if (ent->d_name[0] == '.') continue;
                std::string base = std::string("/sys/class/backlight/") + ent->d_name;
                std::string max_path = base + "/max_brightness";
                FILE* fp = fopen(max_path.c_str(), "r");
                if (fp) {
                    int mb = 0;
                    if (fscanf(fp, "%d", &mb) == 1 && mb > 0) {
                        backlight_path_ = base + "/brightness";
                        max_brightness_ = mb;
                        ALOGI("Backlight: %s (max=%d)", backlight_path_.c_str(), max_brightness_);
                    }
                    fclose(fp);
                }
                if (!backlight_path_.empty()) break;
            }
            closedir(d);
        }

        ALOGI("DRM v46 initialized cleanly: %zu DPU planes, mode_blob=%u out_fence_prop=%u",
              planes_.size(), mode_blob_id_, prop_crtc_out_fence_);
        return true;
    }

    ~DrmDisplay() {
        clearClientSlots();
        if (prev_out_fence_ >= 0) {
            close(prev_out_fence_);
            prev_out_fence_ = -1;
        }
        if (mode_blob_id_ && drm_fd_ >= 0) drmModeDestroyPropertyBlob(drm_fd_, mode_blob_id_);
        if (drm_fd_ >= 0) close(drm_fd_);
    }

    void setBrightness(float brightness) {
        std::lock_guard<std::mutex> lk(mutex_);
        setBrightnessLocked(brightness, /*allow_during_modeset=*/false);
    }

    void setBrightnessLocked(float brightness, bool allow_during_modeset) {
        if (backlight_path_.empty() || max_brightness_ <= 0) return;
        float clamped = std::clamp(brightness, 0.0f, 1.0f);
        if (clamped > 0.0f) {
            last_brightness_ = clamped;
        }
        if (!allow_during_modeset && clamped > 0.0f && (!power_on_ || need_modeset_)) {
            return;
        }
        int val = (clamped <= 0.0f) ? 0 : std::max(1, static_cast<int>(llround(clamped * max_brightness_)));
        if (val == last_hw_brightness_) return;
        int fd = open(backlight_path_.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[32];
            int n = snprintf(buf, sizeof(buf), "%d\n", val);
            if (n > 0) (void)write(fd, buf, static_cast<size_t>(n));
            close(fd);
            last_hw_brightness_ = val;
        }
    }

    bool setPower(bool on) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (on == power_on_ && !need_modeset_) return true;
        power_on_ = on;
        if (!on) {
            if (prev_out_fence_ >= 0) {
                struct pollfd pfd{prev_out_fence_, POLLIN, 0};
                poll(&pfd, 1, 50);
                close(prev_out_fence_);
                prev_out_fence_ = -1;
            }
            setBrightnessLocked(0.0f, /*allow_during_modeset=*/true);
            drmModeAtomicReq* req = drmModeAtomicAlloc();
            if (req) {
                for (const auto& p : planes_) {
                    drmModeAtomicAddProperty(req, p.plane_id, p.prop_fb_id, 0);
                    drmModeAtomicAddProperty(req, p.plane_id, p.prop_crtc_id, 0);
                }
                drmModeAtomicAddProperty(req, conn_id_, prop_conn_crtc_id_, 0);
                drmModeAtomicAddProperty(req, crtc_id_, prop_crtc_active_, 0);
                drmModeAtomicAddProperty(req, crtc_id_, prop_crtc_mode_id_, 0);
                int r = drmModeAtomicCommit(drm_fd_, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                if (r != 0) {
                    ALOGW("setPower(off) atomic commit returned %d (%s)", r, strerror(errno));
                }
                drmModeAtomicFree(req);
            }
            need_modeset_ = true;
            test_plan_cache_.clear();
        } else {
            need_modeset_ = true;
            if (last_brightness_ <= 0.0f) last_brightness_ = 0.85f;
        }
        return true;
    }

    bool importHandle(CachedBuffer& entry, const NativeHandle& nh, bool allow_fallback_dims) {
        std::lock_guard<std::mutex> lk(mutex_);
        return importHandleLocked(entry, nh, allow_fallback_dims);
    }

    void freeBuffer(CachedBuffer& entry) {
        std::lock_guard<std::mutex> lk(mutex_);
        freeBufferLocked(entry);
    }

    void updateClientTargetSlot(int32_t slot, const NativeHandle& nh) {
        std::lock_guard<std::mutex> lk(mutex_);
        importHandleLocked(client_slots_[slot], nh, /*allow_fallback_dims=*/true);
    }

    CachedBuffer* getClientTargetBuffer(int32_t slot) {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = client_slots_.find(slot);
        if (it == client_slots_.end() || it->second.dmabuf_fd < 0) return nullptr;
        return &it->second;
    }

    bool testAtomicPlan(const std::vector<PlaneCommitEntry>& entries) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!power_on_ || need_modeset_ || entries.empty()) return false;

        // Build a geometry/format/blend structural signature (independent of swapchain fb_id)
        // so steady-state scrolling/video skips redundant DRM_MODE_ATOMIC_TEST_ONLY ioctls
        // that contend with kernel crtc->mutex during NONBLOCK VBlank commits!
        uint64_t sig = 1469598103934665603ULL;
        auto mix = [&](uint64_t v) {
            sig ^= v;
            sig *= 1099511628211ULL;
        };
        mix(entries.size());

        std::vector<uint32_t> fb_ids(entries.size(), 0);
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            if (!e.buf || e.plane_idx >= planes_.size()) return false;
            bool need_alpha = (e.blend != BlendMode::NONE) && has_alpha_fourcc(e.buf->drm_fourcc);
            uint32_t fmt = need_alpha ? e.buf->drm_fourcc : opaque_fourcc_for(e.buf->drm_fourcc);
            mix(e.plane_idx);
            mix(e.buf->width);
            mix(e.buf->height);
            mix(e.buf->byte_stride);
            mix(fmt);
            mix(e.zpos);
            mix(static_cast<uint64_t>(e.blend));
            mix(static_cast<uint64_t>(lround(static_cast<double>(e.alpha) * 65535.0)));
            mix(e.src_x_fp16);
            mix(e.src_y_fp16);
            mix(e.src_w_fp16);
            mix(e.src_h_fp16);
            mix(static_cast<uint32_t>(e.crtc_x));
            mix(static_cast<uint32_t>(e.crtc_y));
            mix(e.crtc_w);
            mix(e.crtc_h);
        }

        auto cit = test_plan_cache_.find(sig);
        if (cit != test_plan_cache_.end()) {
            return cit->second;
        }

        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            bool need_alpha = (e.blend != BlendMode::NONE) && has_alpha_fourcc(e.buf->drm_fourcc);
            uint32_t fb = ensureFbLocked(*e.buf, need_alpha);
            if (!fb) return false;
            fb_ids[i] = fb;
        }

        drmModeAtomicReq* req = buildAtomicReqLocked(entries, fb_ids, nullptr, /*include_in_fences=*/false,
                                                     /*for_modeset=*/false);
        if (!req) return false;
        int ret = drmModeAtomicCommit(drm_fd_, req, DRM_MODE_ATOMIC_TEST_ONLY, nullptr);
        drmModeAtomicFree(req);
        bool ok = (ret == 0);
        if (test_plan_cache_.size() >= 128) test_plan_cache_.clear();
        test_plan_cache_[sig] = ok;
        return ok;
    }

    // Present 1..N hardware planes atomically. Takes ownership of all entry.in_fence_fd and closes them.
    bool presentPlan(std::vector<PlaneCommitEntry>& entries, int* out_present_fence_fd) {
        if (out_present_fence_fd) *out_present_fence_fd = -1;
        auto close_all_fences = [&]() {
            for (auto& e : entries) {
                if (e.in_fence_fd >= 0) {
                    close(e.in_fence_fd);
                    e.in_fence_fd = -1;
                }
            }
        };

        std::lock_guard<std::mutex> lk(mutex_);
        if (!power_on_) {
            close_all_fences();
            return true;
        }
        if (entries.empty()) {
            close_all_fences();
            return false;
        }

        std::vector<uint32_t> fb_ids(entries.size(), 0);
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            if (!e.buf || e.plane_idx >= planes_.size()) {
                close_all_fences();
                return false;
            }
            bool need_alpha = (e.blend != BlendMode::NONE) && has_alpha_fourcc(e.buf->drm_fourcc);
            uint32_t fb = ensureFbLocked(*e.buf, need_alpha);
            if (!fb) {
                close_all_fences();
                return false;
            }
            fb_ids[i] = fb;
        }

        uint32_t flags = 0;
        bool use_in_fences = false;

        if (need_modeset_) {
            if (prev_out_fence_ >= 0) {
                close(prev_out_fence_);
                prev_out_fence_ = -1;
            }
            for (auto& e : entries) {
                if (e.in_fence_fd >= 0) {
                    struct pollfd pfd{e.in_fence_fd, POLLIN, 0};
                    poll(&pfd, 1, 500);
                    close(e.in_fence_fd);
                    e.in_fence_fd = -1;
                }
            }
            flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
        } else {
            use_in_fences = true;
            for (auto& e : entries) {
                if (e.in_fence_fd >= 0 && !planes_[e.plane_idx].prop_in_fence) {
                    struct pollfd pfd{e.in_fence_fd, POLLIN, 0};
                    poll(&pfd, 1, 500);
                    close(e.in_fence_fd);
                    e.in_fence_fd = -1;
                }
            }
            flags |= DRM_MODE_ATOMIC_NONBLOCK;
        }

        int32_t out_fence = -1;
        drmModeAtomicReq* req = buildAtomicReqLocked(entries, fb_ids, &out_fence, use_in_fences, need_modeset_);
        if (!req) {
            close_all_fences();
            return false;
        }

        int ret = drmModeAtomicCommit(drm_fd_, req, flags, nullptr);
        if (ret != 0 && errno == EBUSY && (flags & DRM_MODE_ATOMIC_NONBLOCK)) {
            drmModeAtomicFree(req);
            if (prev_out_fence_ >= 0) {
                struct pollfd pfd{prev_out_fence_, POLLIN, 0};
                poll(&pfd, 1, 12);
                close(prev_out_fence_);
                prev_out_fence_ = -1;
            }
            out_fence = -1;
            req = buildAtomicReqLocked(entries, fb_ids, &out_fence, use_in_fences, false);
            if (req) {
                ret = drmModeAtomicCommit(drm_fd_, req, flags, nullptr);
            }
        }
        if (ret != 0 && ((flags & DRM_MODE_ATOMIC_NONBLOCK) || use_in_fences)) {
            if (req) drmModeAtomicFree(req);
            for (auto& e : entries) {
                if (e.in_fence_fd >= 0) {
                    struct pollfd pfd{e.in_fence_fd, POLLIN, 0};
                    poll(&pfd, 1, 200);
                    close(e.in_fence_fd);
                    e.in_fence_fd = -1;
                }
            }
            flags &= ~static_cast<uint32_t>(DRM_MODE_ATOMIC_NONBLOCK);
            out_fence = -1;
            req = buildAtomicReqLocked(entries, fb_ids, &out_fence, false, need_modeset_);
            if (req) {
                ret = drmModeAtomicCommit(drm_fd_, req, flags, nullptr);
            }
        }
        if (req) drmModeAtomicFree(req);
        close_all_fences();

        if (ret != 0) {
            ALOGE("drmModeAtomicCommit(planes=%zu flags=0x%x) failed: %s", entries.size(), flags, strerror(errno));
            if (out_fence >= 0) close(out_fence);
            return false;
        }

        if (need_modeset_) {
            need_modeset_ = false;
            drmVBlank vbl{};
            vbl.request.type = static_cast<drmVBlankSeqType>(
                DRM_VBLANK_RELATIVE | (crtc_index_ == 1 ? DRM_VBLANK_SECONDARY : 0));
            vbl.request.sequence = 1;
            drmWaitVBlank(drm_fd_, &vbl);
            float bl = (last_brightness_ > 0.0f) ? last_brightness_ : 0.85f;
            setBrightnessLocked(bl, /*allow_during_modeset=*/true);
            ALOGI("DRM atomic modeset succeeded! (%ux%u@60Hz fb=%u bl=%.2f)",
                  width_, height_, fb_ids[0], bl);
        }

        frame_count_++;
        if (prev_out_fence_ >= 0) {
            close(prev_out_fence_);
            prev_out_fence_ = -1;
        }
        if (out_fence >= 0) {
            prev_out_fence_ = fcntl(out_fence, F_DUPFD_CLOEXEC, 0);
        }
        if (out_present_fence_fd) {
            *out_present_fence_fd = out_fence;
        } else if (out_fence >= 0) {
            close(out_fence);
        }
        return true;
    }

    bool presentClientTargetOnly(int32_t slot, int acquire_fence_fd, int* out_present_fence_fd) {
        CachedBuffer* buf = getClientTargetBuffer(slot);
        if (!buf) {
            if (acquire_fence_fd >= 0) close(acquire_fence_fd);
            if (out_present_fence_fd) *out_present_fence_fd = -1;
            return false;
        }
        uint32_t sw = std::min(buf->width, width_);
        uint32_t sh = std::min(buf->height, height_);
        PlaneCommitEntry e{};
        e.plane_idx = 0;
        e.layer_id = -1;
        e.buf = buf;
        e.in_fence_fd = acquire_fence_fd;
        e.zpos = 0;
        e.alpha = 1.0f;
        e.blend = BlendMode::NONE;
        e.src_x_fp16 = 0;
        e.src_y_fp16 = 0;
        e.src_w_fp16 = sw << 16;
        e.src_h_fp16 = sh << 16;
        e.crtc_x = 0;
        e.crtc_y = 0;
        e.crtc_w = width_;
        e.crtc_h = height_;
        std::vector<PlaneCommitEntry> plan{e};
        return presentPlan(plan, out_present_fence_fd);
    }

    int64_t waitVBlank() {
        if (drm_fd_ >= 0 && power_on_ && !need_modeset_) {
            drmVBlank vbl{};
            vbl.request.type = static_cast<drmVBlankSeqType>(
                DRM_VBLANK_RELATIVE | (crtc_index_ == 1 ? DRM_VBLANK_SECONDARY : 0));
            vbl.request.sequence = 1;
            if (drmWaitVBlank(drm_fd_, &vbl) == 0) {
                int64_t now = now_monotonic_ns();
                int64_t hw_ts = static_cast<int64_t>(vbl.reply.tval_sec) * 1000000000LL +
                                static_cast<int64_t>(vbl.reply.tval_usec) * 1000LL;
                if (hw_ts > 0 && std::llabs(now - hw_ts) < 20000000LL) {
                    return hw_ts;
                }
                return now;
            }
        }
        struct timespec req{0, vsync_period_ns_};
        nanosleep(&req, nullptr);
        return now_monotonic_ns();
    }

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    int32_t vsyncPeriodNs() const { return vsync_period_ns_; }
    size_t planeCount() const { return planes_.size(); }
    const DrmPlaneInfo& planeInfo(size_t idx) const { return planes_[idx]; }
    bool needsModeset() {
        std::lock_guard<std::mutex> lk(mutex_);
        return need_modeset_ || !power_on_;
    }

  private:
    bool importHandleLocked(CachedBuffer& entry, const NativeHandle& nh, bool allow_fallback_dims) {
        if (nh.fds.empty() || nh.ints.size() < static_cast<size_t>(PCHM30_NUM_INTS)) {
            return false;
        }
        int src_fd = nh.fds[0].get();
        if (src_fd < 0) return false;

        pchm30_handle_t hdr{};
        memcpy(&hdr.magic_gmsm, nh.ints.data(), PCHM30_NUM_INTS * sizeof(int32_t));
        uint64_t bid = pchm30_u64(hdr.buffer_id_lo, hdr.buffer_id_hi);

        if (hdr.pchm30_magic == PCHM30_HANDLE_MAGIC && entry.dmabuf_fd >= 0 &&
            entry.buffer_id == bid && bid != 0) {
            return true;
        }
        if (hdr.pchm30_magic != PCHM30_HANDLE_MAGIC && !allow_fallback_dims) {
            return false;
        }

        freeBufferLocked(entry);

        int dup_fd = fcntl(src_fd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) return false;

        entry.dmabuf_fd = dup_fd;
        if (hdr.pchm30_magic == PCHM30_HANDLE_MAGIC) {
            entry.buffer_id = bid;
            entry.width = hdr.width;
            entry.height = hdr.height;
            entry.byte_stride = hdr.byte_stride;
            entry.drm_fourcc = hdr.drm_fourcc;
            entry.num_planes = std::clamp<uint32_t>(hdr.num_planes, 1U, 3U);
            for (uint32_t p = 0; p < 3; ++p) {
                entry.plane_offset[p] = hdr.plane_offset[p];
                entry.plane_stride[p] = hdr.plane_stride[p];
            }
            if (entry.plane_stride[0] == 0) entry.plane_stride[0] = entry.byte_stride;
        } else {
            entry.buffer_id = 0;
            entry.width = width_;
            entry.height = height_;
            entry.byte_stride = pchm30_align_up(width_, 64) * 4;
            entry.drm_fourcc = DRM_FORMAT_XBGR8888;
            entry.num_planes = 1;
            entry.plane_offset[0] = 0;
            entry.plane_stride[0] = entry.byte_stride;
        }
        return true;
    }

    uint32_t ensureFbLocked(CachedBuffer& buf, bool need_alpha) {
        if (buf.dmabuf_fd < 0) return 0;
        uint32_t& target_fb = need_alpha ? buf.fb_id_alpha : buf.fb_id_opaque;
        if (target_fb != 0) return target_fb;

        if (buf.gem_handle == 0) {
            if (drmPrimeFDToHandle(drm_fd_, buf.dmabuf_fd, &buf.gem_handle) != 0) {
                ALOGE("drmPrimeFDToHandle(fd=%d) failed: %s", buf.dmabuf_fd, strerror(errno));
                return 0;
            }
        }

        uint32_t handles[4] = {0, 0, 0, 0};
        uint32_t pitches[4] = {0, 0, 0, 0};
        uint32_t offsets[4] = {0, 0, 0, 0};
        uint32_t np = std::clamp<uint32_t>(buf.num_planes, 1U, 3U);
        for (uint32_t i = 0; i < np; ++i) {
            handles[i] = buf.gem_handle;
            pitches[i] = (buf.plane_stride[i] != 0) ? buf.plane_stride[i] : buf.byte_stride;
            offsets[i] = buf.plane_offset[i];
        }

        uint32_t fmt = need_alpha ? buf.drm_fourcc : opaque_fourcc_for(buf.drm_fourcc);
        if (drmModeAddFB2(drm_fd_, buf.width, buf.height, fmt, handles, pitches, offsets, &target_fb, 0) != 0) {
            if (fmt != buf.drm_fourcc &&
                drmModeAddFB2(drm_fd_, buf.width, buf.height, buf.drm_fourcc, handles, pitches, offsets, &target_fb, 0) == 0) {
                return target_fb;
            }
            return 0;
        }
        return target_fb;
    }

    drmModeAtomicReq* buildAtomicReqLocked(const std::vector<PlaneCommitEntry>& entries,
                                           const std::vector<uint32_t>& fb_ids,
                                           int32_t* out_fence_ptr,
                                           bool include_in_fences,
                                           bool for_modeset) {
        drmModeAtomicReq* r = drmModeAtomicAlloc();
        if (!r) return nullptr;

        if (for_modeset) {
            drmModeAtomicAddProperty(r, conn_id_, prop_conn_crtc_id_, crtc_id_);
            drmModeAtomicAddProperty(r, crtc_id_, prop_crtc_active_, 1);
            drmModeAtomicAddProperty(r, crtc_id_, prop_crtc_mode_id_, mode_blob_id_);
        }
        if (prop_crtc_out_fence_ && out_fence_ptr) {
            drmModeAtomicAddProperty(r, crtc_id_, prop_crtc_out_fence_,
                                     reinterpret_cast<uint64_t>(out_fence_ptr));
        }

        std::vector<bool> plane_used(planes_.size(), false);
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            const auto& p = planes_[e.plane_idx];
            plane_used[e.plane_idx] = true;

            drmModeAtomicAddProperty(r, p.plane_id, p.prop_fb_id, fb_ids[i]);
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_crtc_id, crtc_id_);
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_src_x, e.src_x_fp16);
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_src_y, e.src_y_fp16);
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_src_w, e.src_w_fp16);
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_src_h, e.src_h_fp16);
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_crtc_x, static_cast<uint64_t>(e.crtc_x));
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_crtc_y, static_cast<uint64_t>(e.crtc_y));
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_crtc_w, e.crtc_w);
            drmModeAtomicAddProperty(r, p.plane_id, p.prop_crtc_h, e.crtc_h);
            if (p.prop_zpos) {
                drmModeAtomicAddProperty(r, p.plane_id, p.prop_zpos, e.zpos);
            }
            if (p.prop_alpha) {
                uint64_t a16 = static_cast<uint64_t>(
                    std::clamp<long>(lround(static_cast<double>(e.alpha) * 65535.0), 0L, 65535L));
                drmModeAtomicAddProperty(r, p.plane_id, p.prop_alpha, a16);
            }
            if (p.prop_blend_mode) {
                uint64_t bval = p.blend_none_val;
                if (e.blend == BlendMode::PREMULTIPLIED && p.has_blend_premult) {
                    bval = p.blend_premult_val;
                } else if (e.blend == BlendMode::COVERAGE && p.has_blend_coverage) {
                    bval = p.blend_coverage_val;
                } else if (p.has_blend_none) {
                    bval = p.blend_none_val;
                }
                drmModeAtomicAddProperty(r, p.plane_id, p.prop_blend_mode, bval);
            }
            if (include_in_fences && e.in_fence_fd >= 0 && p.prop_in_fence) {
                drmModeAtomicAddProperty(r, p.plane_id, p.prop_in_fence,
                                         static_cast<uint64_t>(e.in_fence_fd));
            }
        }

        // Disable all unused planes cleanly in the same atomic commit
        for (size_t pi = 0; pi < planes_.size(); ++pi) {
            if (!plane_used[pi]) {
                const auto& p = planes_[pi];
                drmModeAtomicAddProperty(r, p.plane_id, p.prop_fb_id, 0);
                drmModeAtomicAddProperty(r, p.plane_id, p.prop_crtc_id, 0);
            }
        }
        return r;
    }

    void freeBufferLocked(CachedBuffer& b) {
        if (b.fb_id_opaque && drm_fd_ >= 0) drmModeRmFB(drm_fd_, b.fb_id_opaque);
        if (b.fb_id_alpha && drm_fd_ >= 0) drmModeRmFB(drm_fd_, b.fb_id_alpha);
        if (b.gem_handle && drm_fd_ >= 0) {
            struct drm_gem_close gc{};
            gc.handle = b.gem_handle;
            ioctl(drm_fd_, DRM_IOCTL_GEM_CLOSE, &gc);
        }
        if (b.dmabuf_fd >= 0) close(b.dmabuf_fd);
        b = CachedBuffer{};
    }

    void clearClientSlots() {
        std::lock_guard<std::mutex> lk(mutex_);
        for (auto& kv : client_slots_) freeBufferLocked(kv.second);
        client_slots_.clear();
    }

    int drm_fd_ = -1;
    uint32_t conn_id_ = 0;
    uint32_t crtc_id_ = 0;
    uint32_t crtc_index_ = 0;
    std::vector<DrmPlaneInfo> planes_;
    uint32_t mode_blob_id_ = 0;
    drmModeModeInfo mode_{};
    uint32_t width_ = 720;
    uint32_t height_ = 1600;
    int32_t vsync_period_ns_ = 16666667;

    uint32_t prop_conn_crtc_id_ = 0;
    uint32_t prop_crtc_active_ = 0;
    uint32_t prop_crtc_mode_id_ = 0;
    uint32_t prop_crtc_out_fence_ = 0;

    std::string backlight_path_;
    int max_brightness_ = 2047;
    float last_brightness_ = 0.85f;
    int last_hw_brightness_ = -1;
    bool power_on_ = true;
    bool need_modeset_ = true;
    int prev_out_fence_ = -1;
    uint64_t frame_count_ = 0;

    std::mutex mutex_;
    std::unordered_map<int32_t, CachedBuffer> client_slots_;
    std::unordered_map<uint64_t, bool> test_plan_cache_;
};

struct LayerState {
    int64_t id = 0;
    Composition requested_comp = Composition::INVALID;
    Composition sf_known_comp = Composition::INVALID;
    Composition validated_comp = Composition::CLIENT;

    int32_t active_slot = -1;
    bool has_buffer = false;
    std::unordered_map<int32_t, CachedBuffer> buffer_slots;
    int acquire_fence = -1;

    int32_t z_order = 0;
    float plane_alpha = 1.0f;
    BlendMode blend_mode = BlendMode::PREMULTIPLIED;
    Transform transform = Transform::NONE;
    Rect display_frame{0, 0, 0, 0};
    FRect source_crop{0.0f, 0.0f, 0.0f, 0.0f};
    bool has_color_transform = false;
    bool has_sideband = false;
};

struct ValidatedPlan {
    enum class Mode { CLIENT_ONLY, HYBRID, FULL_DEVICE };
    Mode mode = Mode::CLIENT_ONLY;
    bool use_client_target = true;
    struct Entry {
        size_t plane_idx = 0;
        int64_t layer_id = -1;  // -1 means ClientTarget
        uint32_t zpos = 0;
    };
    std::vector<Entry> entries;
};

class Pchm30ComposerClient : public BnComposerClient {
  public:
    explicit Pchm30ComposerClient(std::shared_ptr<DrmDisplay> disp) : disp_(std::move(disp)) {}

    ~Pchm30ComposerClient() override {
        {
            std::lock_guard<std::mutex> lk(vsync_cv_mutex_);
            stop_vsync_ = true;
        }
        vsync_cv_.notify_all();
        if (vsync_thread_.joinable()) vsync_thread_.join();

        std::lock_guard<std::mutex> lk(state_mutex_);
        for (auto& kv : layers_) destroyLayerResourcesLocked(kv.second);
        layers_.clear();
        if (active_client_acquire_fence_ >= 0) {
            close(active_client_acquire_fence_);
            active_client_acquire_fence_ = -1;
        }
    }

    ScopedAStatus createLayer(int64_t display, int32_t /*bufferSlotCount*/, int64_t* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        std::lock_guard<std::mutex> lk(state_mutex_);
        int64_t id = next_layer_id_++;
        LayerState st{};
        st.id = id;
        layers_.emplace(id, std::move(st));
        *out = id;
        return ScopedAStatus::ok();
    }

    ScopedAStatus createVirtualDisplay(int32_t, int32_t, PixelFormat, int32_t, VirtualDisplay*) override {
        return make_hwc_error(EX_UNSUPPORTED, "virtual display unsupported");
    }

    ScopedAStatus destroyLayer(int64_t display, int64_t layer) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        std::lock_guard<std::mutex> lk(state_mutex_);
        auto it = layers_.find(layer);
        if (it != layers_.end()) {
            destroyLayerResourcesLocked(it->second);
            layers_.erase(it);
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus destroyVirtualDisplay(int64_t) override {
        return make_hwc_error(EX_BAD_DISPLAY, "virtual display unsupported");
    }

    ScopedAStatus executeCommands(const std::vector<DisplayCommand>& commands,
                                  std::vector<CommandResultPayload>* results) override {
        results->clear();
        for (size_t idx = 0; idx < commands.size(); ++idx) {
            const auto& cmd = commands[idx];
            if (cmd.display != kPrimaryDisplayId) {
                CommandError err{static_cast<int32_t>(idx), EX_BAD_DISPLAY};
                results->push_back(CommandResultPayload::make<CommandResultPayload::error>(err));
                continue;
            }

            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                if (cmd.colorTransformMatrix.has_value()) {
                    display_color_transform_identity_ = is_identity_matrix(*cmd.colorTransformMatrix);
                }

                for (const auto& lc : cmd.layers) {
                    if (lc.layerLifecycleBatchCommandType == LayerLifecycleBatchCommandType::CREATE) {
                        auto it = layers_.find(lc.layer);
                        if (it == layers_.end()) {
                            LayerState st{};
                            st.id = lc.layer;
                            layers_.emplace(lc.layer, std::move(st));
                        }
                    } else if (lc.layerLifecycleBatchCommandType == LayerLifecycleBatchCommandType::DESTROY) {
                        auto it = layers_.find(lc.layer);
                        if (it != layers_.end()) {
                            destroyLayerResourcesLocked(it->second);
                            layers_.erase(it);
                        }
                        continue;
                    }

                    auto it = layers_.find(lc.layer);
                    if (it == layers_.end()) {
                        LayerState st{};
                        st.id = lc.layer;
                        it = layers_.emplace(lc.layer, std::move(st)).first;
                    }
                    LayerState& L = it->second;

                    if (lc.bufferSlotsToClear.has_value()) {
                        for (int32_t slot : *lc.bufferSlotsToClear) {
                            auto bit = L.buffer_slots.find(slot);
                            if (bit != L.buffer_slots.end()) {
                                disp_->freeBuffer(bit->second);
                                L.buffer_slots.erase(bit);
                            }
                            if (L.active_slot == slot) {
                                L.active_slot = -1;
                                L.has_buffer = false;
                            }
                        }
                    }

                    if (lc.composition.has_value()) {
                        L.requested_comp = lc.composition->composition;
                        L.sf_known_comp = lc.composition->composition;
                    }
                    if (lc.z.has_value()) {
                        L.z_order = lc.z->z;
                    }
                    if (lc.planeAlpha.has_value()) {
                        L.plane_alpha = lc.planeAlpha->alpha;
                    }
                    if (lc.blendMode.has_value()) {
                        L.blend_mode = lc.blendMode->blendMode;
                    }
                    if (lc.transform.has_value()) {
                        L.transform = lc.transform->transform;
                    }
                    if (lc.displayFrame.has_value()) {
                        L.display_frame = *lc.displayFrame;
                    }
                    if (lc.sourceCrop.has_value()) {
                        L.source_crop = *lc.sourceCrop;
                    }
                    if (lc.colorTransform.has_value()) {
                        L.has_color_transform = !is_identity_matrix(*lc.colorTransform);
                    }
                    if (lc.sidebandStream.has_value()) {
                        L.has_sideband = true;
                    }
                    if (lc.buffer.has_value()) {
                        const auto& b = *lc.buffer;
                        L.active_slot = b.slot;
                        if (b.handle.has_value()) {
                            bool ok = disp_->importHandle(L.buffer_slots[b.slot], *b.handle,
                                                          /*allow_fallback_dims=*/false);
                            L.has_buffer = ok;
                        } else {
                            auto bit = L.buffer_slots.find(b.slot);
                            L.has_buffer = (bit != L.buffer_slots.end() && bit->second.dmabuf_fd >= 0);
                        }
                        if (L.acquire_fence >= 0) {
                            close(L.acquire_fence);
                            L.acquire_fence = -1;
                        }
                        if (b.fence.get() >= 0) {
                            L.acquire_fence = fcntl(b.fence.get(), F_DUPFD_CLOEXEC, 0);
                        }
                    }
                }
            }

            if (cmd.brightness.has_value()) {
                disp_->setBrightness(cmd.brightness->brightness);
            }

            if (cmd.clientTarget.has_value()) {
                const auto& ct = *cmd.clientTarget;
                active_client_slot_ = ct.buffer.slot;
                if (ct.buffer.handle.has_value()) {
                    disp_->updateClientTargetSlot(ct.buffer.slot, *ct.buffer.handle);
                }
                if (active_client_acquire_fence_ >= 0) {
                    close(active_client_acquire_fence_);
                    active_client_acquire_fence_ = -1;
                }
                if (ct.buffer.fence.get() >= 0) {
                    active_client_acquire_fence_ = fcntl(ct.buffer.fence.get(), F_DUPFD_CLOEXEC, 0);
                }
            }

            if (cmd.validateDisplay) {
                auto changes = computeValidationLocked();
                if (!changes.empty()) {
                    ChangedCompositionTypes cct{kPrimaryDisplayId, std::move(changes)};
                    results->push_back(
                        CommandResultPayload::make<CommandResultPayload::changedCompositionTypes>(std::move(cct)));
                }
            }

            if (cmd.acceptDisplayChanges) {
                std::lock_guard<std::mutex> lk(state_mutex_);
                for (auto& kv : layers_) {
                    kv.second.sf_known_comp = kv.second.validated_comp;
                }
            }

            if (cmd.presentOrValidateDisplay) {
                auto changes = computeValidationLocked();
                bool can_fast_present = changes.empty() &&
                                        (!validated_plan_.use_client_target || cmd.clientTarget.has_value());
                if (!can_fast_present) {
                    if (!changes.empty()) {
                        ChangedCompositionTypes cct{kPrimaryDisplayId, std::move(changes)};
                        results->push_back(
                            CommandResultPayload::make<CommandResultPayload::changedCompositionTypes>(std::move(cct)));
                    }
                    PresentOrValidate pov{kPrimaryDisplayId, PresentOrValidate::Result::Validated};
                    results->push_back(
                        CommandResultPayload::make<CommandResultPayload::presentOrValidateResult>(pov));
                } else {
                    PresentOrValidate pov{kPrimaryDisplayId, PresentOrValidate::Result::Presented};
                    results->push_back(
                        CommandResultPayload::make<CommandResultPayload::presentOrValidateResult>(pov));
                    presentValidatedPlan(results);
                }
            } else if (cmd.presentDisplay) {
                presentValidatedPlan(results);
            }
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus getActiveConfig(int64_t display, int32_t* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = kDefaultConfigId;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getColorModes(int64_t display, std::vector<ColorMode>* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = {ColorMode::NATIVE, ColorMode::SRGB};
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDataspaceSaturationMatrix(Dataspace dataspace, std::vector<float>* out) override {
        if (dataspace != Dataspace::SRGB_LINEAR) return make_hwc_error(EX_BAD_PARAMETER, "bad dataspace");
        *out = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayAttribute(int64_t display, int32_t config, DisplayAttribute attr,
                                      int32_t* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        if (config != kDefaultConfigId) return make_hwc_error(EX_BAD_CONFIG, "bad config");
        switch (attr) {
            case DisplayAttribute::WIDTH: *out = static_cast<int32_t>(disp_->width()); break;
            case DisplayAttribute::HEIGHT: *out = static_cast<int32_t>(disp_->height()); break;
            case DisplayAttribute::VSYNC_PERIOD: *out = disp_->vsyncPeriodNs(); break;
            case DisplayAttribute::DPI_X: *out = 280000; break;
            case DisplayAttribute::DPI_Y: *out = 280000; break;
            case DisplayAttribute::CONFIG_GROUP: *out = 0; break;
            default: return make_hwc_error(EX_BAD_PARAMETER, "unknown attr");
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayCapabilities(int64_t display, std::vector<DisplayCapability>* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = {DisplayCapability::BRIGHTNESS};
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayConfigs(int64_t display, std::vector<int32_t>* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = {kDefaultConfigId};
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayConfigurations(int64_t display, int32_t /*maxFrameIntervalNs*/,
                                           std::vector<DisplayConfiguration>* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        DisplayConfiguration cfg{};
        cfg.configId = kDefaultConfigId;
        cfg.width = static_cast<int32_t>(disp_->width());
        cfg.height = static_cast<int32_t>(disp_->height());
        cfg.dpi = DisplayConfiguration::Dpi{280.0f, 280.0f};
        cfg.configGroup = 0;
        cfg.vsyncPeriod = disp_->vsyncPeriodNs();
        cfg.hdrOutputType = OutputType::SDR;
        *out = {cfg};
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayConnectionType(int64_t display, DisplayConnectionType* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = DisplayConnectionType::INTERNAL;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayIdentificationData(int64_t, DisplayIdentification*) override {
        return make_hwc_error(EX_UNSUPPORTED, "no edid");
    }

    ScopedAStatus getDisplayName(int64_t display, std::string* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = "PCHM30-BOE-NT36525B";
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayVsyncPeriod(int64_t display, int32_t* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = disp_->vsyncPeriodNs();
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayedContentSample(int64_t, int64_t, int64_t, DisplayContentSample*) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }

    ScopedAStatus getDisplayedContentSamplingAttributes(int64_t, DisplayContentSamplingAttributes*) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }

    ScopedAStatus getDisplayPhysicalOrientation(int64_t display, Transform* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = Transform::NONE;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getHdrCapabilities(int64_t display, HdrCapabilities* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = HdrCapabilities{};
        return ScopedAStatus::ok();
    }

    ScopedAStatus getMaxVirtualDisplayCount(int32_t* out) override {
        *out = 0;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getPerFrameMetadataKeys(int64_t display, std::vector<PerFrameMetadataKey>* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        out->clear();
        return ScopedAStatus::ok();
    }

    ScopedAStatus getReadbackBufferAttributes(int64_t, ReadbackBufferAttributes*) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }

    ScopedAStatus getReadbackBufferFence(int64_t, ScopedFileDescriptor*) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }

    ScopedAStatus getRenderIntents(int64_t display, ColorMode, std::vector<RenderIntent>* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = {RenderIntent::COLORIMETRIC, RenderIntent::ENHANCE};
        return ScopedAStatus::ok();
    }

    ScopedAStatus getSupportedContentTypes(int64_t display, std::vector<ContentType>* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        out->clear();
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDisplayDecorationSupport(int64_t, std::optional<DisplayDecorationSupport>* out) override {
        *out = std::nullopt;
        return ScopedAStatus::ok();
    }

    ScopedAStatus registerCallback(const std::shared_ptr<IComposerCallback>& cb) override {
        {
            std::lock_guard<std::mutex> lk(cb_mutex_);
            cb_ = cb;
        }
        if (cb) {
            ALOGI("registerCallback: firing onHotplug(display=0, connected=true)");
            cb->onHotplug(kPrimaryDisplayId, true);
            if (!vsync_thread_.joinable()) {
                stop_vsync_ = false;
                vsync_thread_ = std::thread([this]() { vsyncLoop(); });
            }
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus setActiveConfig(int64_t display, int32_t config) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        if (config != kDefaultConfigId) return make_hwc_error(EX_BAD_CONFIG, "bad config");
        return ScopedAStatus::ok();
    }

    ScopedAStatus setActiveConfigWithConstraints(int64_t display, int32_t config,
                                                 const VsyncPeriodChangeConstraints&,
                                                 VsyncPeriodChangeTimeline* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        if (config != kDefaultConfigId) return make_hwc_error(EX_BAD_CONFIG, "bad config");
        out->newVsyncAppliedTimeNanos = now_monotonic_ns();
        out->refreshRequired = false;
        out->refreshTimeNanos = 0;
        return ScopedAStatus::ok();
    }

    ScopedAStatus setBootDisplayConfig(int64_t, int32_t) override { return ScopedAStatus::ok(); }
    ScopedAStatus clearBootDisplayConfig(int64_t) override { return ScopedAStatus::ok(); }
    ScopedAStatus getPreferredBootDisplayConfig(int64_t, int32_t* out) override {
        *out = kDefaultConfigId;
        return ScopedAStatus::ok();
    }
    ScopedAStatus setAutoLowLatencyMode(int64_t, bool) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }
    ScopedAStatus setClientTargetSlotCount(int64_t display, int32_t) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        return ScopedAStatus::ok();
    }
    ScopedAStatus setColorMode(int64_t display, ColorMode, RenderIntent) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        return ScopedAStatus::ok();
    }
    ScopedAStatus setContentType(int64_t display, ContentType) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        return ScopedAStatus::ok();
    }
    ScopedAStatus setDisplayedContentSamplingEnabled(int64_t, bool, FormatColorComponent, int64_t) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }
    enum class PowerProfile {
        SCREEN_OFF,
        SCREEN_ON_IDLE,
        TOUCH_BOOST,
    };

    class PowerController {
      public:
        static PowerController& instance() {
            static PowerController inst;
            return inst;
        }

        void startOnce() {
            std::lock_guard<std::mutex> lk(mu_);
            if (started_) return;
            started_ = true;
            wake_efd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            // Start in TOUCH_BOOST for snappy boot/unlock, then decay to SCREEN_ON_IDLE
            boost_deadline_ms_ = monoMs() + 2000;
            desired_ = PowerProfile::TOUCH_BOOST;
            force_apply_ = true;
            std::thread([this]() { loop(); }).detach();
            notifyLocked();
        }

        // Synchronous tiny 1-file helper called BEFORE panel-on modeset so QUPv3 SPI2
        // is guaranteed awake before NT36525B firmware reload runs.
        void ensureTouchSpiAwake() {
            writeSysfs("/sys/devices/platform/soc/4ac0000.geniqup/4a88000.spi/power/control", "on");
        }

        // 100% async on binder thread: updates desired profile and wakes background thread via eventfd!
        void setDisplayPower(bool on) {
            std::lock_guard<std::mutex> lk(mu_);
            display_on_ = on;
            if (on) {
                boost_deadline_ms_ = monoMs() + 1400;
                desired_ = PowerProfile::TOUCH_BOOST;
            } else {
                boost_deadline_ms_ = 0;
                desired_ = PowerProfile::SCREEN_OFF;
            }
            force_apply_ = true;
            notifyLocked();
        }

        // 100% async fast-path pulse (ZERO sysfs I/O on HWC3 binder thread!):
        // Called ONLY on real layer/geometry transitions (app launch, recents, interrupts, shade)
        // so static 4-layer Home stays in SCREEN_ON_IDLE while animations burst smoothly at 600-745MHz!
        void pulseBoost(int64_t hold_ms) {
            int64_t now = monoMs();
            std::lock_guard<std::mutex> lk(mu_);
            if (!display_on_) return;
            int64_t new_deadline = now + hold_ms;
            if (new_deadline > boost_deadline_ms_) {
                boost_deadline_ms_ = new_deadline;
            }
            if (desired_ != PowerProfile::TOUCH_BOOST) {
                desired_ = PowerProfile::TOUCH_BOOST;
                notifyLocked();
            }
        }

      private:
        static int64_t monoMs() {
            struct timespec ts{};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            return static_cast<int64_t>(ts.tv_sec) * 1000LL + (ts.tv_nsec / 1000000LL);
        }

        static void writeSysfs(const char* path, const char* val) {
            int fd = open(path, O_WRONLY | O_CLOEXEC);
            if (fd >= 0) {
                (void)write(fd, val, strlen(val));
                close(fd);
            }
        }

        static int openTouchDevice() {
            char path[64];
            char name[128];
            for (int i = 0; i < 16; ++i) {
                snprintf(path, sizeof(path), "/dev/input/event%d", i);
                int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                if (fd < 0) continue;
                memset(name, 0, sizeof(name));
                if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0) {
                    if (strstr(name, "nt36525b") || strstr(name, "touch") || strstr(name, "ts")) {
                        ALOGI("PowerController: bound event-driven touch-boost to %s (%s)", path, name);
                        return fd;
                    }
                }
                close(fd);
            }
            return -1;
        }

        void notifyLocked() {
            if (wake_efd_ >= 0) {
                uint64_t v = 1;
                (void)write(wake_efd_, &v, sizeof(v));
            }
        }

        void applyProfile(PowerProfile p) {
            if (p == PowerProfile::TOUCH_BOOST) {
                // v52 Power-Calibrated Touch & Animation Boost (1000ms hold):
                // With system_material_blur_enable=0 cutting UI GPU load 2-3x, GPU min=465MHz SVS
                // (scaling dynamically up to 745MHz only on real GPU demand) + Gold max=1.804GHz
                // avoids the inefficient 600-745MHz/2.016GHz voltage cliffs while staying 60 FPS!
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq", "1804800");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "1612800");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy4/schedutil/rate_limit_us", "1500");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us", "2000");
                writeSysfs("/sys/class/devfreq/5900000.gpu/max_freq", "745000000");
                writeSysfs("/sys/class/devfreq/5900000.gpu/min_freq", "465000000");
                writeSysfs("/sys/class/devfreq/5900000.gpu/polling_interval", "12");
                writeSysfs("/dev/cpuctl/top-app/cpu.uclamp.min", "24");
                writeSysfs("/dev/cpuctl/foreground/cpu.uclamp.min", "12");
                writeSysfs("/dev/cpuctl/background/cpu.uclamp.max", "24");
                writeSysfs("/dev/cpuctl/system-background/cpu.uclamp.max", "16");
            } else if (p == PowerProfile::SCREEN_ON_IDLE) {
                // Steady non-touch >1.0s (Bilibili playback, reading, static Home):
                // clamps GPU to 320..465MHz SVS + Gold max 1.401GHz + Silver max 1.420GHz + uclamp=4!
                writeSysfs("/dev/cpuctl/top-app/cpu.uclamp.min", "4");
                writeSysfs("/dev/cpuctl/foreground/cpu.uclamp.min", "0");
                writeSysfs("/dev/cpuctl/background/cpu.uclamp.max", "20");
                writeSysfs("/dev/cpuctl/system-background/cpu.uclamp.max", "14");
                writeSysfs("/sys/class/devfreq/5900000.gpu/min_freq", "320000000");
                writeSysfs("/sys/class/devfreq/5900000.gpu/max_freq", "465000000");
                writeSysfs("/sys/class/devfreq/5900000.gpu/polling_interval", "30");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy4/schedutil/rate_limit_us", "8000");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us", "5000");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq", "1401600");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "1420800");
            } else {
                // v51 Deep Screen-OFF Standby:
                // Let 4a88000.spi runtime-suspend (gates gcc_qupv3_wrap_0_* clocks!), clamp GPU/CPU SVS,
                // zero uclamp floor, and strictly cap ALL background cgroups to 10-12%!
                writeSysfs("/sys/devices/platform/soc/4ac0000.geniqup/4a88000.spi/power/control", "auto");
                writeSysfs("/dev/cpuctl/top-app/cpu.uclamp.min", "0");
                writeSysfs("/dev/cpuctl/foreground/cpu.uclamp.min", "0");
                writeSysfs("/dev/cpuctl/background/cpu.uclamp.max", "10");
                writeSysfs("/dev/cpuctl/system-background/cpu.uclamp.max", "10");
                writeSysfs("/dev/cpuctl/bg/cpu.uclamp.max", "10");
                writeSysfs("/dev/cpuctl/l-background/cpu.uclamp.max", "10");
                writeSysfs("/dev/cpuctl/restricted-background/cpu.uclamp.max", "10");
                writeSysfs("/dev/cpuctl/h-background/cpu.uclamp.max", "12");
                writeSysfs("/sys/class/devfreq/5900000.gpu/min_freq", "320000000");
                writeSysfs("/sys/class/devfreq/5900000.gpu/max_freq", "320000000");
                writeSysfs("/sys/class/devfreq/5900000.gpu/polling_interval", "50");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy4/schedutil/rate_limit_us", "20000");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us", "15000");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq", "902400");
                writeSysfs("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "1017600");
            }
        }

        void loop() {
            int ts_fd = -1;
            int retries = 0;
            struct input_event evs[32];
            while (true) {
                if (ts_fd < 0 && retries < 30) {
                    ts_fd = openTouchDevice();
                    if (ts_fd < 0) retries++;
                }

                PowerProfile to_apply = PowerProfile::TOUCH_BOOST;
                bool need_apply = false;
                int timeout_ms = -1;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (display_on_ && desired_ == PowerProfile::TOUCH_BOOST) {
                        int64_t rem = boost_deadline_ms_ - monoMs();
                        if (rem <= 0) {
                            desired_ = PowerProfile::SCREEN_ON_IDLE;
                        } else {
                            timeout_ms = static_cast<int>(rem);
                        }
                    }
                    if (force_apply_ || desired_ != applied_) {
                        to_apply = desired_;
                        applied_ = desired_;
                        force_apply_ = false;
                        need_apply = true;
                    }
                }
                if (need_apply) {
                    applyProfile(to_apply);
                }

                if (ts_fd < 0 && retries < 30 && (timeout_ms < 0 || timeout_ms > 1000)) {
                    timeout_ms = 1000;
                }

                struct pollfd pfds[2]{};
                nfds_t nfds = 0;
                int efd_idx = -1;
                int ts_idx = -1;
                if (wake_efd_ >= 0) {
                    efd_idx = static_cast<int>(nfds);
                    pfds[nfds].fd = wake_efd_;
                    pfds[nfds].events = POLLIN;
                    nfds++;
                }
                if (ts_fd >= 0) {
                    ts_idx = static_cast<int>(nfds);
                    pfds[nfds].fd = ts_fd;
                    pfds[nfds].events = POLLIN;
                    nfds++;
                }

                if (nfds == 0) {
                    usleep(500000);
                    continue;
                }

                int rc = poll(pfds, nfds, timeout_ms);
                if (rc < 0) {
                    if (errno == EINTR) continue;
                    usleep(100000);
                    continue;
                }

                if (efd_idx >= 0 && (pfds[efd_idx].revents & POLLIN)) {
                    uint64_t dummy = 0;
                    while (read(wake_efd_, &dummy, sizeof(dummy)) > 0) {}
                }

                if (ts_idx >= 0 && (pfds[ts_idx].revents & POLLIN)) {
                    bool got_touch = false;
                    while (true) {
                        ssize_t n = read(ts_fd, evs, sizeof(evs));
                        if (n <= 0) break;
                        got_touch = true;
                    }
                    if (got_touch) {
                        std::lock_guard<std::mutex> lk(mu_);
                        if (display_on_) {
                            boost_deadline_ms_ = monoMs() + 1000;
                            desired_ = PowerProfile::TOUCH_BOOST;
                        }
                    }
                }
            }
        }

        std::mutex mu_;
        bool started_ = false;
        bool display_on_ = true;
        bool force_apply_ = true;
        PowerProfile desired_ = PowerProfile::TOUCH_BOOST;
        PowerProfile applied_ = PowerProfile::SCREEN_OFF;
        int64_t boost_deadline_ms_ = 0;
        int wake_efd_ = -1;
    };

    ScopedAStatus setPowerMode(int64_t display, PowerMode mode) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        bool on = (mode != PowerMode::OFF);
        PowerController::instance().startOnce();
        if (on) {
            PowerController::instance().ensureTouchSpiAwake();
            PowerController::instance().setDisplayPower(true);
        }
        disp_->setPower(on);
        if (!on) {
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                prev_device_layer_ids_.clear();
                stable_hw_frames_ = 0;
            }
            PowerController::instance().setDisplayPower(false);
        }
        return ScopedAStatus::ok();
    }
    ScopedAStatus setReadbackBuffer(int64_t, const NativeHandle&, const ScopedFileDescriptor&) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }
    ScopedAStatus setVsyncEnabled(int64_t display, bool enabled) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        {
            std::lock_guard<std::mutex> lk(vsync_cv_mutex_);
            vsync_enabled_ = enabled;
        }
        vsync_cv_.notify_one();
        return ScopedAStatus::ok();
    }
    ScopedAStatus setIdleTimerEnabled(int64_t, int32_t) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }
    ScopedAStatus getOverlaySupport(OverlayProperties* out) override {
        *out = OverlayProperties{};
        return ScopedAStatus::ok();
    }
    ScopedAStatus getHdrConversionCapabilities(std::vector<HdrConversionCapability>* out) override {
        out->clear();
        return ScopedAStatus::ok();
    }
    ScopedAStatus setHdrConversionStrategy(const HdrConversionStrategy&, Hdr* out) override {
        *out = Hdr::INVALID;
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }
    ScopedAStatus setRefreshRateChangedCallbackDebugEnabled(int64_t, bool) override {
        return ScopedAStatus::ok();
    }
    ScopedAStatus notifyExpectedPresent(int64_t, const ClockMonotonicTimestamp&, int32_t) override {
        return ScopedAStatus::ok();
    }
    ScopedAStatus getMaxLayerPictureProfiles(int64_t, int32_t* out) override {
        *out = 0;
        return ScopedAStatus::ok();
    }
    ScopedAStatus startHdcpNegotiation(int64_t, const HdcpLevels&) override {
        return ScopedAStatus::ok();
    }
    ScopedAStatus getLuts(int64_t, const std::vector<Buffer>&, std::vector<Luts>* out) override {
        out->clear();
        return ScopedAStatus::ok();
    }

  private:
    void destroyLayerResourcesLocked(LayerState& L) {
        if (L.acquire_fence >= 0) {
            close(L.acquire_fence);
            L.acquire_fence = -1;
        }
        for (auto& kv : L.buffer_slots) {
            disp_->freeBuffer(kv.second);
        }
        L.buffer_slots.clear();
    }

    CachedBuffer* getLayerBufferLocked(LayerState& L) {
        if (!L.has_buffer || L.active_slot < 0) return nullptr;
        auto it = L.buffer_slots.find(L.active_slot);
        if (it == L.buffer_slots.end() || it->second.dmabuf_fd < 0) return nullptr;
        return &it->second;
    }

    bool layerNeedsVigLocked(LayerState& L) {
        CachedBuffer* buf = getLayerBufferLocked(L);
        if (!buf) return false;
        if (is_yuv_fourcc(buf->drm_fourcc)) return true;
        int32_t dw = L.display_frame.right - L.display_frame.left;
        int32_t dh = L.display_frame.bottom - L.display_frame.top;
        float sw = L.source_crop.right - L.source_crop.left;
        float sh = L.source_crop.bottom - L.source_crop.top;
        return (std::fabs(sw - static_cast<float>(dw)) > 0.5f ||
                std::fabs(sh - static_cast<float>(dh)) > 0.5f);
    }

    bool isLayerEligibleForPlaneLocked(LayerState& L, size_t plane_idx, bool is_bottom_plane) {
        if (L.requested_comp != Composition::DEVICE) return false;
        if (L.transform != Transform::NONE) return false;
        if (L.has_color_transform || L.has_sideband) return false;
        if (L.plane_alpha <= 0.001f || L.plane_alpha > 1.001f) return false;

        CachedBuffer* buf = getLayerBufferLocked(L);
        if (!buf || buf->width == 0 || buf->height == 0) return false;

        int32_t dw = L.display_frame.right - L.display_frame.left;
        int32_t dh = L.display_frame.bottom - L.display_frame.top;
        if (dw <= 0 || dh <= 0) return false;
        if (L.display_frame.left < 0 || L.display_frame.top < 0 ||
            L.display_frame.right > static_cast<int32_t>(disp_->width()) ||
            L.display_frame.bottom > static_cast<int32_t>(disp_->height())) {
            return false;
        }

        float sw = L.source_crop.right - L.source_crop.left;
        float sh = L.source_crop.bottom - L.source_crop.top;
        if (sw < 1.0f || sh < 1.0f) return false;
        if (L.source_crop.left < 0.0f || L.source_crop.top < 0.0f ||
            L.source_crop.right > static_cast<float>(buf->width) + 0.5f ||
            L.source_crop.bottom > static_cast<float>(buf->height) + 0.5f) {
            return false;
        }

        const auto& pinfo = disp_->planeInfo(plane_idx);
        bool scaled = (std::fabs(sw - static_cast<float>(dw)) > 0.5f ||
                       std::fabs(sh - static_cast<float>(dh)) > 0.5f);
        if (scaled && !pinfo.is_vig) return false;

        bool need_alpha = (L.blend_mode != BlendMode::NONE) && has_alpha_fourcc(buf->drm_fourcc);
        uint32_t req_fmt = need_alpha ? buf->drm_fourcc : opaque_fourcc_for(buf->drm_fourcc);
        if (is_yuv_fourcc(req_fmt)) {
            if (!pinfo.is_vig || buf->num_planes < 2) return false;
        }
        if (!pinfo.supportsFormat(req_fmt)) return false;

        if (!is_bottom_plane) {
            if (L.blend_mode == BlendMode::PREMULTIPLIED && !pinfo.has_blend_premult) return false;
            if (L.blend_mode == BlendMode::COVERAGE && !pinfo.has_blend_coverage) return false;
        } else {
            if (L.blend_mode != BlendMode::NONE && L.blend_mode != BlendMode::PREMULTIPLIED &&
                L.blend_mode != BlendMode::COVERAGE) {
                return false;
            }
        }
        return true;
    }

    bool fillPlaneEntryLocked(LayerState& L, size_t plane_idx, uint32_t zpos, PlaneCommitEntry& out,
                              bool take_fence) {
        CachedBuffer* buf = getLayerBufferLocked(L);
        if (!buf) return false;
        out.plane_idx = plane_idx;
        out.layer_id = L.id;
        out.buf = buf;
        out.in_fence_fd = -1;
        if (take_fence && L.acquire_fence >= 0) {
            out.in_fence_fd = L.acquire_fence;
            L.acquire_fence = -1;
        }
        out.zpos = zpos;
        out.alpha = std::clamp(L.plane_alpha, 0.0f, 1.0f);
        out.blend = L.blend_mode;
        out.src_x_fp16 = static_cast<uint32_t>(std::max(0.0f, L.source_crop.left) * 65536.0f);
        out.src_y_fp16 = static_cast<uint32_t>(std::max(0.0f, L.source_crop.top) * 65536.0f);
        out.src_w_fp16 = static_cast<uint32_t>(std::max(1.0f, L.source_crop.right - L.source_crop.left) * 65536.0f);
        out.src_h_fp16 = static_cast<uint32_t>(std::max(1.0f, L.source_crop.bottom - L.source_crop.top) * 65536.0f);
        out.crtc_x = L.display_frame.left;
        out.crtc_y = L.display_frame.top;
        out.crtc_w = static_cast<uint32_t>(L.display_frame.right - L.display_frame.left);
        out.crtc_h = static_cast<uint32_t>(L.display_frame.bottom - L.display_frame.top);
        return true;
    }

    std::vector<ChangedCompositionLayer> computeValidationLocked() {
        std::lock_guard<std::mutex> lk(state_mutex_);

        // Collect all layers sorted ascending by (z_order, layer_id)
        std::vector<LayerState*> sorted;
        sorted.reserve(layers_.size());
        for (auto& kv : layers_) {
            kv.second.validated_comp = Composition::CLIENT;
            sorted.push_back(&kv.second);
        }
        std::sort(sorted.begin(), sorted.end(), [](const LayerState* a, const LayerState* b) {
            if (a->z_order != b->z_order) return a->z_order < b->z_order;
            return a->id < b->id;
        });

        ValidatedPlan plan{};
        plan.mode = ValidatedPlan::Mode::CLIENT_ONLY;
        plan.use_client_target = true;

        const size_t nplanes = disp_->planeCount();
        bool can_hw_overlay = display_color_transform_identity_ && !disp_->needsModeset() &&
                              nplanes >= 2 && !sorted.empty();

        // Strategy 1: FULL HARDWARE OVERLAY (1..3 layers -> 0 CLIENT layers -> ZERO GPU RenderEngine!)
        // v48 Stability Hysteresis: require 15 consecutive 1..3-layer frames (~250ms) before promoting
        // CLIENT_ONLY -> FULL_DEVICE so rapid app-to-app interrupt animations (which oscillate 3<->5 layers)
        // stay rock-steady in CLIENT_ONLY with ZERO CompositionStrategyPredictionMiss stalls!
        if (can_hw_overlay && sorted.size() <= nplanes) {
            if (validated_plan_.mode == ValidatedPlan::Mode::FULL_DEVICE || ++stable_hw_frames_ >= 15) {
                // Find if at most 1 layer needs VIG (scaled or YUV); assign it to plane 0 (VIG)
                int vig_layer_idx = -1;
                int vig_count = 0;
                for (size_t i = 0; i < sorted.size(); ++i) {
                    if (layerNeedsVigLocked(*sorted[i])) {
                        vig_layer_idx = static_cast<int>(i);
                        vig_count++;
                    }
                }

                if (vig_count <= 1) {
                    std::vector<size_t> assigned_plane(sorted.size(), 0);
                    if (vig_count == 1) {
                        assigned_plane[static_cast<size_t>(vig_layer_idx)] = 0;
                        size_t next_dma = 1;
                        for (size_t i = 0; i < sorted.size(); ++i) {
                            if (static_cast<int>(i) == vig_layer_idx) continue;
                            assigned_plane[i] = next_dma++;
                        }
                    } else {
                        for (size_t i = 0; i < sorted.size(); ++i) {
                            assigned_plane[i] = i;
                        }
                    }

                    bool all_ok = true;
                    std::vector<PlaneCommitEntry> test_entries;
                    test_entries.reserve(sorted.size());
                    for (size_t i = 0; i < sorted.size(); ++i) {
                        if (!isLayerEligibleForPlaneLocked(*sorted[i], assigned_plane[i], i == 0)) {
                            all_ok = false;
                            break;
                        }
                        PlaneCommitEntry pe{};
                        if (!fillPlaneEntryLocked(*sorted[i], assigned_plane[i], static_cast<uint32_t>(i),
                                                  pe, /*take_fence=*/false)) {
                            all_ok = false;
                            break;
                        }
                        test_entries.push_back(pe);
                    }

                    if (all_ok && disp_->testAtomicPlan(test_entries)) {
                        plan.mode = ValidatedPlan::Mode::FULL_DEVICE;
                        plan.use_client_target = false;
                        for (size_t i = 0; i < sorted.size(); ++i) {
                            sorted[i]->validated_comp = Composition::DEVICE;
                            plan.entries.push_back({assigned_plane[i], sorted[i]->id, static_cast<uint32_t>(i)});
                        }
                    } else {
                        stable_hw_frames_ = 0;
                    }
                } else {
                    stable_hw_frames_ = 0;
                }
            }
        } else {
            stable_hw_frames_ = 0;
        }

        // Strategy 2 (v47): Clean CLIENT_ONLY fallback for >3 layers / complex effects.
        // Removing HYBRID eliminates 25ms dequeueBuffer stalls and stale-ClientTarget misses on 4-layer Launcher,
        // while keeping 100% zero-GPU FULL_DEVICE hardware overlay for 1..3 layer apps (Settings, Video, Chrome, Games)!

        validated_plan_ = std::move(plan);

        // v51 Transition-Only Async Animation Boost: hash layer IDs & geometry so we boost ONLY
        // when windows/layers are actually animating, appearing, resizing, or switching composition —
        // NOT on a static 4-layer Home screen redrawing a clock/notification tick!
        uint64_t geom_sig = 1469598103934665603ULL;
        auto gmix = [&](uint64_t v) {
            geom_sig ^= v;
            geom_sig *= 1099511628211ULL;
        };
        gmix(sorted.size());
        for (const LayerState* ls : sorted) {
            gmix(static_cast<uint64_t>(ls->id));
            gmix(static_cast<uint32_t>(ls->display_frame.left));
            gmix(static_cast<uint32_t>(ls->display_frame.top));
            gmix(static_cast<uint32_t>(ls->display_frame.right));
            gmix(static_cast<uint32_t>(ls->display_frame.bottom));
            gmix(static_cast<uint64_t>(lround(static_cast<double>(ls->plane_alpha) * 1000.0)));
        }

        std::vector<ChangedCompositionLayer> changes;
        for (const auto& kv : layers_) {
            if (kv.second.sf_known_comp != kv.second.validated_comp) {
                changes.push_back(ChangedCompositionLayer{kv.first, kv.second.validated_comp});
            }
        }
        if (geom_sig != last_geom_sig_ || !changes.empty()) {
            last_geom_sig_ = geom_sig;
            if (sorted.size() >= 4 || !changes.empty()) {
                PowerController::instance().pulseBoost(700);
            }
        }
        return changes;
    }

    void presentValidatedPlan(std::vector<CommandResultPayload>* results) {
        std::vector<PlaneCommitEntry> commit_entries;
        std::vector<int64_t> cur_device_ids;
        std::vector<int64_t> prev_device_ids;
        ValidatedPlan::Mode mode = ValidatedPlan::Mode::CLIENT_ONLY;
        bool use_client_fallback = false;
        int fallback_client_slot = active_client_slot_;
        int fallback_client_fence = -1;

        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            mode = validated_plan_.mode;
            for (int64_t lid : prev_device_layer_ids_) {
                if (layers_.count(lid) > 0) {
                    prev_device_ids.push_back(lid);
                }
            }

            if (mode == ValidatedPlan::Mode::CLIENT_ONLY || validated_plan_.entries.empty()) {
                use_client_fallback = true;
                fallback_client_fence = active_client_acquire_fence_;
                active_client_acquire_fence_ = -1;
            } else {
                bool build_ok = true;
                for (const auto& pe_spec : validated_plan_.entries) {
                    if (pe_spec.layer_id < 0) {
                        CachedBuffer* ct_buf = disp_->getClientTargetBuffer(active_client_slot_);
                        if (!ct_buf) {
                            build_ok = false;
                            break;
                        }
                        PlaneCommitEntry ct_e{};
                        ct_e.plane_idx = pe_spec.plane_idx;
                        ct_e.layer_id = -1;
                        ct_e.buf = ct_buf;
                        ct_e.in_fence_fd = active_client_acquire_fence_;
                        active_client_acquire_fence_ = -1;
                        ct_e.zpos = pe_spec.zpos;
                        ct_e.alpha = 1.0f;
                        ct_e.blend = BlendMode::NONE;
                        ct_e.src_w_fp16 = std::min(ct_buf->width, disp_->width()) << 16;
                        ct_e.src_h_fp16 = std::min(ct_buf->height, disp_->height()) << 16;
                        ct_e.crtc_w = disp_->width();
                        ct_e.crtc_h = disp_->height();
                        commit_entries.push_back(ct_e);
                    } else {
                        auto it = layers_.find(pe_spec.layer_id);
                        if (it == layers_.end()) {
                            build_ok = false;
                            break;
                        }
                        PlaneCommitEntry le{};
                        if (!fillPlaneEntryLocked(it->second, pe_spec.plane_idx, pe_spec.zpos, le,
                                                  /*take_fence=*/true)) {
                            build_ok = false;
                            break;
                        }
                        commit_entries.push_back(le);
                        cur_device_ids.push_back(pe_spec.layer_id);
                    }
                }
                if (!build_ok) {
                    for (auto& e : commit_entries) {
                        if (e.in_fence_fd >= 0) close(e.in_fence_fd);
                    }
                    commit_entries.clear();
                    cur_device_ids.clear();
                    use_client_fallback = true;
                    mode = ValidatedPlan::Mode::CLIENT_ONLY;
                    fallback_client_fence = active_client_acquire_fence_;
                    active_client_acquire_fence_ = -1;
                }
            }
            prev_device_layer_ids_ = cur_device_ids;
        }

        int pfence = -1;
        bool ok = false;
        if (use_client_fallback) {
            ok = disp_->presentClientTargetOnly(fallback_client_slot, fallback_client_fence, &pfence);
        } else {
            ok = disp_->presentPlan(commit_entries, &pfence);
        }

        total_presents_++;
        if (mode == ValidatedPlan::Mode::FULL_DEVICE && ok) {
            full_hw_presents_++;
        } else if (mode == ValidatedPlan::Mode::HYBRID && ok) {
            hybrid_presents_++;
        } else {
            client_presents_++;
        }
        if ((total_presents_ % 600) == 1 || (total_presents_ % 600) == 0) {
            ALOGI("v48 HWC3 overlay stats: total=%llu full_hw=%llu hybrid=%llu client=%llu",
                  static_cast<unsigned long long>(total_presents_),
                  static_cast<unsigned long long>(full_hw_presents_),
                  static_cast<unsigned long long>(hybrid_presents_),
                  static_cast<unsigned long long>(client_presents_));
        }

        // Emit ReleaseFences for previous frame's DEVICE layers (signaled when this frame latches!)
        if (!prev_device_ids.empty() && pfence >= 0) {
            ReleaseFences rf{};
            rf.display = kPrimaryDisplayId;
            for (int64_t lid : prev_device_ids) {
                int rfd = fcntl(pfence, F_DUPFD_CLOEXEC, 0);
                if (rfd >= 0) {
                    ReleaseFences::Layer rfl{};
                    rfl.layer = lid;
                    rfl.fence = ScopedFileDescriptor(rfd);
                    rf.layers.push_back(std::move(rfl));
                }
            }
            if (!rf.layers.empty()) {
                results->push_back(
                    CommandResultPayload::make<CommandResultPayload::releaseFences>(std::move(rf)));
            }
        }

        PresentFence pf{};
        pf.display = kPrimaryDisplayId;
        pf.fence = ScopedFileDescriptor(pfence);
        results->push_back(
            CommandResultPayload::make<CommandResultPayload::presentFence>(std::move(pf)));
    }

    void vsyncLoop() {
        struct sched_param sp{};
        sp.sched_priority = 2;
        if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
            setpriority(PRIO_PROCESS, 0, -10);
        }
        while (!stop_vsync_) {
            {
                std::unique_lock<std::mutex> lk(vsync_cv_mutex_);
                vsync_cv_.wait(lk, [this]() { return stop_vsync_.load() || vsync_enabled_.load(); });
            }
            if (stop_vsync_) break;
            int64_t ts = disp_->waitVBlank();
            if (!vsync_enabled_ || stop_vsync_) continue;
            std::shared_ptr<IComposerCallback> cb;
            {
                std::lock_guard<std::mutex> lk(cb_mutex_);
                cb = cb_;
            }
            if (cb) {
                cb->onVsync(kPrimaryDisplayId, ts, disp_->vsyncPeriodNs());
            }
        }
    }

    std::shared_ptr<DrmDisplay> disp_;
    std::mutex state_mutex_;
    int64_t next_layer_id_ = 1;
    std::unordered_map<int64_t, LayerState> layers_;
    bool display_color_transform_identity_ = true;
    ValidatedPlan validated_plan_{};
    std::vector<int64_t> prev_device_layer_ids_;
    uint32_t stable_hw_frames_ = 0;
    uint64_t last_geom_sig_ = 0;

    int32_t active_client_slot_ = 0;
    int active_client_acquire_fence_ = -1;

    uint64_t total_presents_ = 0;
    uint64_t full_hw_presents_ = 0;
    uint64_t hybrid_presents_ = 0;
    uint64_t client_presents_ = 0;

    std::mutex cb_mutex_;
    std::shared_ptr<IComposerCallback> cb_;
    std::mutex vsync_cv_mutex_;
    std::condition_variable vsync_cv_;
    std::atomic<bool> vsync_enabled_{false};
    std::atomic<bool> stop_vsync_{false};
    std::thread vsync_thread_;
};

class Pchm30Composer : public BnComposer {
  public:
    explicit Pchm30Composer(std::shared_ptr<DrmDisplay> disp) : disp_(std::move(disp)) {}

    ScopedAStatus createClient(std::shared_ptr<IComposerClient>* out) override {
        auto client = ndk::SharedRefBase::make<Pchm30ComposerClient>(disp_);
        *out = client;
        ALOGI("Created Pchm30ComposerClient (v46 3-plane DPU overlay)");
        return ScopedAStatus::ok();
    }

    ScopedAStatus getCapabilities(std::vector<Capability>* out) override {
        out->clear();
        return ScopedAStatus::ok();
    }

  private:
    std::shared_ptr<DrmDisplay> disp_;
};

}  // namespace

int main() {
    struct sched_param sp{};
    sp.sched_priority = 1;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        setpriority(PRIO_PROCESS, 0, -10);
    }
    ALOGI("Starting PCHM30 Open-Source DRM Atomic KMS IComposer3 service (v51 RT + HW-VBlank + Async PowerController)...");
    auto disp = std::make_shared<DrmDisplay>();
    if (!disp->init()) {
        ALOGE("DrmDisplay::init() failed!");
        fprintf(stderr, "[pchm30_drm_hwc3] DrmDisplay::init() failed!\n");
        return 1;
    }

    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    auto composer = ndk::SharedRefBase::make<Pchm30Composer>(disp);
    const std::string instance = std::string(BnComposer::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(composer->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", instance.c_str(), status);
        fprintf(stderr, "[pchm30_drm_hwc3] addService(%s) failed: %d\n", instance.c_str(), status);
        return 1;
    }

    ALOGI("Registered %s successfully! Joining binder threadpool.", instance.c_str());
    fprintf(stderr, "[pchm30_drm_hwc3] Registered %s successfully!\n", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
