#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <cutils/native_handle.h>

#ifndef DRM_FORMAT_ABGR8888
#define fourcc_code(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define DRM_FORMAT_R8              fourcc_code('R', '8', ' ', ' ')
#define DRM_FORMAT_RGB565          fourcc_code('R', 'G', '1', '6')
#define DRM_FORMAT_BGR888          fourcc_code('B', 'G', '2', '4')
#define DRM_FORMAT_RGB888          fourcc_code('R', 'G', '2', '4')
#define DRM_FORMAT_XRGB8888        fourcc_code('X', 'R', '2', '4')
#define DRM_FORMAT_XBGR8888        fourcc_code('X', 'B', '2', '4')
#define DRM_FORMAT_ARGB8888        fourcc_code('A', 'R', '2', '4')
#define DRM_FORMAT_ABGR8888        fourcc_code('A', 'B', '2', '4')
#define DRM_FORMAT_ABGR2101010     fourcc_code('A', 'B', '3', '0')
#define DRM_FORMAT_ABGR16161616F   fourcc_code('A', 'B', '4', 'H')
#define DRM_FORMAT_NV12            fourcc_code('N', 'V', '1', '2')
#define DRM_FORMAT_NV21            fourcc_code('N', 'V', '2', '1')
#define DRM_FORMAT_YVU420          fourcc_code('Y', 'V', '1', '2')
#endif

#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif

static constexpr uint32_t PCHM30_GMSM_MAGIC =
    (uint32_t('g') << 24) | (uint32_t('m') << 16) | (uint32_t('s') << 8) | uint32_t('m');
static constexpr uint32_t PCHM30_HANDLE_MAGIC = 0x50434833U;  // 'PCH3'
static constexpr uint32_t PCHM30_HANDLE_VERSION = 1U;

struct pchm30_handle_t {
    native_handle_t base;   // version = sizeof(native_handle_t), numFds = 1, numInts = PCHM30_NUM_INTS
    int32_t dma_buf_fd;     // data[0]: MSM GEM / DRM dumb dma_buf fd

    // --- ints start here (data[1..]) ---
    uint32_t magic_gmsm;    // 'gmsm' -> Mesa Turnip u_gralloc_fallback sees msm_flags==0 -> DRM_FORMAT_MOD_LINEAR!
    uint32_t msm_flags;     // 0 (linear, non-UBWC)
    uint32_t pchm30_magic;  // 'PCH3'
    uint32_t version;       // 1
    uint32_t width;
    uint32_t height;
    uint32_t pixel_stride;  // plane 0 stride in pixels (64-pixel aligned)
    uint32_t byte_stride;   // plane 0 stride in bytes
    int32_t  hal_format;    // Android PixelFormat
    uint32_t drm_fourcc;    // DRM_FORMAT_*
    uint32_t layer_count;
    uint32_t bpp;           // bytes per pixel (plane 0)
    uint32_t usage_lo;
    uint32_t usage_hi;
    uint32_t alloc_size_lo;
    uint32_t alloc_size_hi;
    uint32_t buffer_id_lo;
    uint32_t buffer_id_hi;
    uint32_t num_planes;
    uint32_t plane_offset[3];
    uint32_t plane_stride[3];
    int32_t  dataspace;
    int32_t  blend_mode;
    char     name[32];      // 8 ints (32 bytes)
};

static constexpr int PCHM30_NUM_FDS = 1;
static constexpr int PCHM30_NUM_INTS =
    static_cast<int>((sizeof(pchm30_handle_t) - sizeof(native_handle_t) - PCHM30_NUM_FDS * sizeof(int32_t)) /
                     sizeof(int32_t));

static_assert(sizeof(pchm30_handle_t) ==
                  sizeof(native_handle_t) + (PCHM30_NUM_FDS + PCHM30_NUM_INTS) * sizeof(int32_t),
              "pchm30_handle_t must be 4-byte aligned native_handle_t payload");

