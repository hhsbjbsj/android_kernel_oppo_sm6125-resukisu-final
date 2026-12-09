#include <android/hardware/graphics/mapper/IMapper.h>
#include <android/hardware/graphics/mapper/utils/IMapperMetadataTypes.h>
#include <android/log.h>

#include <aidl/android/hardware/graphics/common/BlendMode.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/ChromaSiting.h>
#include <aidl/android/hardware/graphics/common/Compression.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/ExtendableType.h>
#include <aidl/android/hardware/graphics/common/Interlaced.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <aidl/android/hardware/graphics/common/PlaneLayout.h>
#include <aidl/android/hardware/graphics/common/PlaneLayoutComponent.h>
#include <aidl/android/hardware/graphics/common/PlaneLayoutComponentType.h>
#include <aidl/android/hardware/graphics/common/Rect.h>
#include <aidl/android/hardware/graphics/common/StandardMetadataType.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "pchm30_handle.h"

#define LOG_TAG "mapper.pchm30"
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

using namespace ::android::hardware::graphics::mapper;
using ::aidl::android::hardware::graphics::common::BlendMode;
using ::aidl::android::hardware::graphics::common::BufferUsage;
using ::aidl::android::hardware::graphics::common::ChromaSiting;
using ::aidl::android::hardware::graphics::common::Compression;
using ::aidl::android::hardware::graphics::common::Dataspace;
using ::aidl::android::hardware::graphics::common::ExtendableType;
using ::aidl::android::hardware::graphics::common::Interlaced;
using ::aidl::android::hardware::graphics::common::PixelFormat;
using ::aidl::android::hardware::graphics::common::PlaneLayout;
using ::aidl::android::hardware::graphics::common::PlaneLayoutComponent;
using ::aidl::android::hardware::graphics::common::PlaneLayoutComponentType;
using ::aidl::android::hardware::graphics::common::Rect;
using ::aidl::android::hardware::graphics::common::StandardMetadataType;

static constexpr const char* kStandardMetadataName =
    "android.hardware.graphics.common.StandardMetadataType";
static constexpr const char* kCompressionName = "android.hardware.graphics.common.Compression";
static constexpr const char* kInterlacedName = "android.hardware.graphics.common.Interlaced";
static constexpr const char* kChromaSitingName = "android.hardware.graphics.common.ChromaSiting";
static constexpr const char* kPlaneCompName =
    "android.hardware.graphics.common.PlaneLayoutComponentType";

struct MappedEntry {
    void* addr = nullptr;
    size_t size = 0;
    int lock_count = 0;
    uint64_t cpu_usage = 0;
};

struct MutableMeta {
    Dataspace dataspace = Dataspace::UNKNOWN;
    BlendMode blend_mode = BlendMode::INVALID;
};

std::mutex g_mutex;
std::unordered_map<const native_handle_t*, MappedEntry> g_imported;
std::unordered_map<uint64_t, MutableMeta> g_meta;

static int wait_fence_and_close(int fence_fd) {
    if (fence_fd < 0) return 0;
    struct pollfd pfd{};
    pfd.fd = fence_fd;
    pfd.events = POLLIN;
    int ret;
    do {
        ret = poll(&pfd, 1, 3000);
    } while (ret < 0 && errno == EINTR);
    close(fence_fd);
    return (ret > 0) ? 0 : -1;
}

