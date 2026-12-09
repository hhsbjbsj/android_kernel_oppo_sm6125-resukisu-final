#include <aidl/android/hardware/common/NativeHandle.h>
#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/AllocationResult.h>
#include <aidl/android/hardware/graphics/allocator/BnAllocator.h>
#include <aidl/android/hardware/graphics/allocator/BufferDescriptorInfo.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>

#include <drm/drm.h>
#include <drm/msm_drm.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "pchm30_handle.h"

#define LOG_TAG "pchm30_drm_allocator"
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

using ::aidl::android::hardware::common::NativeHandle;
using ::aidl::android::hardware::graphics::allocator::AllocationError;
using ::aidl::android::hardware::graphics::allocator::AllocationResult;
using ::aidl::android::hardware::graphics::allocator::BnAllocator;
using ::aidl::android::hardware::graphics::allocator::BufferDescriptorInfo;
using ::ndk::ScopedAStatus;
using ::ndk::ScopedFileDescriptor;

static ScopedAStatus make_alloc_error(AllocationError err, const char* msg) {
    return ScopedAStatus::fromServiceSpecificErrorWithMessage(static_cast<int32_t>(err), msg);
}

class Pchm30Allocator : public BnAllocator {
  public:
    Pchm30Allocator() {
        render_fd_ = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        if (render_fd_ < 0) {
            ALOGE("Failed to open /dev/dri/renderD128: %s", strerror(errno));
        } else {
            ALOGI("Opened /dev/dri/renderD128 (fd=%d)", render_fd_);
        }
        card_fd_ = open("/dev/dri/card1", O_RDWR | O_CLOEXEC);
        if (card_fd_ < 0) {
            card_fd_ = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        }
        if (card_fd_ >= 0) {
            /* NEVER hold DRM Master on card1 (must belong exclusively to pchm30_drm_hwc3)! */
            ioctl(card_fd_, DRM_IOCTL_DROP_MASTER, 0);
            ALOGI("Opened DRM card fallback (fd=%d, dropped master)", card_fd_);
        }
    }

    ~Pchm30Allocator() override {
        if (render_fd_ >= 0) close(render_fd_);
        if (card_fd_ >= 0) close(card_fd_);
    }

    ScopedAStatus allocate(const std::vector<uint8_t>& /*descriptor*/, int32_t /*count*/,
                           AllocationResult* /*out*/) override {
        return make_alloc_error(AllocationError::UNSUPPORTED,
                                "Legacy Gralloc4 allocate() deprecated; use allocate2()");
    }