static inline bool pchm30_validate_handle(const native_handle_t* h) {
    if (!h) return false;
    if (h->numFds != PCHM30_NUM_FDS || h->numInts < PCHM30_NUM_INTS) return false;
    const auto* ph = reinterpret_cast<const pchm30_handle_t*>(h);
    return ph->pchm30_magic == PCHM30_HANDLE_MAGIC && ph->version == PCHM30_HANDLE_VERSION && ph->dma_buf_fd >= 0;
}

static inline uint64_t pchm30_u64(uint32_t lo, uint32_t hi) {
    return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}

static inline uint32_t pchm30_align_up(uint32_t v, uint32_t a) {
    return (v + a - 1U) & ~(a - 1U);
}

static inline uint64_t pchm30_align_up64(uint64_t v, uint64_t a) {
    return (v + a - 1ULL) & ~(a - 1ULL);
}

struct pchm30_layout_t {
    int32_t  hal_format;
    int32_t  resolved_format;
    uint32_t drm_fourcc;
    uint32_t bpp;
    uint32_t pixel_stride;
    uint32_t byte_stride;
    uint32_t num_planes;
    uint32_t plane_offset[3];
    uint32_t plane_stride[3];
    uint64_t alloc_size;
};

// Android PixelFormat values (hardware/interfaces/graphics/common/aidl/.../PixelFormat.aidl)
enum : int32_t {
    PCHM30_FMT_RGBA_8888 = 1,
    PCHM30_FMT_RGBX_8888 = 2,
    PCHM30_FMT_RGB_888 = 3,
    PCHM30_FMT_RGB_565 = 4,
    PCHM30_FMT_BGRA_8888 = 5,
    PCHM30_FMT_YCBCR_422_SP = 16,
    PCHM30_FMT_YCRCB_420_SP = 17,
    PCHM30_FMT_YCBCR_422_I = 20,
    PCHM30_FMT_RGBA_FP16 = 22,
    PCHM30_FMT_RAW16 = 32,
    PCHM30_FMT_BLOB = 33,
    PCHM30_FMT_IMPLEMENTATION_DEFINED = 34,
    PCHM30_FMT_YCBCR_420_888 = 35,
    PCHM30_FMT_RAW_OPAQUE = 36,
    PCHM30_FMT_RAW10 = 37,
    PCHM30_FMT_RAW12 = 38,
    PCHM30_FMT_RGBA_1010102 = 43,
    PCHM30_FMT_Y8 = 538982489,
    PCHM30_FMT_Y16 = 540422489,
    PCHM30_FMT_YV12 = 842094169,
    PCHM30_FMT_R_8 = 56,
    PCHM30_FMT_R_16_UINT = 57,
    PCHM30_FMT_RG_1616_UINT = 58,
    PCHM30_FMT_RGBA_10101010 = 59,
};

