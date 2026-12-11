#include <aidl/android/hardware/common/NativeHandle.h>
#include <aidl/android/hardware/drm/HdcpLevels.h>
#include <aidl/android/hardware/graphics/common/BlendMode.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/DisplayDecorationSupport.h>
#include <aidl/android/hardware/graphics/common/Hdr.h>
#include <aidl/android/hardware/graphics/common/HdrConversionCapability.h>
#include <aidl/android/hardware/graphics/common/HdrConversionStrategy.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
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
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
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
using ::aidl::android::hardware::graphics::common::Dataspace;
using ::aidl::android::hardware::graphics::common::DisplayDecorationSupport;
using ::aidl::android::hardware::graphics::common::Hdr;
using ::aidl::android::hardware::graphics::common::HdrConversionCapability;
using ::aidl::android::hardware::graphics::common::HdrConversionStrategy;
using ::aidl::android::hardware::graphics::common::PixelFormat;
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
    uint32_t gem_handle = 0;
    uint32_t fb_id = 0;
};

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

                    // Pick CRTC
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

        // Find primary plane for crtc_index_
        drmModePlaneRes* pres = drmModeGetPlaneResources(drm_fd_);
        if (pres) {
            for (uint32_t i = 0; i < pres->count_planes; ++i) {
                drmModePlane* pl = drmModeGetPlane(drm_fd_, pres->planes[i]);
                if (!pl) continue;
                if (pl->possible_crtcs & (1U << crtc_index_)) {
                    uint64_t ptype = get_prop_value(drm_fd_, pl->plane_id, DRM_MODE_OBJECT_PLANE, "type");
                    if (ptype == DRM_PLANE_TYPE_PRIMARY) {
                        plane_id_ = pl->plane_id;
                        drmModeFreePlane(pl);
                        break;
                    }
                }
                drmModeFreePlane(pl);
            }
            drmModeFreePlaneResources(pres);
        }
        if (!plane_id_) {
            ALOGE("Failed to find DRM primary plane!");
            return false;
        }

        // Look up atomic properties
        prop_conn_crtc_id_ = find_prop_id(drm_fd_, conn_id_, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
        prop_crtc_active_ = find_prop_id(drm_fd_, crtc_id_, DRM_MODE_OBJECT_CRTC, "ACTIVE");
        prop_crtc_mode_id_ = find_prop_id(drm_fd_, crtc_id_, DRM_MODE_OBJECT_CRTC, "MODE_ID");
        prop_crtc_out_fence_ = find_prop_id(drm_fd_, crtc_id_, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR");
        prop_plane_fb_id_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "FB_ID");
        prop_plane_crtc_id_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
        prop_plane_src_x_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "SRC_X");
        prop_plane_src_y_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "SRC_Y");
        prop_plane_src_w_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "SRC_W");
        prop_plane_src_h_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "SRC_H");
        prop_plane_crtc_x_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "CRTC_X");
        prop_plane_crtc_y_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
        prop_plane_crtc_w_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "CRTC_W");
        prop_plane_crtc_h_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "CRTC_H");
        prop_plane_in_fence_ = find_prop_id(drm_fd_, plane_id_, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD");

        if (drmModeCreatePropertyBlob(drm_fd_, &mode_, sizeof(mode_), &mode_blob_id_) != 0) {
            ALOGE("drmModeCreatePropertyBlob failed: %s", strerror(errno));
            return false;
        }

        // Discover sysfs backlight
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

        ALOGI("DRM initialized cleanly: plane=%u mode_blob=%u out_fence_prop=%u in_fence_prop=%u",
              plane_id_, mode_blob_id_, prop_crtc_out_fence_, prop_plane_in_fence_);
        return true;
    }

    ~DrmDisplay() {
        clearSlots();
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
        // Defer turning backlight ON until after the first valid frame's atomic modeset + VBlank
        // completes, eliminating wake-up / charging-animation screen flash and stale-GRAM flicker.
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
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_fb_id_, 0);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_id_, 0);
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
        } else {
            need_modeset_ = true;
            if (last_brightness_ <= 0.0f) last_brightness_ = 0.85f;
        }
        return true;
    }

    void updateClientTargetSlot(int32_t slot, const NativeHandle& nh) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (nh.fds.empty() || nh.ints.size() < static_cast<size_t>(PCHM30_NUM_INTS)) {
            return;
        }
        int src_fd = nh.fds[0].get();
        if (src_fd < 0) return;

        pchm30_handle_t hdr{};
        memcpy(&hdr.magic_gmsm, nh.ints.data(), PCHM30_NUM_INTS * sizeof(int32_t));
        uint64_t bid = pchm30_u64(hdr.buffer_id_lo, hdr.buffer_id_hi);

        auto& entry = slots_[slot];
        if (entry.fb_id != 0 && entry.buffer_id == bid && hdr.pchm30_magic == PCHM30_HANDLE_MAGIC) {
            // Same buffer already imported for this slot
            return;
        }
        freeSlotLocked(entry);

        int dup_fd = fcntl(src_fd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) return;

        entry.dmabuf_fd = dup_fd;
        if (hdr.pchm30_magic == PCHM30_HANDLE_MAGIC) {
            entry.buffer_id = bid;
            entry.width = hdr.width;
            entry.height = hdr.height;
            entry.byte_stride = hdr.byte_stride;
            entry.drm_fourcc = hdr.drm_fourcc;
        } else {
            entry.buffer_id = 0;
            entry.width = width_;
            entry.height = height_;
            entry.byte_stride = pchm30_align_up(width_, 64) * 4;
            entry.drm_fourcc = DRM_FORMAT_XBGR8888;
        }
    }

    bool presentSlot(int32_t slot, int acquire_fence_fd, int* out_present_fence_fd) {
        if (out_present_fence_fd) *out_present_fence_fd = -1;
        std::lock_guard<std::mutex> lk(mutex_);

        if (!power_on_) {
            if (acquire_fence_fd >= 0) close(acquire_fence_fd);
            return true;
        }

        auto it = slots_.find(slot);
        if (it == slots_.end() || it->second.dmabuf_fd < 0) {
            if (acquire_fence_fd >= 0) close(acquire_fence_fd);
            return false;
        }

        CachedBuffer& buf = it->second;
        if (buf.fb_id == 0) {
            if (drmPrimeFDToHandle(drm_fd_, buf.dmabuf_fd, &buf.gem_handle) != 0) {
                ALOGE("drmPrimeFDToHandle(fd=%d) failed: %s", buf.dmabuf_fd, strerror(errno));
                if (acquire_fence_fd >= 0) close(acquire_fence_fd);
                return false;
            }
            uint32_t handles[4] = {buf.gem_handle, 0, 0, 0};
            uint32_t pitches[4] = {buf.byte_stride, 0, 0, 0};
            uint32_t offsets[4] = {0, 0, 0, 0};
            // Primary plane scanout: prefer opaque XBGR8888 for RGBA_8888 buffers
            uint32_t fmt = (buf.drm_fourcc == DRM_FORMAT_ABGR8888) ? DRM_FORMAT_XBGR8888 : buf.drm_fourcc;
            if (drmModeAddFB2(drm_fd_, buf.width, buf.height, fmt, handles, pitches, offsets, &buf.fb_id, 0) != 0) {
                // Retry with original fourcc if needed
                if (drmModeAddFB2(drm_fd_, buf.width, buf.height, buf.drm_fourcc, handles, pitches, offsets, &buf.fb_id, 0) != 0) {
                    ALOGE("drmModeAddFB2(%ux%u fmt=0x%x pitch=%u) failed: %s",
                          buf.width, buf.height, fmt, buf.byte_stride, strerror(errno));
                    if (acquire_fence_fd >= 0) close(acquire_fence_fd);
                    return false;
                }
            }
        }

        // True pipelined 60 FPS atomic KMS presentation:
        // - On steady-state frames (!need_modeset_), use DRM_MODE_ATOMIC_NONBLOCK + IN_FENCE_FD
        //   so SurfaceFlinger returns in <1ms and renders Frame N+1 while MDP5 scans out Frame N!
        //   Pacing against prev_out_fence_ ensures we never hit -EBUSY if two frames arrive inside one VBlank.
        // - On modeset wake-up (need_modeset_), stay synchronous + wait acquire_fence + 3 VBlanks before BL ON.
        int in_fence = -1;
        uint32_t flags = 0;

        if (need_modeset_) {
            if (prev_out_fence_ >= 0) {
                close(prev_out_fence_);
                prev_out_fence_ = -1;
            }
            if (acquire_fence_fd >= 0) {
                struct pollfd pfd{acquire_fence_fd, POLLIN, 0};
                poll(&pfd, 1, 500);
                close(acquire_fence_fd);
                acquire_fence_fd = -1;
            }
            flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
        } else {
            if (prev_out_fence_ >= 0) {
                struct pollfd pfd{prev_out_fence_, POLLIN, 0};
                poll(&pfd, 1, 35);
                close(prev_out_fence_);
                prev_out_fence_ = -1;
            }
            if (acquire_fence_fd >= 0 && prop_plane_in_fence_) {
                in_fence = acquire_fence_fd;
                acquire_fence_fd = -1;
            } else if (acquire_fence_fd >= 0) {
                struct pollfd pfd{acquire_fence_fd, POLLIN, 0};
                poll(&pfd, 1, 500);
                close(acquire_fence_fd);
                acquire_fence_fd = -1;
            }
            flags |= DRM_MODE_ATOMIC_NONBLOCK;
        }

        drmModeAtomicReq* req = drmModeAtomicAlloc();
        if (!req) {
            if (in_fence >= 0) close(in_fence);
            return false;
        }

        if (need_modeset_) {
            drmModeAtomicAddProperty(req, conn_id_, prop_conn_crtc_id_, crtc_id_);
            drmModeAtomicAddProperty(req, crtc_id_, prop_crtc_active_, 1);
            drmModeAtomicAddProperty(req, crtc_id_, prop_crtc_mode_id_, mode_blob_id_);
        }

        int32_t out_fence = -1;
        if (prop_crtc_out_fence_) {
            drmModeAtomicAddProperty(req, crtc_id_, prop_crtc_out_fence_,
                                     reinterpret_cast<uint64_t>(&out_fence));
        }

        uint32_t src_w = std::min(buf.width, width_);
        uint32_t src_h = std::min(buf.height, height_);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_fb_id_, buf.fb_id);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_id_, crtc_id_);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_src_x_, 0);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_src_y_, 0);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_src_w_, static_cast<uint64_t>(src_w) << 16);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_src_h_, static_cast<uint64_t>(src_h) << 16);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_x_, 0);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_y_, 0);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_w_, width_);
        drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_h_, height_);
        if (in_fence >= 0 && prop_plane_in_fence_) {
            drmModeAtomicAddProperty(req, plane_id_, prop_plane_in_fence_, static_cast<uint64_t>(in_fence));
        }

        int ret = drmModeAtomicCommit(drm_fd_, req, flags, nullptr);
        if (ret != 0 && ((flags & DRM_MODE_ATOMIC_NONBLOCK) || in_fence >= 0)) {
            // Safe synchronous fallback if kernel rejected NONBLOCK (-EBUSY) or IN_FENCE_FD (-EINVAL)
            drmModeAtomicFree(req);
            if (in_fence >= 0) {
                struct pollfd pfd{in_fence, POLLIN, 0};
                poll(&pfd, 1, 200);
                close(in_fence);
                in_fence = -1;
            }
            flags &= ~static_cast<uint32_t>(DRM_MODE_ATOMIC_NONBLOCK);
            out_fence = -1;
            req = drmModeAtomicAlloc();
            if (req) {
                if (need_modeset_) {
                    drmModeAtomicAddProperty(req, conn_id_, prop_conn_crtc_id_, crtc_id_);
                    drmModeAtomicAddProperty(req, crtc_id_, prop_crtc_active_, 1);
                    drmModeAtomicAddProperty(req, crtc_id_, prop_crtc_mode_id_, mode_blob_id_);
                }
                if (prop_crtc_out_fence_) {
                    drmModeAtomicAddProperty(req, crtc_id_, prop_crtc_out_fence_,
                                             reinterpret_cast<uint64_t>(&out_fence));
                }
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_fb_id_, buf.fb_id);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_id_, crtc_id_);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_src_x_, 0);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_src_y_, 0);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_src_w_, static_cast<uint64_t>(src_w) << 16);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_src_h_, static_cast<uint64_t>(src_h) << 16);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_x_, 0);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_y_, 0);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_w_, width_);
                drmModeAtomicAddProperty(req, plane_id_, prop_plane_crtc_h_, height_);
                ret = drmModeAtomicCommit(drm_fd_, req, flags, nullptr);
            }
        }
        if (req) drmModeAtomicFree(req);
        if (in_fence >= 0) close(in_fence);

        if (ret != 0) {
            ALOGE("drmModeAtomicCommit(fb=%u flags=0x%x) failed: %s", buf.fb_id, flags, strerror(errno));
            if (out_fence >= 0) close(out_fence);
            return false;
        }

        if (need_modeset_) {
            need_modeset_ = false;
            // Wait 3 VBlanks (~50ms) after modeset so the BOE NT36525B panel exits sleep cleanly
            // and the first rendered frame is fully latched before turning on the backlight.
            for (int v = 0; v < 3; ++v) {
                drmVBlank vbl{};
                vbl.request.type = static_cast<drmVBlankSeqType>(
                    DRM_VBLANK_RELATIVE | (crtc_index_ == 1 ? DRM_VBLANK_SECONDARY : 0));
                vbl.request.sequence = 1;
                drmWaitVBlank(drm_fd_, &vbl);
            }
            float bl = (last_brightness_ > 0.0f) ? last_brightness_ : 0.85f;
            setBrightnessLocked(bl, /*allow_during_modeset=*/true);
            ALOGI("DRM atomic modeset succeeded! (%ux%u@60Hz fb=%u bl=%.2f)",
                  width_, height_, buf.fb_id, bl);
        }
        frame_count_++;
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

    int64_t waitVBlank() {
        if (drm_fd_ >= 0 && power_on_ && !need_modeset_) {
            drmVBlank vbl{};
            vbl.request.type = static_cast<drmVBlankSeqType>(
                DRM_VBLANK_RELATIVE | (crtc_index_ == 1 ? DRM_VBLANK_SECONDARY : 0));
            vbl.request.sequence = 1;
            if (drmWaitVBlank(drm_fd_, &vbl) == 0) {
                // Always return CLOCK_MONOTONIC aligned timestamp matching Android FrameTimeline!
                return now_monotonic_ns();
            }
        }
        struct timespec req{0, vsync_period_ns_};
        nanosleep(&req, nullptr);
        return now_monotonic_ns();
    }

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    int32_t vsyncPeriodNs() const { return vsync_period_ns_; }

  private:
    void freeSlotLocked(CachedBuffer& b) {
        if (b.fb_id && drm_fd_ >= 0) drmModeRmFB(drm_fd_, b.fb_id);
        if (b.gem_handle && drm_fd_ >= 0) {
            struct drm_gem_close gc{};
            gc.handle = b.gem_handle;
            ioctl(drm_fd_, DRM_IOCTL_GEM_CLOSE, &gc);
        }
        if (b.dmabuf_fd >= 0) close(b.dmabuf_fd);
        b = CachedBuffer{};
    }

    void clearSlots() {
        std::lock_guard<std::mutex> lk(mutex_);
        for (auto& kv : slots_) freeSlotLocked(kv.second);
        slots_.clear();
    }

    int drm_fd_ = -1;
    uint32_t conn_id_ = 0;
    uint32_t crtc_id_ = 0;
    uint32_t crtc_index_ = 0;
    uint32_t plane_id_ = 0;
    uint32_t mode_blob_id_ = 0;
    drmModeModeInfo mode_{};
    uint32_t width_ = 720;
    uint32_t height_ = 1600;
    int32_t vsync_period_ns_ = 16666667;

    uint32_t prop_conn_crtc_id_ = 0;
    uint32_t prop_crtc_active_ = 0;
    uint32_t prop_crtc_mode_id_ = 0;
    uint32_t prop_crtc_out_fence_ = 0;
    uint32_t prop_plane_fb_id_ = 0;
    uint32_t prop_plane_crtc_id_ = 0;
    uint32_t prop_plane_src_x_ = 0;
    uint32_t prop_plane_src_y_ = 0;
    uint32_t prop_plane_src_w_ = 0;
    uint32_t prop_plane_src_h_ = 0;
    uint32_t prop_plane_crtc_x_ = 0;
    uint32_t prop_plane_crtc_y_ = 0;
    uint32_t prop_plane_crtc_w_ = 0;
    uint32_t prop_plane_crtc_h_ = 0;
    uint32_t prop_plane_in_fence_ = 0;

    std::string backlight_path_;
    int max_brightness_ = 2047;
    float last_brightness_ = 0.85f;
    int last_hw_brightness_ = -1;
    bool power_on_ = true;
    bool need_modeset_ = true;
    int prev_out_fence_ = -1;
    uint64_t frame_count_ = 0;

    std::mutex mutex_;
    std::unordered_map<int32_t, CachedBuffer> slots_;
};