    ScopedAStatus allocate2(const BufferDescriptorInfo& desc, int32_t count,
                            AllocationResult* out) override {
        if (!out || count <= 0 || count > 64) {
            return make_alloc_error(AllocationError::BAD_DESCRIPTOR, "invalid count or out");
        }
        if (desc.width <= 0 || desc.height <= 0 || desc.layerCount <= 0) {
            return make_alloc_error(AllocationError::BAD_DESCRIPTOR, "invalid dimensions");
        }

        pchm30_layout_t layout{};
        if (!pchm30_compute_layout(static_cast<uint32_t>(desc.width),
                                   static_cast<uint32_t>(desc.height),
                                   static_cast<uint32_t>(desc.layerCount),
                                   static_cast<int32_t>(desc.format),
                                   static_cast<uint64_t>(desc.usage), &layout)) {
            ALOGE("Unsupported format=%d %dx%d layers=%d usage=0x%llx",
                  static_cast<int>(desc.format), desc.width, desc.height, desc.layerCount,
                  static_cast<unsigned long long>(desc.usage));
            return make_alloc_error(AllocationError::UNSUPPORTED, "unsupported format/layout");
        }

        out->stride = static_cast<int32_t>(layout.pixel_stride);
        out->buffers.clear();
        out->buffers.reserve(static_cast<size_t>(count));

        for (int32_t i = 0; i < count; ++i) {
            int dmabuf_fd = alloc_dmabuf(layout.alloc_size, static_cast<uint32_t>(desc.width),
                                         static_cast<uint32_t>(desc.height), layout.bpp);
            if (dmabuf_fd < 0) {
                ALOGE("alloc_dmabuf(size=%llu) failed",
                      static_cast<unsigned long long>(layout.alloc_size));
                out->buffers.clear();
                return make_alloc_error(AllocationError::NO_RESOURCES, "dma_buf allocation failed");
            }

            pchm30_handle_t h{};
            h.base.version = sizeof(native_handle_t);
            h.base.numFds = PCHM30_NUM_FDS;
            h.base.numInts = PCHM30_NUM_INTS;
            h.dma_buf_fd = dmabuf_fd;
            h.magic_gmsm = PCHM30_GMSM_MAGIC;
            h.msm_flags = 0;  // Linear (non-UBWC) -> Mesa Turnip DRM_FORMAT_MOD_LINEAR
            h.pchm30_magic = PCHM30_HANDLE_MAGIC;
            h.version = PCHM30_HANDLE_VERSION;
            h.width = static_cast<uint32_t>(desc.width);
            h.height = static_cast<uint32_t>(desc.height);
            h.pixel_stride = layout.pixel_stride;
            h.byte_stride = layout.byte_stride;
            h.hal_format = static_cast<int32_t>(desc.format);
            h.drm_fourcc = layout.drm_fourcc;
            h.layer_count = static_cast<uint32_t>(desc.layerCount);
            h.bpp = layout.bpp;
            uint64_t usage = static_cast<uint64_t>(desc.usage);
            h.usage_lo = static_cast<uint32_t>(usage & 0xFFFFFFFFULL);
            h.usage_hi = static_cast<uint32_t>(usage >> 32);
            h.alloc_size_lo = static_cast<uint32_t>(layout.alloc_size & 0xFFFFFFFFULL);
            h.alloc_size_hi = static_cast<uint32_t>(layout.alloc_size >> 32);
            uint64_t bid = next_buffer_id_.fetch_add(1, std::memory_order_relaxed);
            h.buffer_id_lo = static_cast<uint32_t>(bid & 0xFFFFFFFFULL);
            h.buffer_id_hi = static_cast<uint32_t>(bid >> 32);
            h.num_planes = layout.num_planes;
            for (int p = 0; p < 3; ++p) {
                h.plane_offset[p] = layout.plane_offset[p];
                h.plane_stride[p] = layout.plane_stride[p];
            }
            h.dataspace = 0;
            h.blend_mode = 0;
            size_t nlen = std::min(desc.name.size(), sizeof(h.name) - 1);
            memcpy(h.name, desc.name.data(), nlen);
            h.name[nlen] = '\0';

            NativeHandle nh;
            nh.fds.emplace_back(dmabuf_fd);
            nh.ints.resize(PCHM30_NUM_INTS);
            memcpy(nh.ints.data(), &h.magic_gmsm, PCHM30_NUM_INTS * sizeof(int32_t));
            out->buffers.push_back(std::move(nh));
        }

        return ScopedAStatus::ok();
    }

    ScopedAStatus isSupported(const BufferDescriptorInfo& desc, bool* out) override {
        if (!out) return make_alloc_error(AllocationError::BAD_DESCRIPTOR, "null out");
        if (desc.width <= 0 || desc.height <= 0 || desc.layerCount <= 0) {
            *out = false;
            return ScopedAStatus::ok();
        }
        // Reject protected buffers (no TrustZone/QSEECOM secure heap on mainline 6.12)
        const uint64_t kProtected = (1ULL << 14);
        if (static_cast<uint64_t>(desc.usage) & kProtected) {
            *out = false;
            return ScopedAStatus::ok();
        }
        pchm30_layout_t layout{};
        *out = pchm30_compute_layout(static_cast<uint32_t>(desc.width),
                                     static_cast<uint32_t>(desc.height),
                                     static_cast<uint32_t>(desc.layerCount),
                                     static_cast<int32_t>(desc.format),
                                     static_cast<uint64_t>(desc.usage), &layout);
        return ScopedAStatus::ok();
    }