static inline bool pchm30_compute_layout(uint32_t width, uint32_t height, uint32_t layer_count,
                                         int32_t hal_format, uint64_t usage,
                                         pchm30_layout_t* out) {
    if (width == 0 || height == 0 || layer_count == 0) return false;
    memset(out, 0, sizeof(*out));
    out->hal_format = hal_format;

    int32_t fmt = hal_format;
    if (fmt == PCHM30_FMT_IMPLEMENTATION_DEFINED) {
        // Video / camera usage -> YCbCr_420_888 (NV12); display/GPU -> RGBA_8888
        const uint64_t video_cam_mask = (1ULL << 16) | (1ULL << 17) | (1ULL << 18);
        fmt = (usage & video_cam_mask) ? PCHM30_FMT_YCBCR_420_888 : PCHM30_FMT_RGBA_8888;
    }
    out->resolved_format = fmt;

    uint32_t aligned_h = pchm30_align_up(height, 16);

    switch (fmt) {
        case PCHM30_FMT_RGBA_8888:
            out->drm_fourcc = DRM_FORMAT_ABGR8888;
            out->bpp = 4;
            break;
        case PCHM30_FMT_RGBX_8888:
            out->drm_fourcc = DRM_FORMAT_XBGR8888;
            out->bpp = 4;
            break;
        case PCHM30_FMT_BGRA_8888:
            out->drm_fourcc = DRM_FORMAT_ARGB8888;
            out->bpp = 4;
            break;
        case PCHM30_FMT_RGBA_1010102:
            out->drm_fourcc = DRM_FORMAT_ABGR2101010;
            out->bpp = 4;
            break;
        case PCHM30_FMT_RGBA_FP16:
            out->drm_fourcc = DRM_FORMAT_ABGR16161616F;
            out->bpp = 8;
            break;
        case PCHM30_FMT_RGB_565:
            out->drm_fourcc = DRM_FORMAT_RGB565;
            out->bpp = 2;
            break;
        case PCHM30_FMT_RGB_888:
            out->drm_fourcc = DRM_FORMAT_BGR888;
            out->bpp = 3;
            break;
        case PCHM30_FMT_R_8:
        case PCHM30_FMT_Y8:
            out->drm_fourcc = DRM_FORMAT_R8;
            out->bpp = 1;
            break;
        case PCHM30_FMT_BLOB: {
            out->drm_fourcc = DRM_FORMAT_R8;
            out->bpp = 1;
            out->pixel_stride = width;
            out->byte_stride = width;
            out->num_planes = 1;
            out->plane_offset[0] = 0;
            out->plane_stride[0] = width;
            out->alloc_size = pchm30_align_up64(static_cast<uint64_t>(width) * height * layer_count, 4096);
            return true;
        }
        case PCHM30_FMT_YCBCR_420_888:
        case PCHM30_FMT_YCRCB_420_SP: {
            out->drm_fourcc = (fmt == PCHM30_FMT_YCRCB_420_SP) ? DRM_FORMAT_NV21 : DRM_FORMAT_NV12;
            out->bpp = 1;
            uint32_t y_stride = pchm30_align_up(width, 64);
            uint32_t y_size = y_stride * aligned_h;
            uint32_t uv_stride = y_stride;
            uint32_t uv_size = uv_stride * (aligned_h / 2);
            out->pixel_stride = y_stride;
            out->byte_stride = y_stride;
            out->num_planes = 2;
            out->plane_offset[0] = 0;
            out->plane_stride[0] = y_stride;
            out->plane_offset[1] = y_size;
            out->plane_stride[1] = uv_stride;
            out->alloc_size = pchm30_align_up64(static_cast<uint64_t>(y_size + uv_size) * layer_count, 4096);
            return true;
        }
        case PCHM30_FMT_YV12: {
            out->drm_fourcc = DRM_FORMAT_YVU420;
            out->bpp = 1;
            uint32_t y_stride = pchm30_align_up(width, 64);
            uint32_t c_stride = pchm30_align_up(y_stride / 2, 16);
            uint32_t y_size = y_stride * aligned_h;
            uint32_t c_size = c_stride * (aligned_h / 2);
            out->pixel_stride = y_stride;
            out->byte_stride = y_stride;
            out->num_planes = 3;
            out->plane_offset[0] = 0;
            out->plane_stride[0] = y_stride;
            out->plane_offset[1] = y_size;
            out->plane_stride[1] = c_stride;
            out->plane_offset[2] = y_size + c_size;
            out->plane_stride[2] = c_stride;
            out->alloc_size = pchm30_align_up64(static_cast<uint64_t>(y_size + 2 * c_size) * layer_count, 4096);
            return true;
        }
        default:
            return false;
    }

    // Standard single-plane RGB/R8 layout: 64-pixel aligned stride (satisfies Adreno 610 + DPU)
    uint32_t pstride = pchm30_align_up(width, 64);
    uint32_t bstride = pstride * out->bpp;
    out->pixel_stride = pstride;
    out->byte_stride = bstride;
    out->num_planes = 1;
    out->plane_offset[0] = 0;
    out->plane_stride[0] = bstride;
    out->alloc_size = pchm30_align_up64(static_cast<uint64_t>(bstride) * aligned_h * layer_count, 4096);
    return true;
}