static void dma_buf_sync(int fd, uint64_t flags) {
    struct dma_buf_sync sync{};
    sync.flags = flags;
    int ret;
    do {
        ret = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (ret < 0 && (errno == EINTR || errno == EAGAIN));
}

static ExtendableType make_comp_type(PlaneLayoutComponentType t) {
    ExtendableType et;
    et.name = kPlaneCompName;
    et.value = static_cast<int64_t>(t);
    return et;
}

static std::vector<PlaneLayout> build_plane_layouts(const pchm30_handle_t* h) {
    std::vector<PlaneLayout> planes;
    auto add_comp = [](PlaneLayout& pl, PlaneLayoutComponentType t, int64_t off_bits, int64_t sz_bits) {
        PlaneLayoutComponent c;
        c.type = make_comp_type(t);
        c.offsetInBits = off_bits;
        c.sizeInBits = sz_bits;
        pl.components.push_back(std::move(c));
    };

    if (h->drm_fourcc == DRM_FORMAT_NV12 || h->drm_fourcc == DRM_FORMAT_NV21) {
        PlaneLayout y{};
        add_comp(y, PlaneLayoutComponentType::Y, 0, 8);
        y.offsetInBytes = h->plane_offset[0];
        y.sampleIncrementInBits = 8;
        y.strideInBytes = h->plane_stride[0];
        y.widthInSamples = h->width;
        y.heightInSamples = h->height;
        y.totalSizeInBytes = static_cast<int64_t>(h->plane_stride[0]) * pchm30_align_up(h->height, 16);
        y.horizontalSubsampling = 1;
        y.verticalSubsampling = 1;
        planes.push_back(std::move(y));

        PlaneLayout uv{};
        if (h->drm_fourcc == DRM_FORMAT_NV12) {
            add_comp(uv, PlaneLayoutComponentType::CB, 0, 8);
            add_comp(uv, PlaneLayoutComponentType::CR, 8, 8);
        } else {
            add_comp(uv, PlaneLayoutComponentType::CR, 0, 8);
            add_comp(uv, PlaneLayoutComponentType::CB, 8, 8);
        }
        uv.offsetInBytes = h->plane_offset[1];
        uv.sampleIncrementInBits = 16;
        uv.strideInBytes = h->plane_stride[1];
        uv.widthInSamples = h->width / 2;
        uv.heightInSamples = h->height / 2;
        uv.totalSizeInBytes = static_cast<int64_t>(h->plane_stride[1]) * (pchm30_align_up(h->height, 16) / 2);
        uv.horizontalSubsampling = 2;
        uv.verticalSubsampling = 2;
        planes.push_back(std::move(uv));
        return planes;
    }

    if (h->drm_fourcc == DRM_FORMAT_YVU420) {
        const PlaneLayoutComponentType types[3] = {
            PlaneLayoutComponentType::Y,
            PlaneLayoutComponentType::CR,
            PlaneLayoutComponentType::CB,
        };
        for (int i = 0; i < 3; ++i) {
            PlaneLayout p{};
            add_comp(p, types[i], 0, 8);
            p.offsetInBytes = h->plane_offset[i];
            p.sampleIncrementInBits = 8;
            p.strideInBytes = h->plane_stride[i];
            p.widthInSamples = (i == 0) ? h->width : h->width / 2;
            p.heightInSamples = (i == 0) ? h->height : h->height / 2;
            int64_t ah = pchm30_align_up(h->height, 16);
            p.totalSizeInBytes = static_cast<int64_t>(h->plane_stride[i]) * ((i == 0) ? ah : ah / 2);
            p.horizontalSubsampling = (i == 0) ? 1 : 2;
            p.verticalSubsampling = (i == 0) ? 1 : 2;
            planes.push_back(std::move(p));
        }
        return planes;
    }

    PlaneLayout p{};
    p.offsetInBytes = 0;
    p.sampleIncrementInBits = static_cast<int64_t>(h->bpp) * 8;
    p.strideInBytes = h->byte_stride;
    p.widthInSamples = h->width;
    p.heightInSamples = h->height;
    p.totalSizeInBytes = static_cast<int64_t>(pchm30_u64(h->alloc_size_lo, h->alloc_size_hi));
    p.horizontalSubsampling = 1;
    p.verticalSubsampling = 1;

    switch (h->drm_fourcc) {
        case DRM_FORMAT_ABGR8888:
            add_comp(p, PlaneLayoutComponentType::R, 0, 8);
            add_comp(p, PlaneLayoutComponentType::G, 8, 8);
            add_comp(p, PlaneLayoutComponentType::B, 16, 8);
            add_comp(p, PlaneLayoutComponentType::A, 24, 8);
            break;
        case DRM_FORMAT_XBGR8888:
            add_comp(p, PlaneLayoutComponentType::R, 0, 8);
            add_comp(p, PlaneLayoutComponentType::G, 8, 8);
            add_comp(p, PlaneLayoutComponentType::B, 16, 8);
            break;
        case DRM_FORMAT_ARGB8888:
            add_comp(p, PlaneLayoutComponentType::B, 0, 8);
            add_comp(p, PlaneLayoutComponentType::G, 8, 8);
            add_comp(p, PlaneLayoutComponentType::R, 16, 8);
            add_comp(p, PlaneLayoutComponentType::A, 24, 8);
            break;
        case DRM_FORMAT_RGB565:
            add_comp(p, PlaneLayoutComponentType::B, 0, 5);
            add_comp(p, PlaneLayoutComponentType::G, 5, 6);
            add_comp(p, PlaneLayoutComponentType::R, 11, 5);
            break;
        case DRM_FORMAT_BGR888:
            add_comp(p, PlaneLayoutComponentType::R, 0, 8);
            add_comp(p, PlaneLayoutComponentType::G, 8, 8);
            add_comp(p, PlaneLayoutComponentType::B, 16, 8);
            break;
        case DRM_FORMAT_ABGR2101010:
            add_comp(p, PlaneLayoutComponentType::R, 0, 10);
            add_comp(p, PlaneLayoutComponentType::G, 10, 10);
            add_comp(p, PlaneLayoutComponentType::B, 20, 10);
            add_comp(p, PlaneLayoutComponentType::A, 30, 2);
            break;
        case DRM_FORMAT_ABGR16161616F:
            add_comp(p, PlaneLayoutComponentType::R, 0, 16);
            add_comp(p, PlaneLayoutComponentType::G, 16, 16);
            add_comp(p, PlaneLayoutComponentType::B, 32, 16);
            add_comp(p, PlaneLayoutComponentType::A, 48, 16);
            break;
        default:
            add_comp(p, PlaneLayoutComponentType::RAW, 0, 8);
            break;
    }
    planes.push_back(std::move(p));
    return planes;
}

AIMapper_Error pchm30_importBuffer(const native_handle_t* handle, buffer_handle_t* outBufferHandle) {
    if (!outBufferHandle || !pchm30_validate_handle(handle)) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    const auto* src = reinterpret_cast<const pchm30_handle_t*>(handle);
    int dup_fd = fcntl(src->dma_buf_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        ALOGE("importBuffer: dup(fd=%d) failed: %s", src->dma_buf_fd, strerror(errno));
        return AIMAPPER_ERROR_NO_RESOURCES;
    }
    auto* dst = static_cast<pchm30_handle_t*>(malloc(sizeof(pchm30_handle_t)));
    if (!dst) {
        close(dup_fd);
        return AIMAPPER_ERROR_NO_RESOURCES;
    }
    memcpy(dst, src, sizeof(pchm30_handle_t));
    dst->base.version = sizeof(native_handle_t);
    dst->base.numFds = PCHM30_NUM_FDS;
    dst->base.numInts = PCHM30_NUM_INTS;
    dst->dma_buf_fd = dup_fd;

    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_imported[&dst->base] = MappedEntry{};
    }
    *outBufferHandle = &dst->base;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_freeBuffer(buffer_handle_t buffer) {
    if (!pchm30_validate_handle(buffer)) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    auto* h = const_cast<pchm30_handle_t*>(reinterpret_cast<const pchm30_handle_t*>(buffer));
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_imported.find(buffer);
        if (it != g_imported.end()) {
            if (it->second.addr && it->second.addr != MAP_FAILED) {
                munmap(it->second.addr, it->second.size);
            }
            g_imported.erase(it);
        }
    }
    if (h->dma_buf_fd >= 0) {
        close(h->dma_buf_fd);
        h->dma_buf_fd = -1;
    }
    free(h);
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_getTransportSize(buffer_handle_t buffer, uint32_t* outNumFds, uint32_t* outNumInts) {
    if (!pchm30_validate_handle(buffer) || !outNumFds || !outNumInts) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    *outNumFds = PCHM30_NUM_FDS;
    *outNumInts = PCHM30_NUM_INTS;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_lock(buffer_handle_t buffer, uint64_t cpuUsage, ARect /*accessRegion*/,
                           int acquireFence, void** outData) {
    wait_fence_and_close(acquireFence);
    if (!outData || !pchm30_validate_handle(buffer)) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    const auto* h = reinterpret_cast<const pchm30_handle_t*>(buffer);
    size_t sz = static_cast<size_t>(pchm30_u64(h->alloc_size_lo, h->alloc_size_hi));
    if (sz == 0) return AIMAPPER_ERROR_BAD_BUFFER;

    std::lock_guard<std::mutex> lk(g_mutex);
    auto& entry = g_imported[buffer];
    if (!entry.addr) {
        void* p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, h->dma_buf_fd, 0);
        if (p == MAP_FAILED) {
            ALOGE("lock: mmap(fd=%d, sz=%zu) failed: %s", h->dma_buf_fd, sz, strerror(errno));
            return AIMAPPER_ERROR_NO_RESOURCES;
        }
        entry.addr = p;
        entry.size = sz;
    }
    entry.lock_count++;
    entry.cpu_usage |= cpuUsage;
    dma_buf_sync(h->dma_buf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);
    *outData = entry.addr;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_unlock(buffer_handle_t buffer, int* releaseFence) {
    if (releaseFence) *releaseFence = -1;
    if (!pchm30_validate_handle(buffer)) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    const auto* h = reinterpret_cast<const pchm30_handle_t*>(buffer);
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_imported.find(buffer);
    if (it != g_imported.end() && it->second.lock_count > 0) {
        dma_buf_sync(h->dma_buf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
        it->second.lock_count--;
    }
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_flushLockedBuffer(buffer_handle_t buffer) {
    if (!pchm30_validate_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    const auto* h = reinterpret_cast<const pchm30_handle_t*>(buffer);
    dma_buf_sync(h->dma_buf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_rereadLockedBuffer(buffer_handle_t buffer) {
    if (!pchm30_validate_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    const auto* h = reinterpret_cast<const pchm30_handle_t*>(buffer);
    dma_buf_sync(h->dma_buf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    return AIMAPPER_ERROR_NONE;
}

int32_t pchm30_getStandardMetadata(buffer_handle_t buffer, int64_t standardMetadataType,
                                   void* destBuffer, size_t destBufferSize) {
    if (!pchm30_validate_handle(buffer)) {
        return -AIMAPPER_ERROR_BAD_BUFFER;
    }
    const auto* h = reinterpret_cast<const pchm30_handle_t*>(buffer);
    const uint64_t buf_id = pchm30_u64(h->buffer_id_lo, h->buffer_id_hi);

    Dataspace ds = static_cast<Dataspace>(h->dataspace);
    BlendMode bm = static_cast<BlendMode>(h->blend_mode);
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_meta.find(buf_id);
        if (it != g_meta.end()) {
            ds = it->second.dataspace;
            bm = it->second.blend_mode;
        }
    }

    switch (static_cast<StandardMetadataType>(standardMetadataType)) {
        case StandardMetadataType::BUFFER_ID:
            return StandardMetadata<StandardMetadataType::BUFFER_ID>::value::encode(
                buf_id, destBuffer, destBufferSize);
        case StandardMetadataType::NAME: {
            size_t len = strnlen(h->name, sizeof(h->name));
            return StandardMetadata<StandardMetadataType::NAME>::value::encode(
                std::string(h->name, len), destBuffer, destBufferSize);
        }
        case StandardMetadataType::WIDTH:
            return StandardMetadata<StandardMetadataType::WIDTH>::value::encode(
                static_cast<uint64_t>(h->width), destBuffer, destBufferSize);
        case StandardMetadataType::HEIGHT:
            return StandardMetadata<StandardMetadataType::HEIGHT>::value::encode(
                static_cast<uint64_t>(h->height), destBuffer, destBufferSize);
        case StandardMetadataType::LAYER_COUNT:
            return StandardMetadata<StandardMetadataType::LAYER_COUNT>::value::encode(
                static_cast<uint64_t>(h->layer_count), destBuffer, destBufferSize);
        case StandardMetadataType::PIXEL_FORMAT_REQUESTED:
            return StandardMetadata<StandardMetadataType::PIXEL_FORMAT_REQUESTED>::value::encode(
                static_cast<PixelFormat>(h->hal_format), destBuffer, destBufferSize);
        case StandardMetadataType::PIXEL_FORMAT_FOURCC:
            return StandardMetadata<StandardMetadataType::PIXEL_FORMAT_FOURCC>::value::encode(
                h->drm_fourcc, destBuffer, destBufferSize);
        case StandardMetadataType::PIXEL_FORMAT_MODIFIER:
            return StandardMetadata<StandardMetadataType::PIXEL_FORMAT_MODIFIER>::value::encode(
                static_cast<uint64_t>(DRM_FORMAT_MOD_LINEAR), destBuffer, destBufferSize);
        case StandardMetadataType::USAGE:
            return StandardMetadata<StandardMetadataType::USAGE>::value::encode(
                static_cast<BufferUsage>(pchm30_u64(h->usage_lo, h->usage_hi)), destBuffer, destBufferSize);
        case StandardMetadataType::ALLOCATION_SIZE:
            return StandardMetadata<StandardMetadataType::ALLOCATION_SIZE>::value::encode(
                pchm30_u64(h->alloc_size_lo, h->alloc_size_hi), destBuffer, destBufferSize);
        case StandardMetadataType::PROTECTED_CONTENT:
            return StandardMetadata<StandardMetadataType::PROTECTED_CONTENT>::value::encode(
                0ULL, destBuffer, destBufferSize);
        case StandardMetadataType::COMPRESSION: {
            ExtendableType et{kCompressionName, static_cast<int64_t>(Compression::NONE)};
            return StandardMetadata<StandardMetadataType::COMPRESSION>::value::encode(
                et, destBuffer, destBufferSize);
        }
        case StandardMetadataType::INTERLACED: {
            ExtendableType et{kInterlacedName, static_cast<int64_t>(Interlaced::NONE)};
            return StandardMetadata<StandardMetadataType::INTERLACED>::value::encode(
                et, destBuffer, destBufferSize);
        }
        case StandardMetadataType::CHROMA_SITING: {
            ExtendableType et{kChromaSitingName, static_cast<int64_t>(ChromaSiting::NONE)};
            return StandardMetadata<StandardMetadataType::CHROMA_SITING>::value::encode(
                et, destBuffer, destBufferSize);
        }
        case StandardMetadataType::PLANE_LAYOUTS:
            return StandardMetadata<StandardMetadataType::PLANE_LAYOUTS>::value::encode(
                build_plane_layouts(h), destBuffer, destBufferSize);
        case StandardMetadataType::CROP: {
            std::vector<Rect> crops;
            Rect r{0, 0, static_cast<int32_t>(h->width), static_cast<int32_t>(h->height)};
            for (uint32_t i = 0; i < h->num_planes; ++i) crops.push_back(r);
            return StandardMetadata<StandardMetadataType::CROP>::value::encode(
                crops, destBuffer, destBufferSize);
        }
        case StandardMetadataType::DATASPACE:
            return StandardMetadata<StandardMetadataType::DATASPACE>::value::encode(
                ds, destBuffer, destBufferSize);
        case StandardMetadataType::BLEND_MODE:
            return StandardMetadata<StandardMetadataType::BLEND_MODE>::value::encode(
                bm, destBuffer, destBufferSize);
        case StandardMetadataType::STRIDE:
            return StandardMetadata<StandardMetadataType::STRIDE>::value::encode(
                h->pixel_stride, destBuffer, destBufferSize);
        case StandardMetadataType::SMPTE2086:
            return StandardMetadata<StandardMetadataType::SMPTE2086>::value::encode(
                std::nullopt, destBuffer, destBufferSize);
        case StandardMetadataType::CTA861_3:
            return StandardMetadata<StandardMetadataType::CTA861_3>::value::encode(
                std::nullopt, destBuffer, destBufferSize);
        case StandardMetadataType::SMPTE2094_40:
            return StandardMetadata<StandardMetadataType::SMPTE2094_40>::value::encode(
                std::nullopt, destBuffer, destBufferSize);
        case StandardMetadataType::SMPTE2094_10:
            return StandardMetadata<StandardMetadataType::SMPTE2094_10>::value::encode(
                std::nullopt, destBuffer, destBufferSize);
        default:
            return -AIMAPPER_ERROR_UNSUPPORTED;
    }
}

int32_t pchm30_getMetadata(buffer_handle_t buffer, AIMapper_MetadataType metadataType,
                           void* destBuffer, size_t destBufferSize) {
    if (!metadataType.name) return -AIMAPPER_ERROR_UNSUPPORTED;
    if (strcmp(metadataType.name, kStandardMetadataName) == 0) {
        return pchm30_getStandardMetadata(buffer, metadataType.value, destBuffer, destBufferSize);
    }
    return -AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error pchm30_setStandardMetadata(buffer_handle_t buffer, int64_t standardMetadataType,
                                          const void* metadata, size_t metadataSize) {
    if (!pchm30_validate_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    const auto* h = reinterpret_cast<const pchm30_handle_t*>(buffer);
    const uint64_t buf_id = pchm30_u64(h->buffer_id_lo, h->buffer_id_hi);

    switch (static_cast<StandardMetadataType>(standardMetadataType)) {
        case StandardMetadataType::DATASPACE: {
            auto val = StandardMetadata<StandardMetadataType::DATASPACE>::value::decode(metadata, metadataSize);
            if (!val) return AIMAPPER_ERROR_BAD_VALUE;
            std::lock_guard<std::mutex> lk(g_mutex);
            g_meta[buf_id].dataspace = *val;
            return AIMAPPER_ERROR_NONE;
        }
        case StandardMetadataType::BLEND_MODE: {
            auto val = StandardMetadata<StandardMetadataType::BLEND_MODE>::value::decode(metadata, metadataSize);
            if (!val) return AIMAPPER_ERROR_BAD_VALUE;
            std::lock_guard<std::mutex> lk(g_mutex);
            g_meta[buf_id].blend_mode = *val;
            return AIMAPPER_ERROR_NONE;
        }
        case StandardMetadataType::SMPTE2086:
        case StandardMetadataType::CTA861_3:
        case StandardMetadataType::SMPTE2094_40:
        case StandardMetadataType::SMPTE2094_10:
            return AIMAPPER_ERROR_NONE;
        case StandardMetadataType::BUFFER_ID:
        case StandardMetadataType::NAME:
        case StandardMetadataType::WIDTH:
        case StandardMetadataType::HEIGHT:
        case StandardMetadataType::LAYER_COUNT:
        case StandardMetadataType::PIXEL_FORMAT_REQUESTED:
        case StandardMetadataType::USAGE:
            return AIMAPPER_ERROR_BAD_VALUE;
        default:
            return AIMAPPER_ERROR_UNSUPPORTED;
    }
}

AIMapper_Error pchm30_setMetadata(buffer_handle_t buffer, AIMapper_MetadataType metadataType,
                                  const void* metadata, size_t metadataSize) {
    if (!metadataType.name) return AIMAPPER_ERROR_UNSUPPORTED;
    if (strcmp(metadataType.name, kStandardMetadataName) == 0) {
        return pchm30_setStandardMetadata(buffer, metadataType.value, metadata, metadataSize);
    }
    return AIMAPPER_ERROR_UNSUPPORTED;
}

static const AIMapper_MetadataTypeDescription kSupportedMetadata[] = {
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::BUFFER_ID)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::NAME)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::WIDTH)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::HEIGHT)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::LAYER_COUNT)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::PIXEL_FORMAT_REQUESTED)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::PIXEL_FORMAT_FOURCC)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::PIXEL_FORMAT_MODIFIER)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::USAGE)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::ALLOCATION_SIZE)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::PROTECTED_CONTENT)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::COMPRESSION)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::INTERLACED)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::CHROMA_SITING)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::PLANE_LAYOUTS)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::CROP)}, nullptr, true, false, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::DATASPACE)}, nullptr, true, true, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::BLEND_MODE)}, nullptr, true, true, {}},
    {{kStandardMetadataName, static_cast<int64_t>(StandardMetadataType::STRIDE)}, nullptr, true, false, {}},
};

