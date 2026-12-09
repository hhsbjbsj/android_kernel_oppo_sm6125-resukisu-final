// pchm30_cam_test.cpp — Media Controller + V4L2 MPLANE RAW10 capture & debayer test for OPPO A11x (SM6125 CAMSS)
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/v4l2-mediabus.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

struct Entity {
    uint32_t id = 0;
    std::string name;
    uint32_t type = 0;
    uint32_t pads = 0;
    uint32_t links = 0;
    uint32_t major = 0;
    uint32_t minor = 0;
    std::string devpath;
};

static std::string find_devnode(uint32_t maj, uint32_t min) {
    char linkpath[128], target[256];
    snprintf(linkpath, sizeof(linkpath), "/sys/dev/char/%u:%u", maj, min);
    ssize_t n = readlink(linkpath, target, sizeof(target) - 1);
    if (n > 0) {
        target[n] = 0;
        const char* base = strrchr(target, '/');
        if (base) return std::string("/dev/") + (base + 1);
    }
    return "";
}

static int xioctl(int fd, unsigned long req, void* arg) {
    int r;
    do { r = ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
    return r;
}

static int set_subdev_fmt(const Entity& e, uint32_t pad, uint32_t w, uint32_t h, uint32_t code) {
    if (e.devpath.empty()) {
        fprintf(stderr, "  [WARN] %s has no devnode\n", e.name.c_str());
        return -1;
    }
    int fd = open(e.devpath.c_str(), O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "  [ERR] open %s (%s): %s\n", e.name.c_str(), e.devpath.c_str(), strerror(errno));
        return -1;
    }
    struct v4l2_subdev_format fmt{};
    fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    fmt.pad = pad;
    fmt.format.width = w;
    fmt.format.height = h;
    fmt.format.code = code;
    fmt.format.field = V4L2_FIELD_NONE;
    int r = xioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt);
    if (r < 0) {
        fprintf(stderr, "  [ERR] S_FMT %s pad=%u (%ux%u code=0x%x): %s\n",
                e.name.c_str(), pad, w, h, code, strerror(errno));
    } else {
        printf("  [OK] S_FMT %s[%u] -> %ux%u code=0x%x\n",
               e.name.c_str(), pad, fmt.format.width, fmt.format.height, fmt.format.code);
    }
    close(fd);
    return r;
}

static int setup_link(int mfd, const Entity& src, uint16_t spad, const Entity& dst, uint16_t dpad, bool enable) {
    struct media_link_desc link{};
    link.source.entity = src.id;
    link.source.index = spad;
    link.source.flags = MEDIA_PAD_FL_SOURCE;
    link.sink.entity = dst.id;
    link.sink.index = dpad;
    link.sink.flags = MEDIA_PAD_FL_SINK;
    link.flags = enable ? MEDIA_LNK_FL_ENABLED : 0;
    int r = xioctl(mfd, MEDIA_IOC_SETUP_LINK, &link);
    if (r < 0) {
        fprintf(stderr, "  [ERR] LINK %s[%u] -> %s[%u] en=%d: %s\n",
                src.name.c_str(), spad, dst.name.c_str(), dpad, enable ? 1 : 0, strerror(errno));
    } else {
        printf("  [OK] LINK %s[%u] -> %s[%u] en=%d\n",
               src.name.c_str(), spad, dst.name.c_str(), dpad, enable ? 1 : 0);
    }
    return r;
}

// Unpack MIPI CSI-2 packed RAW10 (4 pixels in 5 bytes) into 16-bit array (0..1023)
static void unpack_raw10(const uint8_t* src, uint16_t* dst, uint32_t w, uint32_t h, uint32_t stride) {
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = src + y * stride;
        uint16_t* out = dst + y * w;
        for (uint32_t x = 0; x + 3 < w; x += 4) {
            const uint8_t* p = row + (x / 4) * 5;
            uint8_t lsbs = p[4];
            out[x + 0] = (uint16_t(p[0]) << 2) | ((lsbs >> 0) & 3);
            out[x + 1] = (uint16_t(p[1]) << 2) | ((lsbs >> 2) & 3);
            out[x + 2] = (uint16_t(p[2]) << 2) | ((lsbs >> 4) & 3);
            out[x + 3] = (uint16_t(p[3]) << 2) | ((lsbs >> 6) & 3);
        }
    }
}