    ScopedAStatus getIMapperLibrarySuffix(std::string* out) override {
        if (!out) return make_alloc_error(AllocationError::BAD_DESCRIPTOR, "null out");
        *out = "pchm30";
        return ScopedAStatus::ok();
    }

  private:
    int alloc_dmabuf(uint64_t size, uint32_t width, uint32_t height, uint32_t bpp) {
        std::lock_guard<std::mutex> lk(drm_mutex_);

        // Primary path: mainline DRM/MSM GEM allocation via /dev/dri/renderD128
        if (render_fd_ >= 0) {
            struct drm_msm_gem_new gem{};
            gem.size = size;
            gem.flags = MSM_BO_WC;
            if (ioctl(render_fd_, DRM_IOCTL_MSM_GEM_NEW, &gem) == 0) {
                struct drm_prime_handle prime{};
                prime.handle = gem.handle;
                prime.flags = DRM_CLOEXEC | DRM_RDWR;
                prime.fd = -1;
                int pret = ioctl(render_fd_, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);

                struct drm_gem_close gclose{};
                gclose.handle = gem.handle;
                ioctl(render_fd_, DRM_IOCTL_GEM_CLOSE, &gclose);

                if (pret == 0 && prime.fd >= 0) {
                    return prime.fd;
                }
                ALOGE("PRIME_HANDLE_TO_FD(msm) failed: %s", strerror(errno));
            } else {
                ALOGE("DRM_IOCTL_MSM_GEM_NEW(size=%llu) failed: %s",
                      static_cast<unsigned long long>(size), strerror(errno));
            }
        }

        // Fallback path: DRM dumb buffer on /dev/dri/card1
        if (card_fd_ >= 0) {
            struct drm_mode_create_dumb dumb{};
            dumb.width = std::max(width, 64U);
            dumb.height = std::max(height, 1U);
            dumb.bpp = std::max(bpp * 8U, 8U);
            if (static_cast<uint64_t>(dumb.width) * dumb.height * (dumb.bpp / 8U) < size) {
                dumb.width = 4096;
                dumb.height = static_cast<uint32_t>((size + 4095ULL) / 4096ULL);
                dumb.bpp = 8;
            }
            if (ioctl(card_fd_, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0) {
                struct drm_prime_handle prime{};
                prime.handle = dumb.handle;
                prime.flags = DRM_CLOEXEC | DRM_RDWR;
                prime.fd = -1;
                int pret = ioctl(card_fd_, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);

                struct drm_mode_destroy_dumb dclose{};
                dclose.handle = dumb.handle;
                ioctl(card_fd_, DRM_IOCTL_MODE_DESTROY_DUMB, &dclose);

                if (pret == 0 && prime.fd >= 0) {
                    return prime.fd;
                }
            }
        }

        return -1;
    }

    int render_fd_ = -1;
    int card_fd_ = -1;
    std::mutex drm_mutex_;
    std::atomic<uint64_t> next_buffer_id_{1};
};

}  // namespace

int main() {
    ALOGI("Starting PCHM30 Open-Source DRM/MSM IAllocator V2 service...");
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    auto service = ndk::SharedRefBase::make<Pchm30Allocator>();
    const std::string instance = std::string(BnAllocator::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", instance.c_str(), status);
        fprintf(stderr, "[pchm30_drm_allocator] addService(%s) failed: %d\n", instance.c_str(), status);
        return 1;
    }

    ALOGI("Registered %s successfully! Joining binder threadpool.", instance.c_str());
    fprintf(stderr, "[pchm30_drm_allocator] Registered %s successfully!\n", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