AIMapper_Error pchm30_listSupportedMetadataTypes(
    const AIMapper_MetadataTypeDescription** outDescriptionList, size_t* outNumberOfDescriptions) {
    if (!outDescriptionList || !outNumberOfDescriptions) return AIMAPPER_ERROR_BAD_VALUE;
    *outDescriptionList = kSupportedMetadata;
    *outNumberOfDescriptions = sizeof(kSupportedMetadata) / sizeof(kSupportedMetadata[0]);
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_dumpBuffer(buffer_handle_t buffer, AIMapper_DumpBufferCallback /*cb*/, void* /*ctx*/) {
    if (!pchm30_validate_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_dumpAllBuffers(AIMapper_BeginDumpBufferCallback /*beginCb*/,
                                     AIMapper_DumpBufferCallback /*dumpCb*/, void* /*ctx*/) {
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error pchm30_getReservedRegion(buffer_handle_t buffer, void** outReservedRegion,
                                        uint64_t* outReservedSize) {
    if (!pchm30_validate_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    if (outReservedRegion) *outReservedRegion = nullptr;
    if (outReservedSize) *outReservedSize = 0;
    return AIMAPPER_ERROR_UNSUPPORTED;
}

static AIMapper g_mapper = {
    .version = AIMAPPER_VERSION_5,
    .v5 = {
        .importBuffer = pchm30_importBuffer,
        .freeBuffer = pchm30_freeBuffer,
        .getTransportSize = pchm30_getTransportSize,
        .lock = pchm30_lock,
        .unlock = pchm30_unlock,
        .flushLockedBuffer = pchm30_flushLockedBuffer,
        .rereadLockedBuffer = pchm30_rereadLockedBuffer,
        .getMetadata = pchm30_getMetadata,
        .getStandardMetadata = pchm30_getStandardMetadata,
        .setMetadata = pchm30_setMetadata,
        .setStandardMetadata = pchm30_setStandardMetadata,
        .listSupportedMetadataTypes = pchm30_listSupportedMetadataTypes,
        .dumpBuffer = pchm30_dumpBuffer,
        .dumpAllBuffers = pchm30_dumpAllBuffers,
        .getReservedRegion = pchm30_getReservedRegion,
    },
};

}  // namespace

extern "C" uint32_t ANDROID_HAL_MAPPER_VERSION = AIMAPPER_VERSION_5;

extern "C" AIMapper_Error AIMapper_loadIMapper(AIMapper** outImplementation) {
    if (!outImplementation) return AIMAPPER_ERROR_BAD_VALUE;
    *outImplementation = &g_mapper;
    return AIMAPPER_ERROR_NONE;
}