class Pchm30ComposerClient : public BnComposerClient {
  public:
    explicit Pchm30ComposerClient(std::shared_ptr<DrmDisplay> disp) : disp_(std::move(disp)) {}

    ~Pchm30ComposerClient() override {
        stop_vsync_ = true;
        if (vsync_thread_.joinable()) vsync_thread_.join();
    }

    ScopedAStatus createLayer(int64_t display, int32_t /*bufferSlotCount*/, int64_t* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        std::lock_guard<std::mutex> lk(state_mutex_);
        int64_t id = next_layer_id_++;
        layers_[id] = Composition::INVALID;
        *out = id;
        return ScopedAStatus::ok();
    }

    ScopedAStatus createVirtualDisplay(int32_t, int32_t, PixelFormat, int32_t, VirtualDisplay*) override {
        return make_hwc_error(EX_UNSUPPORTED, "virtual display unsupported");
    }

    ScopedAStatus destroyLayer(int64_t display, int64_t layer) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        std::lock_guard<std::mutex> lk(state_mutex_);
        layers_.erase(layer);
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
                for (const auto& lc : cmd.layers) {
                    if (lc.layerLifecycleBatchCommandType == LayerLifecycleBatchCommandType::CREATE) {
                        layers_[lc.layer] = Composition::INVALID;
                    } else if (lc.layerLifecycleBatchCommandType == LayerLifecycleBatchCommandType::DESTROY) {
                        layers_.erase(lc.layer);
                        continue;
                    }
                    if (lc.composition.has_value()) {
                        layers_[lc.layer] = lc.composition->composition;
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
                if (active_acquire_fence_ >= 0) {
                    close(active_acquire_fence_);
                    active_acquire_fence_ = -1;
                }
                if (ct.buffer.fence.get() >= 0) {
                    active_acquire_fence_ = fcntl(ct.buffer.fence.get(), F_DUPFD_CLOEXEC, 0);
                }
            }

            auto collect_changes = [&]() -> std::vector<ChangedCompositionLayer> {
                std::lock_guard<std::mutex> lk(state_mutex_);
                std::vector<ChangedCompositionLayer> changes;
                for (const auto& kv : layers_) {
                    if (kv.second != Composition::CLIENT) {
                        changes.push_back(ChangedCompositionLayer{kv.first, Composition::CLIENT});
                    }
                }
                return changes;
            };

            if (cmd.validateDisplay) {
                auto changes = collect_changes();
                if (!changes.empty()) {
                    ChangedCompositionTypes cct{kPrimaryDisplayId, std::move(changes)};
                    results->push_back(
                        CommandResultPayload::make<CommandResultPayload::changedCompositionTypes>(std::move(cct)));
                }
            }

            if (cmd.acceptDisplayChanges) {
                std::lock_guard<std::mutex> lk(state_mutex_);
                for (auto& kv : layers_) kv.second = Composition::CLIENT;
            }

            if (cmd.presentOrValidateDisplay) {
                auto changes = collect_changes();
                if (!changes.empty()) {
                    ChangedCompositionTypes cct{kPrimaryDisplayId, std::move(changes)};
                    results->push_back(
                        CommandResultPayload::make<CommandResultPayload::changedCompositionTypes>(std::move(cct)));
                    PresentOrValidate pov{kPrimaryDisplayId, PresentOrValidate::Result::Validated};
                    results->push_back(
                        CommandResultPayload::make<CommandResultPayload::presentOrValidateResult>(pov));
                } else {
                    int pfence = -1;
                    int afence = active_acquire_fence_;
                    active_acquire_fence_ = -1;
                    disp_->presentSlot(active_client_slot_, afence, &pfence);
                    PresentOrValidate pov{kPrimaryDisplayId, PresentOrValidate::Result::Presented};
                    results->push_back(
                        CommandResultPayload::make<CommandResultPayload::presentOrValidateResult>(pov));
                    PresentFence pf{};
                    pf.display = kPrimaryDisplayId;
                    pf.fence = ScopedFileDescriptor(pfence);
                    results->push_back(
                        CommandResultPayload::make<CommandResultPayload::presentFence>(std::move(pf)));
                }
            } else if (cmd.presentDisplay) {
                int pfence = -1;
                int afence = active_acquire_fence_;
                active_acquire_fence_ = -1;
                disp_->presentSlot(active_client_slot_, afence, &pfence);
                PresentFence pf{};
                pf.display = kPrimaryDisplayId;
                pf.fence = ScopedFileDescriptor(pfence);
                results->push_back(
                    CommandResultPayload::make<CommandResultPayload::presentFence>(std::move(pf)));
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
        *out = {ColorMode::NATIVE};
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

    ScopedAStatus getDisplayPhysicalOrientation(int64_t display,
                                                ::aidl::android::hardware::graphics::common::Transform* out) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        *out = ::aidl::android::hardware::graphics::common::Transform::NONE;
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
        *out = {RenderIntent::COLORIMETRIC};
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
    ScopedAStatus setPowerMode(int64_t display, PowerMode mode) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        bool on = (mode != PowerMode::OFF);
        disp_->setPower(on);
        return ScopedAStatus::ok();
    }
    ScopedAStatus setReadbackBuffer(int64_t, const NativeHandle&, const ScopedFileDescriptor&) override {
        return make_hwc_error(EX_UNSUPPORTED, "unsupported");
    }
    ScopedAStatus setVsyncEnabled(int64_t display, bool enabled) override {
        if (display != kPrimaryDisplayId) return make_hwc_error(EX_BAD_DISPLAY, "bad display");
        vsync_enabled_ = enabled;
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
    void vsyncLoop() {
        while (!stop_vsync_) {
            if (!vsync_enabled_) {
                usleep(10000);
                continue;
            }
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
    std::unordered_map<int64_t, Composition> layers_;
    int32_t active_client_slot_ = 0;
    int active_acquire_fence_ = -1;

    std::mutex cb_mutex_;
    std::shared_ptr<IComposerCallback> cb_;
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
        ALOGI("Created Pchm30ComposerClient");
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
    ALOGI("Starting PCHM30 Open-Source DRM Atomic KMS IComposer3 service...");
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