// Quick 2x2 Bayer bin -> half-res RGB888 PPM with Gray-World AWB + gamma 2.2 (SGBRG10: row0=G,B row1=R,G)
static void save_ppm_sgbrg(const uint16_t* raw, uint32_t w, uint32_t h, const char* path) {
    uint32_t ow = w / 2, oh = h / 2;
    double sumR = 1, sumG = 1, sumB = 1;
    std::vector<float> rgb(ow * oh * 3);
    // Estimate black level ~64 on 10-bit
    const float bl = 64.0f;
    for (uint32_t y = 0; y < oh; ++y) {
        for (uint32_t x = 0; x < ow; ++x) {
            float g1 = std::max(0.0f, float(raw[(2*y)*w + (2*x)]) - bl);
            float b  = std::max(0.0f, float(raw[(2*y)*w + (2*x + 1)]) - bl);
            float r  = std::max(0.0f, float(raw[(2*y + 1)*w + (2*x)]) - bl);
            float g2 = std::max(0.0f, float(raw[(2*y + 1)*w + (2*x + 1)]) - bl);
            float g  = 0.5f * (g1 + g2);
            size_t idx = (y * ow + x) * 3;
            rgb[idx + 0] = r;
            rgb[idx + 1] = g;
            rgb[idx + 2] = b;
            sumR += r; sumG += g; sumB += b;
        }
    }
    double avg = (sumR + sumG + sumB) / 3.0;
    float gainR = float(avg / sumR);
    float gainG = float(avg / sumG);
    float gainB = float(avg / sumB);
    // Find 98th percentile brightness for auto-stretch
    float maxv = 1.0f;
    for (size_t i = 0; i < rgb.size(); i += 3) {
        float yv = 0.299f * rgb[i] * gainR + 0.587f * rgb[i+1] * gainG + 0.114f * rgb[i+2] * gainB;
        if (yv > maxv) maxv = yv;
    }
    float scale = 1.0f / std::max(100.0f, maxv * 0.85f);
    FILE* fp = fopen(path, "wb");
    if (!fp) return;
    fprintf(fp, "P6\n%u %u\n255\n", ow, oh);
    std::vector<uint8_t> out(ow * oh * 3);
    for (size_t i = 0; i < rgb.size(); i += 3) {
        float c[3] = {
            std::min(1.0f, std::max(0.0f, rgb[i+0] * gainR * scale)),
            std::min(1.0f, std::max(0.0f, rgb[i+1] * gainG * scale)),
            std::min(1.0f, std::max(0.0f, rgb[i+2] * gainB * scale)),
        };
        for (int k = 0; k < 3; ++k)
            out[i + k] = uint8_t(std::round(std::pow(c[k], 1.0f / 2.2f) * 255.0f));
    }
    fwrite(out.data(), 1, out.size(), fp);
    fclose(fp);
    printf("[OK] Saved debayered preview %ux%u -> %s (gains R=%.2f G=%.2f B=%.2f max=%.1f)\n",
           ow, oh, path, gainR, gainG, gainB, maxv);
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    const char* media_dev = (argc > 1) ? argv[1] : "/dev/media0";
    int nframes = (argc > 2) ? atoi(argv[2]) : 8;
    int testpat = (argc > 3) ? atoi(argv[3]) : 0;

    int mfd = open(media_dev, O_RDWR);
    if (mfd < 0) {
        fprintf(stderr, "[FATAL] open %s: %s\n", media_dev, strerror(errno));
        return 1;
    }

    struct media_device_info minfo{};
    if (xioctl(mfd, MEDIA_IOC_DEVICE_INFO, &minfo) == 0) {
        printf("Media device: driver=%s model=%s bus=%s\n", minfo.driver, minfo.model, minfo.bus_info);
    }

    std::vector<Entity> ents;
    struct media_entity_desc ed{};
    ed.id = MEDIA_ENT_ID_FLAG_NEXT;
    while (xioctl(mfd, MEDIA_IOC_ENUM_ENTITIES, &ed) == 0) {
        Entity e;
        e.id = ed.id;
        e.name = ed.name;
        e.type = ed.type;
        e.pads = ed.pads;
        e.links = ed.links;
        e.major = ed.dev.major;
        e.minor = ed.dev.minor;
        if (e.major || e.minor) e.devpath = find_devnode(e.major, e.minor);
        printf("  ent[%2u] %-24s pads=%u links=%u dev=%s\n",
               e.id, e.name.c_str(), e.pads, e.links, e.devpath.c_str());
        ents.push_back(e);
        ed.id |= MEDIA_ENT_ID_FLAG_NEXT;
    }

    auto find_ent = [&](const char* prefix) -> const Entity* {
        for (const auto& e : ents) {
            if (e.name.rfind(prefix, 0) == 0) return &e;
        }
        return nullptr;
    };

    bool want_front = (argc > 4 && strcmp(argv[4], "front") == 0);
    const Entity* hi846  = find_ent("hi846");
    const Entity* s5k    = find_ent("s5k3p9sp");
    const Entity* sensor = want_front ? s5k : hi846;
    const Entity* other  = want_front ? hi846 : s5k;
    if (!sensor) sensor = find_ent("ov8856");
    const Entity* csiphy = find_ent("msm_csiphy0");
    const Entity* csid   = find_ent("msm_csid0");
    const Entity* ispif  = find_ent("msm_ispif0");
    const Entity* rdi    = find_ent("msm_vfe0_rdi0");
    const Entity* video  = find_ent("msm_vfe0_video0");

    if (!sensor || !csiphy || !csid || !ispif || !rdi || !video) {
        fprintf(stderr, "[FATAL] Missing pipeline entity (sensor=%p csiphy=%p csid=%p ispif=%p rdi=%p video=%p)\n",
                (void*)sensor, (void*)csiphy, (void*)csid, (void*)ispif, (void*)rdi, (void*)video);
        return 2;
    }

    // Query sensor current format & optionally enable test pattern
    uint32_t W = want_front ? 2320 : 1632;
    uint32_t H = want_front ? 1744 : 1224;
    uint32_t CODE = want_front ? MEDIA_BUS_FMT_SRGGB10_1X10 : MEDIA_BUS_FMT_SGBRG10_1X10;
    {
        int sfd = open(sensor->devpath.c_str(), O_RDWR);
        if (sfd >= 0) {
            struct v4l2_subdev_format fmt{};
            fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
            fmt.pad = 0;
            if (xioctl(sfd, VIDIOC_SUBDEV_G_FMT, &fmt) == 0) {
                printf("Sensor default fmt: %ux%u code=0x%x\n",
                       fmt.format.width, fmt.format.height, fmt.format.code);
                W = fmt.format.width;
                H = fmt.format.height;
                CODE = fmt.format.code;
            }
            if (testpat > 0) {
                struct v4l2_control ctrl{};
                ctrl.id = V4L2_CID_TEST_PATTERN;
                ctrl.value = testpat;
                int tr = xioctl(sfd, VIDIOC_S_CTRL, &ctrl);
                printf("Set sensor test_pattern=%d -> rc=%d (%s)\n", testpat, tr, tr < 0 ? strerror(errno) : "OK");
            }
            struct v4l2_control exp_c{V4L2_CID_EXPOSURE, want_front ? 1200 : 2000};
            xioctl(sfd, VIDIOC_S_CTRL, &exp_c);
            struct v4l2_control gain_c{V4L2_CID_ANALOGUE_GAIN, 128};
            xioctl(sfd, VIDIOC_S_CTRL, &gain_c);
            close(sfd);
        }
    }

    printf("\n=== Configuring Media Links (%s) ===\n", want_front ? "FRONT s5k3p9sp" : "REAR hi846");
    if (other) setup_link(mfd, *other, 0, *csiphy, 0, false);
    setup_link(mfd, *sensor, 0, *csiphy, 0, true);
    setup_link(mfd, *csiphy, 1, *csid,   0, true);
    setup_link(mfd, *csid,   1, *ispif,  0, true);
    setup_link(mfd, *ispif,  1, *rdi,    0, true);
    setup_link(mfd, *rdi,    1, *video,  0, true);

    printf("\n=== Configuring Subdev Formats (%ux%u code=0x%x) ===\n", W, H, CODE);
    set_subdev_fmt(*sensor, 0, W, H, CODE);
    set_subdev_fmt(*csiphy, 0, W, H, CODE);
    set_subdev_fmt(*csiphy, 1, W, H, CODE);
    set_subdev_fmt(*csid,   0, W, H, CODE);
    set_subdev_fmt(*csid,   1, W, H, CODE);
    set_subdev_fmt(*ispif,  0, W, H, CODE);
    set_subdev_fmt(*ispif,  1, W, H, CODE);
    set_subdev_fmt(*rdi,    0, W, H, CODE);
    set_subdev_fmt(*rdi,    1, W, H, CODE);

    printf("\n=== Opening Video Node %s ===\n", video->devpath.c_str());
    int vfd = open(video->devpath.c_str(), O_RDWR);
    if (vfd < 0) {
        fprintf(stderr, "[FATAL] open %s: %s\n", video->devpath.c_str(), strerror(errno));
        return 3;
    }

    if (argc > 4 && strcmp(argv[4], "links_only") == 0) {
        printf("[DIAG links_only] Sleeping 500ms then calling close(vfd) WITHOUT STREAMON...\n");
        usleep(500000);
        close(vfd);
        printf("[DIAG links_only] SURVIVED close(vfd) WITH LINKS!\n");
        close(mfd);
        return 0;
    }

    struct v4l2_format vf{};
    vf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    vf.fmt.pix_mp.width = W;
    vf.fmt.pix_mp.height = H;
    vf.fmt.pix_mp.pixelformat = (CODE == MEDIA_BUS_FMT_SRGGB10_1X10) ? V4L2_PIX_FMT_SRGGB10P : V4L2_PIX_FMT_SGBRG10P;
    vf.fmt.pix_mp.field = V4L2_FIELD_NONE;
    vf.fmt.pix_mp.num_planes = 1;
    if (xioctl(vfd, VIDIOC_S_FMT, &vf) < 0) {
        fprintf(stderr, "[FATAL] VIDIOC_S_FMT failed: %s\n", strerror(errno));
        return 4;
    }
    uint32_t stride = vf.fmt.pix_mp.plane_fmt[0].bytesperline;
    uint32_t sizeimage = vf.fmt.pix_mp.plane_fmt[0].sizeimage;
    printf("[OK] Video fmt: %ux%u fourcc=0x%x stride=%u size=%u\n",
           vf.fmt.pix_mp.width, vf.fmt.pix_mp.height, vf.fmt.pix_mp.pixelformat, stride, sizeimage);

    struct v4l2_requestbuffers req{};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(vfd, VIDIOC_REQBUFS, &req) < 0) {
        fprintf(stderr, "[FATAL] REQBUFS: %s\n", strerror(errno));
        return 5;
    }

    struct Buf { void* ptr = nullptr; size_t len = 0; };
    std::vector<Buf> bufs(req.count);
    for (uint32_t i = 0; i < req.count; ++i) {
        struct v4l2_buffer b{};
        struct v4l2_plane pl{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.length = 1;
        b.m.planes = &pl;
        if (xioctl(vfd, VIDIOC_QUERYBUF, &b) < 0) {
            fprintf(stderr, "[FATAL] QUERYBUF %u: %s\n", i, strerror(errno));
            return 6;
        }
        bufs[i].len = pl.length;
        bufs[i].ptr = mmap(nullptr, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, pl.m.mem_offset);
        if (bufs[i].ptr == MAP_FAILED) {
            fprintf(stderr, "[FATAL] mmap %u: %s\n", i, strerror(errno));
            return 7;
        }
        if (xioctl(vfd, VIDIOC_QBUF, &b) < 0) {
            fprintf(stderr, "[FATAL] QBUF %u: %s\n", i, strerror(errno));
            return 8;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(vfd, VIDIOC_STREAMON, &type) < 0) {
        fprintf(stderr, "[FATAL] STREAMON: %s\n", strerror(errno));
        return 9;
    }
    printf("[OK] STREAMON active! Capturing %d frames...\n", nframes);

    std::vector<uint8_t> last_raw;
    for (int f = 0; f < nframes; ++f) {
        struct pollfd pfd{vfd, POLLIN, 0};
        int pr = poll(&pfd, 1, 3000);
        if (pr <= 0) {
            fprintf(stderr, "[ERR] Frame %d poll timeout (pr=%d errno=%s)\n", f, pr, strerror(errno));
            break;
        }
        struct v4l2_buffer b{};
        struct v4l2_plane pl{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.length = 1;
        b.m.planes = &pl;
        if (xioctl(vfd, VIDIOC_DQBUF, &b) < 0) {
            fprintf(stderr, "[ERR] DQBUF: %s\n", strerror(errno));
            break;
        }
        const uint8_t* p = static_cast<const uint8_t*>(bufs[b.index].ptr);
        uint32_t used = pl.bytesused ? pl.bytesused : sizeimage;
        // Quick byte stats
        uint64_t sum = 0, nz = 0;
        uint8_t mn = 255, mx = 0;
        for (uint32_t i = 0; i < used; i += 7) {
            uint8_t v = p[i];
            sum += v;
            if (v) nz++;
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
        double cnt = double((used + 6) / 7);
        printf("  Frame %d: idx=%u seq=%u bytes=%u min=%u max=%u mean=%.1f nz=%.1f%%\n",
               f, b.index, b.sequence, used, mn, mx, sum / cnt, 100.0 * nz / cnt);
        if (f == nframes - 1) {
            last_raw.assign(p, p + used);
        }
        xioctl(vfd, VIDIOC_QBUF, &b);
    }

    if (!last_raw.empty()) {
        FILE* fp = fopen("/data/local/tmp/cam_raw.bin", "wb");
        if (fp) { fwrite(last_raw.data(), 1, last_raw.size(), fp); fclose(fp); }
        std::vector<uint16_t> unpacked(W * H);
        unpack_raw10(last_raw.data(), unpacked.data(), W, H, stride);
        save_ppm_sgbrg(unpacked.data(), W, H, "/data/local/tmp/cam_preview.ppm");
        sync();
    }

    if (argc > 4 && strcmp(argv[4], "hold") == 0) {
        printf("[HOLD] Sleeping 60s before STREAMOFF so preview can be pulled...\n");
        sleep(60);
    }

    printf("[STEP 1] Calling VIDIOC_STREAMOFF...\n");
    usleep(300000);
    xioctl(vfd, VIDIOC_STREAMOFF, &type);
    printf("[STEP 2] VIDIOC_STREAMOFF returned! Unmapping...\n");
    usleep(300000);
    for (auto& b : bufs) if (b.ptr && b.ptr != MAP_FAILED) munmap(b.ptr, b.len);
    if (argc > 4 && strcmp(argv[4], "reqbufs_zero") == 0) {
        printf("[STEP 2b] Calling REQBUFS(0) BEFORE close(vfd)...\n");
        usleep(300000);
        struct v4l2_requestbuffers req0{};
        req0.count = 0;
        req0.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        req0.memory = V4L2_MEMORY_MMAP;
        int rr = xioctl(vfd, VIDIOC_REQBUFS, &req0);
        printf("[STEP 2c] REQBUFS(0) returned rc=%d! Waiting 2s...\n", rr);
        sleep(2);
    }
    printf("[STEP 3] Calling close(vfd)...\n");
    usleep(300000);
    close(vfd);
    printf("[STEP 4] close(vfd) returned! Closing media...\n");
    close(mfd);
    printf("[STEP 5] ALL CLEAN!\n");
    return 0;
}
