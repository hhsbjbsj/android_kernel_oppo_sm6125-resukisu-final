// Open-source ALSA/QDSP6 Primary Audio HAL for OPPO A11x (PCHM30, SM6125, Linux 6.12)
// Targets Android HIDL audio@6.0-impl (AUDIO_DEVICE_API_VERSION_3_0, ARM32 + ARM64).

#define LOG_TAG "audio_hw_pchm30"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <system/audio.h>
#include <tinyalsa/asoundlib.h>

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static constexpr unsigned int kCardId = 0;
static constexpr unsigned int kDefaultRate = 48000;
static constexpr unsigned int kPrimaryOutPeriodSize = 960;   // 20 ms at 48 kHz
static constexpr unsigned int kDeepOutPeriodSize = 1920;     // 40 ms at 48 kHz (fewer wakeups + anti-XRUN)
static constexpr unsigned int kOutPeriodCount = 4;
static constexpr unsigned int kInPeriodSize = 960;
static constexpr unsigned int kInPeriodCount = 4;

struct pchm30_audio_device {
    struct audio_hw_device hw_dev;
    pthread_mutex_t lock;
    struct mixer* mixer;
    audio_mode_t mode;
    audio_devices_t out_device;
    audio_devices_t in_device;
    bool mic_mute;
    uint32_t active_out_mask;
    bool route_active;
    bool pcm_out_busy[2];
    bool pcm_in_busy;
    audio_patch_handle_t next_patch_handle;
};

struct pchm30_stream_out {
    struct audio_stream_out stream;
    pthread_mutex_t lock;
    pthread_mutex_t pos_lock;
    struct pchm30_audio_device* adev;
    struct pcm* pcm;
    unsigned int pcm_device;
    unsigned int period_size;
    unsigned int period_count;
    unsigned int sample_rate;
    audio_channel_mask_t channel_mask;
    unsigned int channels;
    audio_format_t format;
    audio_devices_t devices;
    audio_output_flags_t flags;
    bool standby;
    uint64_t frames_written;
    uint64_t last_presented;
    struct timespec last_pos_ts;
    bool pos_valid;
};

struct pchm30_stream_in {
    struct audio_stream_in stream;
    pthread_mutex_t lock;
    struct pchm30_audio_device* adev;
    struct pcm* pcm;
    unsigned int pcm_device;
    unsigned int sample_rate;
    audio_channel_mask_t channel_mask;
    unsigned int channels;
    audio_format_t format;
    audio_devices_t devices;
    bool standby;
    uint64_t frames_read;
};

static void set_ctl_int(struct mixer* m, const char* name, int val) {
    if (!m) return;
    struct mixer_ctl* ctl = mixer_get_ctl_by_name(m, name);
    if (!ctl) return;
    unsigned int n = mixer_ctl_get_num_values(ctl);
    for (unsigned int i = 0; i < n; ++i) {
        mixer_ctl_set_value(ctl, i, val);
    }
}

static void set_ctl_enum(struct mixer* m, const char* name, const char* val) {
    if (!m) return;
    struct mixer_ctl* ctl = mixer_get_ctl_by_name(m, name);
    if (!ctl) return;
    mixer_ctl_set_enum_by_string(ctl, val);
}

static struct mixer* ensure_mixer_locked(struct pchm30_audio_device* adev) {
    if (!adev->mixer) {
        adev->mixer = mixer_open(kCardId);
        if (!adev->mixer) {
            ALOGW("mixer_open(%u) failed: %s", kCardId, strerror(errno));
        }
    }
    return adev->mixer;
}

static void apply_out_route_locked(struct pchm30_audio_device* adev,
                                   audio_devices_t dev, bool enable) {
    struct mixer* m = ensure_mixer_locked(adev);
    if (!m) return;

    if (!enable) {
        set_ctl_enum(m, "SpkrTop Mode", "Off");
        set_ctl_enum(m, "SpkrBot Mode", "Off");
        set_ctl_int(m, "EAR_RDAC Switch", 0);
        set_ctl_int(m, "AUX_RDAC Switch", 0);
        set_ctl_int(m, "LO Switch", 0);
        set_ctl_int(m, "HPHL_RDAC Switch", 0);
        set_ctl_int(m, "HPHR_RDAC Switch", 0);
        set_ctl_int(m, "HPHL Switch", 0);
        set_ctl_int(m, "HPHR Switch", 0);
        set_ctl_enum(m, "RX_MACRO RX0 MUX", "ZERO");
        set_ctl_enum(m, "RX_MACRO RX1 MUX", "ZERO");
        set_ctl_enum(m, "RX INT0_1 MIX1 INP0", "ZERO");
        set_ctl_enum(m, "RX INT1_1 MIX1 INP0", "ZERO");
        set_ctl_enum(m, "RX INT2_1 MIX1 INP0", "ZERO");
        set_ctl_enum(m, "RX INT0_1 INTERP", "ZERO");
        set_ctl_enum(m, "RX INT1_1 INTERP", "ZERO");
        set_ctl_enum(m, "RX INT2_1 INTERP", "ZERO");
        return;
    }

    const bool use_hph = (dev & (AUDIO_DEVICE_OUT_WIRED_HEADSET |
                                 AUDIO_DEVICE_OUT_WIRED_HEADPHONE)) != 0;
    const bool use_ear = (!use_hph) && ((dev & AUDIO_DEVICE_OUT_EARPIECE) != 0);

    set_ctl_enum(m, "RX_MACRO RX0 MUX", "AIF1_PB");
    set_ctl_enum(m, "RX_MACRO RX1 MUX", "AIF1_PB");
    set_ctl_enum(m, "RX INT0_1 MIX1 INP0", "RX0");
    set_ctl_enum(m, "RX INT0 DEM MUX", "CLSH_DSM_OUT");
    set_ctl_enum(m, "RX INT0_1 INTERP", "RX INT0_1 MIX1");

    if (use_hph) {
        ALOGI("Routing output -> Wired Headphones (dev=0x%x)", dev);
        set_ctl_enum(m, "SpkrTop Mode", "Off");
        set_ctl_enum(m, "SpkrBot Mode", "Off");
        set_ctl_int(m, "EAR_RDAC Switch", 0);
        set_ctl_int(m, "AUX_RDAC Switch", 0);
        set_ctl_int(m, "LO Switch", 0);
        set_ctl_int(m, "RX_EAR Mode Switch", 0);
        set_ctl_enum(m, "RX HPH Mode", "CLS_H_NORMAL");
        set_ctl_enum(m, "RX INT1_1 MIX1 INP0", "RX1");
        set_ctl_enum(m, "RX INT1 DEM MUX", "CLSH_DSM_OUT");
        set_ctl_enum(m, "RX INT1_1 INTERP", "RX INT1_1 MIX1");
        set_ctl_enum(m, "RX INT2_1 MIX1 INP0", "ZERO");
        set_ctl_enum(m, "RX INT2_1 INTERP", "ZERO");
        set_ctl_int(m, "HPHL_RDAC Switch", 1);
        set_ctl_int(m, "HPHR_RDAC Switch", 1);
        set_ctl_int(m, "HPHL Switch", 1);
        set_ctl_int(m, "HPHR Switch", 1);
        set_ctl_int(m, "HPHL Volume", 20);
        set_ctl_int(m, "HPHR Volume", 20);
        set_ctl_int(m, "RX_RX0 Digital Volume", 82);
        set_ctl_int(m, "RX_RX1 Digital Volume", 82);
    } else if (use_ear) {
        ALOGI("Routing output -> Earpiece (dev=0x%x)", dev);
        set_ctl_int(m, "HPHL_RDAC Switch", 0);
        set_ctl_int(m, "HPHR_RDAC Switch", 0);
        set_ctl_int(m, "HPHL Switch", 0);
        set_ctl_int(m, "HPHR Switch", 0);
        set_ctl_int(m, "AUX_RDAC Switch", 0);
        set_ctl_int(m, "LO Switch", 0);
        set_ctl_enum(m, "RX INT1_1 MIX1 INP0", "ZERO");
        set_ctl_enum(m, "RX INT1_1 INTERP", "ZERO");
        set_ctl_enum(m, "RX INT2_1 MIX1 INP0", "ZERO");
        set_ctl_enum(m, "RX INT2_1 INTERP", "ZERO");
        set_ctl_enum(m, "RDAC3_MUX", "RX1");
        set_ctl_int(m, "EAR_RDAC Switch", 1);
        set_ctl_int(m, "RX_EAR Mode Switch", 1);
        set_ctl_int(m, "EAR_PA Volume", 16);
        set_ctl_int(m, "RX_RX0 Digital Volume", 80);
        set_ctl_enum(m, "SpkrTop Mode", "ABRCV");
        set_ctl_enum(m, "SpkrBot Mode", "Off");
    } else {
        ALOGI("Routing output -> Stereo Dual-AW87339 Speakers (dev=0x%x)", dev);
        set_ctl_int(m, "HPHL_RDAC Switch", 0);
        set_ctl_int(m, "HPHR_RDAC Switch", 0);
        set_ctl_int(m, "HPHL Switch", 0);
        set_ctl_int(m, "HPHR Switch", 0);
        set_ctl_enum(m, "RX HPH Mode", "CLS_AB");
        set_ctl_enum(m, "RX INT1_1 MIX1 INP0", "ZERO");
        set_ctl_enum(m, "RX INT1_1 INTERP", "ZERO");
        set_ctl_enum(m, "RX INT2_1 MIX1 INP0", "RX1");
        set_ctl_enum(m, "RX INT2_1 INTERP", "RX INT2_1 MIX1");
        set_ctl_enum(m, "RDAC3_MUX", "RX1");
        set_ctl_int(m, "EAR_RDAC Switch", 1);
        set_ctl_int(m, "AUX_RDAC Switch", 1);
        set_ctl_int(m, "LO Switch", 1);
        set_ctl_int(m, "RX_EAR Mode Switch", 1);
        set_ctl_int(m, "EAR_PA Volume", 18);
        set_ctl_int(m, "RX_RX0 Digital Volume", 82);
        set_ctl_int(m, "RX_RX2 Digital Volume", 82);
        set_ctl_enum(m, "SpkrTop Mode", "KSPK");
        set_ctl_enum(m, "SpkrBot Mode", "KSPK");
    }
}

static void apply_in_route_locked(struct pchm30_audio_device* adev,
                                  audio_devices_t dev, bool enable) {
    struct mixer* m = ensure_mixer_locked(adev);
    if (!m) return;

    if (!enable) {
        set_ctl_int(m, "MultiMedia3 Mixer TX_CODEC_DMA_TX_3", 0);
        set_ctl_int(m, "TX_AIF1_CAP Mixer DEC0", 0);
        set_ctl_enum(m, "TX SMIC MUX0", "ZERO");
        set_ctl_int(m, "ADC1_MIXER Switch", 0);
        set_ctl_int(m, "ADC1 Switch", 0);
        set_ctl_int(m, "ADC2_MIXER Switch", 0);
        set_ctl_int(m, "ADC2 Switch", 0);
        return;
    }

    const bool use_headset_mic = (dev == AUDIO_DEVICE_IN_WIRED_HEADSET);
    set_ctl_int(m, "MultiMedia3 Mixer TX_CODEC_DMA_TX_3", 1);
    set_ctl_int(m, "TX_AIF1_CAP Mixer DEC0", 1);
    set_ctl_enum(m, "TX DEC0 MUX", "SWR_MIC");
    set_ctl_int(m, "TX_DEC0 Volume", 90);
    if (use_headset_mic) {
        set_ctl_enum(m, "TX SMIC MUX0", "ADC1");
        set_ctl_int(m, "ADC1_MIXER Switch", 0);
        set_ctl_int(m, "ADC1 Switch", 0);
        set_ctl_int(m, "ADC2_MIXER Switch", 1);
        set_ctl_int(m, "ADC2 Switch", 1);
        set_ctl_int(m, "ADC2 Volume", 12);
    } else {
        set_ctl_enum(m, "TX SMIC MUX0", "ADC0");
        set_ctl_int(m, "ADC2_MIXER Switch", 0);
        set_ctl_int(m, "ADC2 Switch", 0);
        set_ctl_int(m, "ADC1_MIXER Switch", 1);
        set_ctl_int(m, "ADC1 Switch", 1);
        set_ctl_int(m, "ADC1 Volume", 12);
    }
}

static bool parse_kv_int(const char* kv_pairs, const char* key, int* out_val) {
    if (!kv_pairs || !key || !out_val) return false;
    size_t klen = strlen(key);
    const char* p = kv_pairs;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            char* endp = nullptr;
            long v = strtol(p + klen + 1, &endp, 0);
            if (endp != p + klen + 1) {
                *out_val = static_cast<int>(v);
                return true;
            }
        }
        const char* semi = strchr(p, ';');
        if (!semi) break;
        p = semi + 1;
    }
    return false;
}

static void sleep_frames(size_t frames, unsigned int rate) {
    if (rate == 0) rate = kDefaultRate;
    uint64_t us = (static_cast<uint64_t>(frames) * 1000000ULL) / rate;
    if (us > 500000ULL) us = 500000ULL;
    if (us > 0) usleep(static_cast<useconds_t>(us));
}

// ==================== Output Stream Methods ====================

static uint32_t out_get_sample_rate(const struct audio_stream* s) {
    const auto* out = reinterpret_cast<const struct pchm30_stream_out*>(s);
    return out->sample_rate;
}
static int out_set_sample_rate(struct audio_stream*, uint32_t) { return -ENOSYS; }
static size_t out_get_buffer_size(const struct audio_stream* s) {
    const auto* out = reinterpret_cast<const struct pchm30_stream_out*>(s);
    return out->period_size * out->channels * sizeof(int16_t);
}
static audio_channel_mask_t out_get_channels(const struct audio_stream* s) {
    const auto* out = reinterpret_cast<const struct pchm30_stream_out*>(s);
    return out->channel_mask;
}
static audio_format_t out_get_format(const struct audio_stream* s) {
    const auto* out = reinterpret_cast<const struct pchm30_stream_out*>(s);
    return out->format;
}
static int out_set_format(struct audio_stream*, audio_format_t) { return -ENOSYS; }

static int do_out_standby_locked(struct pchm30_stream_out* out) {
    if (out->standby) return 0;
    struct pchm30_audio_device* adev = out->adev;
    const uint32_t bit = 1u << (out->pcm_device & 3u);

    // Anti-pop + race-free multi-stream standby:
    // Clear our active bit FIRST under adev->lock. Only soft-mute AW87339 PAs and mark
    // route_active=false if NO other output stream is active. If another stream starts
    // during pcm_close(), it sees route_active==false and immediately re-enables the PAs!
    pthread_mutex_lock(&adev->lock);
    adev->active_out_mask &= ~bit;
    if (adev->active_out_mask == 0) {
        struct mixer* m = ensure_mixer_locked(adev);
        if (m) {
            set_ctl_enum(m, "SpkrTop Mode", "Off");
            set_ctl_enum(m, "SpkrBot Mode", "Off");
        }
        adev->route_active = false;
    }
    pthread_mutex_unlock(&adev->lock);

    if (out->pcm) {
        pcm_close(out->pcm);
        out->pcm = nullptr;
    }

    pthread_mutex_lock(&adev->lock);
    struct mixer* m = ensure_mixer_locked(adev);
    if (m) {
        const char* ctl = (out->pcm_device == 0)
            ? "RX_CODEC_DMA_RX_0 Audio Mixer MultiMedia1"
            : "RX_CODEC_DMA_RX_0 Audio Mixer MultiMedia2";
        set_ctl_int(m, ctl, 0);
    }
    if (adev->active_out_mask == 0 && !adev->route_active) {
        apply_out_route_locked(adev, adev->out_device, false);
    }
    pthread_mutex_unlock(&adev->lock);

    pthread_mutex_lock(&out->pos_lock);
    out->last_presented = out->frames_written;
    out->pos_valid = false;
    pthread_mutex_unlock(&out->pos_lock);

    out->standby = true;
    return 0;
}

static int out_standby(struct audio_stream* s) {
    auto* out = reinterpret_cast<struct pchm30_stream_out*>(s);
    pthread_mutex_lock(&out->lock);
    int rc = do_out_standby_locked(out);
    pthread_mutex_unlock(&out->lock);
    return rc;
}

static int out_dump(const struct audio_stream*, int) { return 0; }
static audio_devices_t out_get_device(const struct audio_stream* s) {
    const auto* out = reinterpret_cast<const struct pchm30_stream_out*>(s);
    return out->devices;
}
static int out_set_device(struct audio_stream*, audio_devices_t) { return 0; }

static int out_set_parameters(struct audio_stream* s, const char* kv_pairs) {
    auto* out = reinterpret_cast<struct pchm30_stream_out*>(s);
    int routing = 0;
    if (parse_kv_int(kv_pairs, AUDIO_PARAMETER_STREAM_ROUTING, &routing) && routing > 0) {
        audio_devices_t new_dev = static_cast<audio_devices_t>(routing);
        pthread_mutex_lock(&out->lock);
        out->devices = new_dev;
        pthread_mutex_lock(&out->adev->lock);
        if (out->adev->out_device != new_dev) {
            out->adev->out_device = new_dev;
            if (out->adev->active_out_mask != 0) {
                apply_out_route_locked(out->adev, new_dev, true);
                out->adev->route_active = true;
            }
        }
        pthread_mutex_unlock(&out->adev->lock);
        pthread_mutex_unlock(&out->lock);
    }
    return 0;
}

static char* out_get_parameters(const struct audio_stream* s, const char* keys) {
    const auto* out = reinterpret_cast<const struct pchm30_stream_out*>(s);
    if (keys && strstr(keys, AUDIO_PARAMETER_STREAM_SUP_FORMATS)) {
        return strdup("sup_formats=AUDIO_FORMAT_PCM_16_BIT");
    }
    if (keys && strstr(keys, AUDIO_PARAMETER_STREAM_SUP_CHANNELS)) {
        return strdup("sup_channels=AUDIO_CHANNEL_OUT_STEREO");
    }
    if (keys && strstr(keys, AUDIO_PARAMETER_STREAM_SUP_SAMPLING_RATES)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "sup_sampling_rates=%u", out->sample_rate);
        return strdup(buf);
    }
    return strdup("");
}

static int out_add_audio_effect(const struct audio_stream*, effect_handle_t) { return 0; }
static int out_remove_audio_effect(const struct audio_stream*, effect_handle_t) { return 0; }

static uint32_t out_get_latency(const struct audio_stream_out* s) {
    const auto* out = reinterpret_cast<const struct pchm30_stream_out*>(s);
    return (out->period_size * out->period_count * 1000) / out->sample_rate;
}

static int out_set_volume(struct audio_stream_out*, float, float) {
    return -ENOSYS; // Let AudioFlinger apply smooth software volume scaling
}

static int start_output_stream_locked(struct pchm30_stream_out* out) {
    struct pchm30_audio_device* adev = out->adev;
    const uint32_t bit = 1u << (out->pcm_device & 3u);

    pthread_mutex_lock(&adev->lock);
    struct mixer* m = ensure_mixer_locked(adev);
    if (m) {
        const char* ctl = (out->pcm_device == 0)
            ? "RX_CODEC_DMA_RX_0 Audio Mixer MultiMedia1"
            : "RX_CODEC_DMA_RX_0 Audio Mixer MultiMedia2";
        set_ctl_int(m, ctl, 1);
    }
    bool need_route = !adev->route_active || (adev->active_out_mask == 0);
    if (out->devices != AUDIO_DEVICE_NONE && out->devices != adev->out_device) {
        adev->out_device = out->devices;
        need_route = true;
    }
    if (need_route) {
        apply_out_route_locked(adev, adev->out_device, true);
        adev->route_active = true;
    }
    adev->active_out_mask |= bit;
    pthread_mutex_unlock(&adev->lock);

    struct pcm_config cfg{};
    cfg.channels = out->channels;
    cfg.rate = out->sample_rate;
    cfg.period_size = out->period_size;
    cfg.period_count = out->period_count;
    cfg.format = PCM_FORMAT_S16_LE;
    // v49 Anti-XRUN QDSP6 config:
    // - Wait for 2 periods before starting ADSP DMA (prevents immediate startup EPIPE)
    // - Set stop_threshold to INT32_MAX so ALSA clamps to runtime->boundary and NEVER
    //   tears down/re-prepares Q6ASM on a 1ms scheduling hiccup (which previously trapped
    //   MultiMedia2 in a 20ms+15ms=35ms half-speed 26kHz XRUN-recover storm!).
    cfg.start_threshold = out->period_size * 2;
    cfg.stop_threshold = 0x7fffffffU;
    cfg.avail_min = out->period_size;
    cfg.silence_threshold = 0;
    cfg.silence_size = 0;

    out->pcm = pcm_open(kCardId, out->pcm_device, PCM_OUT, &cfg);
    if (!out->pcm || !pcm_is_ready(out->pcm)) {
        ALOGE("pcm_open(card=%u, dev=%u, OUT) failed: %s",
              kCardId, out->pcm_device, out->pcm ? pcm_get_error(out->pcm) : "null");
        if (out->pcm) {
            pcm_close(out->pcm);
            out->pcm = nullptr;
        }
        pthread_mutex_lock(&adev->lock);
        struct mixer* mf = ensure_mixer_locked(adev);
        if (mf) {
            const char* ctl = (out->pcm_device == 0)
                ? "RX_CODEC_DMA_RX_0 Audio Mixer MultiMedia1"
                : "RX_CODEC_DMA_RX_0 Audio Mixer MultiMedia2";
            set_ctl_int(mf, ctl, 0);
        }
        adev->active_out_mask &= ~bit;
        if (adev->active_out_mask == 0) {
            apply_out_route_locked(adev, adev->out_device, false);
            adev->route_active = false;
        }
        pthread_mutex_unlock(&adev->lock);
        return -EIO;
    }
    pcm_prepare(out->pcm);
    out->standby = false;
    ALOGI("Opened PCM OUT card=%u dev=%u rate=%u ch=%u period=%u x%u",
          kCardId, out->pcm_device, out->sample_rate, out->channels,
          out->period_size, out->period_count);
    return 0;
}

static ssize_t out_write(struct audio_stream_out* s, const void* buffer, size_t bytes) {
    auto* out = reinterpret_cast<struct pchm30_stream_out*>(s);
    const size_t frame_bytes = out->channels * sizeof(int16_t);
    const size_t frames = bytes / (frame_bytes ? frame_bytes : 4);

    pthread_mutex_lock(&out->lock);
    if (out->standby) {
        if (start_output_stream_locked(out) != 0) {
            pthread_mutex_unlock(&out->lock);
            sleep_frames(frames, out->sample_rate);
            pthread_mutex_lock(&out->pos_lock);
            out->frames_written += frames;
            out->last_presented = out->frames_written;
            clock_gettime(CLOCK_MONOTONIC, &out->last_pos_ts);
            pthread_mutex_unlock(&out->pos_lock);
            return static_cast<ssize_t>(bytes);
        }
    }

    int rc = 0;
    if (out->pcm) {
        rc = pcm_write(out->pcm, buffer, bytes);
        if (rc != 0) {
            ALOGW("pcm_write failed (%s); resetting stream", pcm_get_error(out->pcm));
            do_out_standby_locked(out);
            sleep_frames(frames, out->sample_rate);
        }
    } else {
        sleep_frames(frames, out->sample_rate);
    }

    uint64_t new_written = out->frames_written + frames;
    uint64_t presented = new_written;
    if (out->pcm && !out->standby) {
        unsigned int avail = 0;
        struct timespec hw_ts{};
        if (pcm_get_htimestamp(out->pcm, &avail, &hw_ts) == 0) {
            unsigned int buf_frames = pcm_get_buffer_size(out->pcm);
            if (avail <= buf_frames) {
                uint64_t kernel_delay = buf_frames - avail;
                if (presented > kernel_delay) presented -= kernel_delay;
                else presented = 0;
            }
        }
    }
    struct timespec now_ts{};
    clock_gettime(CLOCK_MONOTONIC, &now_ts);

    pthread_mutex_lock(&out->pos_lock);
    out->frames_written = new_written;
    if (presented < out->last_presented) {
        presented = out->last_presented;
    }
    if (presented > new_written) {
        presented = new_written;
    }
    out->last_presented = presented;
    out->last_pos_ts = now_ts;
    out->pos_valid = (out->pcm != nullptr && !out->standby);
    pthread_mutex_unlock(&out->pos_lock);

    pthread_mutex_unlock(&out->lock);
    return static_cast<ssize_t>(bytes);
}

static int out_get_render_position(const struct audio_stream_out* s, uint32_t* dsp_frames) {
    auto* out = const_cast<struct pchm30_stream_out*>(
        reinterpret_cast<const struct pchm30_stream_out*>(s));
    if (!dsp_frames) return -EINVAL;
    pthread_mutex_lock(&out->pos_lock);
    *dsp_frames = static_cast<uint32_t>(out->frames_written & 0xffffffffULL);
    pthread_mutex_unlock(&out->pos_lock);
    return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out*, int64_t*) {
    return -ENOSYS;
}

static int out_get_presentation_position(const struct audio_stream_out* s,
                                         uint64_t* frames, struct timespec* timestamp) {
    auto* out = const_cast<struct pchm30_stream_out*>(
        reinterpret_cast<const struct pchm30_stream_out*>(s));
    if (!frames || !timestamp) return -EINVAL;
    // v49 Lock-free wrt pcm_write(): NEVER acquire out->lock here so AudioTrack::getTimestamp()
    // returns in <1us instead of stalling 20-40ms behind blocking ALSA pcm_write()!
    struct timespec now_ts{};
    clock_gettime(CLOCK_MONOTONIC, &now_ts);

    pthread_mutex_lock(&out->pos_lock);
    uint64_t presented = out->last_presented;
    uint64_t written = out->frames_written;
    if (out->pos_valid) {
        int64_t dt_ns = (static_cast<int64_t>(now_ts.tv_sec) - static_cast<int64_t>(out->last_pos_ts.tv_sec)) * 1000000000LL +
                        (static_cast<int64_t>(now_ts.tv_nsec) - static_cast<int64_t>(out->last_pos_ts.tv_nsec));
        if (dt_ns > 0 && dt_ns < 500000000LL) {
            uint64_t extra = (static_cast<uint64_t>(dt_ns) * out->sample_rate) / 1000000000ULL;
            presented += extra;
            if (presented > written) presented = written;
        }
    }
    pthread_mutex_unlock(&out->pos_lock);

    *timestamp = now_ts;
    *frames = presented;
    return 0;
}

static void out_update_source_metadata(struct audio_stream_out*, const struct source_metadata*) {}

// ==================== Input Stream Methods ====================

static uint32_t in_get_sample_rate(const struct audio_stream* s) {
    const auto* in = reinterpret_cast<const struct pchm30_stream_in*>(s);
    return in->sample_rate;
}
static int in_set_sample_rate(struct audio_stream*, uint32_t) { return -ENOSYS; }
static size_t in_get_buffer_size(const struct audio_stream* s) {
    const auto* in = reinterpret_cast<const struct pchm30_stream_in*>(s);
    return kInPeriodSize * in->channels * sizeof(int16_t);
}
static audio_channel_mask_t in_get_channels(const struct audio_stream* s) {
    const auto* in = reinterpret_cast<const struct pchm30_stream_in*>(s);
    return in->channel_mask;
}
static audio_format_t in_get_format(const struct audio_stream* s) {
    const auto* in = reinterpret_cast<const struct pchm30_stream_in*>(s);
    return in->format;
}
static int in_set_format(struct audio_stream*, audio_format_t) { return -ENOSYS; }

static int do_in_standby_locked(struct pchm30_stream_in* in) {
    if (in->standby) return 0;
    if (in->pcm) {
        pcm_close(in->pcm);
        in->pcm = nullptr;
    }
    pthread_mutex_lock(&in->adev->lock);
    apply_in_route_locked(in->adev, in->devices, false);
    pthread_mutex_unlock(&in->adev->lock);
    in->standby = true;
    return 0;
}

static int in_standby(struct audio_stream* s) {
    auto* in = reinterpret_cast<struct pchm30_stream_in*>(s);
    pthread_mutex_lock(&in->lock);
    int rc = do_in_standby_locked(in);
    pthread_mutex_unlock(&in->lock);
    return rc;
}

static int in_dump(const struct audio_stream*, int) { return 0; }
static audio_devices_t in_get_device(const struct audio_stream* s) {
    const auto* in = reinterpret_cast<const struct pchm30_stream_in*>(s);
    return in->devices;
}
static int in_set_device(struct audio_stream*, audio_devices_t) { return 0; }

static int in_set_parameters(struct audio_stream* s, const char* kv_pairs) {
    auto* in = reinterpret_cast<struct pchm30_stream_in*>(s);
    int routing = 0;
    if (parse_kv_int(kv_pairs, AUDIO_PARAMETER_STREAM_ROUTING, &routing) && routing != 0) {
        audio_devices_t new_dev = static_cast<audio_devices_t>(routing);
        pthread_mutex_lock(&in->lock);
        in->devices = new_dev;
        if (!in->standby) {
            pthread_mutex_lock(&in->adev->lock);
            apply_in_route_locked(in->adev, new_dev, true);
            pthread_mutex_unlock(&in->adev->lock);
        }
        pthread_mutex_unlock(&in->lock);
    }
    return 0;
}

static char* in_get_parameters(const struct audio_stream*, const char*) { return strdup(""); }
static int in_add_audio_effect(const struct audio_stream*, effect_handle_t) { return 0; }
static int in_remove_audio_effect(const struct audio_stream*, effect_handle_t) { return 0; }
static int in_set_gain(struct audio_stream_in*, float) { return 0; }

static int start_input_stream_locked(struct pchm30_stream_in* in) {
    pthread_mutex_lock(&in->adev->lock);
    apply_in_route_locked(in->adev, in->devices, true);
    pthread_mutex_unlock(&in->adev->lock);

    struct pcm_config cfg{};
    cfg.channels = in->channels;
    cfg.rate = in->sample_rate;
    cfg.period_size = kInPeriodSize;
    cfg.period_count = kInPeriodCount;
    cfg.format = PCM_FORMAT_S16_LE;
    cfg.start_threshold = 1;
    cfg.stop_threshold = kInPeriodSize * kInPeriodCount;

    in->pcm = pcm_open(kCardId, in->pcm_device, PCM_IN, &cfg);
    if (!in->pcm || !pcm_is_ready(in->pcm)) {
        ALOGE("pcm_open(card=%u, dev=%u, IN) failed: %s",
              kCardId, in->pcm_device, in->pcm ? pcm_get_error(in->pcm) : "null");
        if (in->pcm) {
            pcm_close(in->pcm);
            in->pcm = nullptr;
        }
        return -EIO;
    }
    in->standby = false;
    ALOGI("Opened PCM IN card=%u dev=%u rate=%u ch=%u",
          kCardId, in->pcm_device, in->sample_rate, in->channels);
    return 0;
}

static ssize_t in_read(struct audio_stream_in* s, void* buffer, size_t bytes) {
    auto* in = reinterpret_cast<struct pchm30_stream_in*>(s);
    const size_t frame_bytes = in->channels * sizeof(int16_t);
    const size_t frames = bytes / (frame_bytes ? frame_bytes : 2);

    pthread_mutex_lock(&in->lock);
    if (in->standby) {
        if (start_input_stream_locked(in) != 0) {
            pthread_mutex_unlock(&in->lock);
            memset(buffer, 0, bytes);
            sleep_frames(frames, in->sample_rate);
            in->frames_read += frames;
            return static_cast<ssize_t>(bytes);
        }
    }

    int rc = 0;
    if (in->pcm) {
        rc = pcm_read(in->pcm, buffer, bytes);
        if (rc != 0) {
            ALOGW("pcm_read failed (%s); returning silence", pcm_get_error(in->pcm));
            memset(buffer, 0, bytes);
            do_in_standby_locked(in);
            sleep_frames(frames, in->sample_rate);
        }
    } else {
        memset(buffer, 0, bytes);
        sleep_frames(frames, in->sample_rate);
    }
    if (in->adev->mic_mute) {
        memset(buffer, 0, bytes);
    }
    in->frames_read += frames;
    pthread_mutex_unlock(&in->lock);
    return static_cast<ssize_t>(bytes);
}

static uint32_t in_get_input_frames_lost(struct audio_stream_in*) { return 0; }

static int in_get_capture_position(const struct audio_stream_in* s,
                                   int64_t* frames, int64_t* time_ns) {
    const auto* in = reinterpret_cast<const struct pchm30_stream_in*>(s);
    if (!frames || !time_ns) return -EINVAL;
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    *frames = static_cast<int64_t>(in->frames_read);
    *time_ns = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    return 0;
}

static void in_update_sink_metadata(struct audio_stream_in*, const struct sink_metadata*) {}

// ==================== Audio Hardware Device Methods ====================

static int adev_init_check(const struct audio_hw_device*) { return 0; }
static int adev_set_voice_volume(struct audio_hw_device*, float) { return 0; }
static int adev_set_master_volume(struct audio_hw_device*, float) { return -ENOSYS; }
static int adev_get_master_volume(struct audio_hw_device*, float*) { return -ENOSYS; }
static int adev_set_master_mute(struct audio_hw_device*, bool) { return -ENOSYS; }
static int adev_get_master_mute(struct audio_hw_device*, bool*) { return -ENOSYS; }

static int adev_set_mode(struct audio_hw_device* dev, audio_mode_t mode) {
    auto* adev = reinterpret_cast<struct pchm30_audio_device*>(dev);
    pthread_mutex_lock(&adev->lock);
    adev->mode = mode;
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_set_mic_mute(struct audio_hw_device* dev, bool state) {
    auto* adev = reinterpret_cast<struct pchm30_audio_device*>(dev);
    pthread_mutex_lock(&adev->lock);
    adev->mic_mute = state;
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_get_mic_mute(const struct audio_hw_device* dev, bool* state) {
    const auto* adev = reinterpret_cast<const struct pchm30_audio_device*>(dev);
    if (!state) return -EINVAL;
    *state = adev->mic_mute;
    return 0;
}

static int adev_set_parameters(struct audio_hw_device*, const char*) { return 0; }
static char* adev_get_parameters(const struct audio_hw_device*, const char*) { return strdup(""); }

static size_t adev_get_input_buffer_size(const struct audio_hw_device*,
                                         const struct audio_config* config) {
    unsigned int ch = 1;
    if (config && config->channel_mask == AUDIO_CHANNEL_IN_STEREO) ch = 2;
    return kInPeriodSize * ch * sizeof(int16_t);
}

static int adev_open_output_stream(struct audio_hw_device* dev,
                                   audio_io_handle_t,
                                   audio_devices_t devices,
                                   audio_output_flags_t flags,
                                   struct audio_config* config,
                                   struct audio_stream_out** stream_out,
                                   const char*) {
    auto* adev = reinterpret_cast<struct pchm30_audio_device*>(dev);
    auto* out = static_cast<struct pchm30_stream_out*>(calloc(1, sizeof(struct pchm30_stream_out)));
    if (!out) return -ENOMEM;

    pthread_mutex_init(&out->lock, nullptr);
    pthread_mutex_init(&out->pos_lock, nullptr);
    out->adev = adev;
    out->standby = true;
    out->devices = (devices != AUDIO_DEVICE_NONE) ? devices : AUDIO_DEVICE_OUT_SPEAKER;
    out->flags = flags;
    out->period_size = (flags & AUDIO_OUTPUT_FLAG_DEEP_BUFFER) ? kDeepOutPeriodSize : kPrimaryOutPeriodSize;
    out->period_count = kOutPeriodCount;
    out->sample_rate = kDefaultRate;
    out->channel_mask = AUDIO_CHANNEL_OUT_STEREO;
    out->channels = 2;
    out->format = AUDIO_FORMAT_PCM_16_BIT;

    if (config) {
        config->sample_rate = out->sample_rate;
        config->channel_mask = out->channel_mask;
        config->format = out->format;
    }

    pthread_mutex_lock(&adev->lock);
    if ((flags & AUDIO_OUTPUT_FLAG_DEEP_BUFFER) && !adev->pcm_out_busy[1]) {
        out->pcm_device = 1;
        adev->pcm_out_busy[1] = true;
    } else if (!adev->pcm_out_busy[0]) {
        out->pcm_device = 0;
        adev->pcm_out_busy[0] = true;
    } else if (!adev->pcm_out_busy[1]) {
        out->pcm_device = 1;
        adev->pcm_out_busy[1] = true;
    } else {
        out->pcm_device = 0;
    }
    pthread_mutex_unlock(&adev->lock);

    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = out_dump;
    out->stream.common.get_device = out_get_device;
    out->stream.common.set_device = out_set_device;
    out->stream.common.set_parameters = out_set_parameters;
    out->stream.common.get_parameters = out_get_parameters;
    out->stream.common.add_audio_effect = out_add_audio_effect;
    out->stream.common.remove_audio_effect = out_remove_audio_effect;

    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
    out->stream.get_presentation_position = out_get_presentation_position;
    out->stream.update_source_metadata = out_update_source_metadata;

    *stream_out = &out->stream;
    ALOGI("open_output_stream: dev=0x%x flags=0x%x -> pcmC0D%up",
          out->devices, flags, out->pcm_device);
    return 0;
}

static void adev_close_output_stream(struct audio_hw_device* dev,
                                     struct audio_stream_out* stream) {
    auto* adev = reinterpret_cast<struct pchm30_audio_device*>(dev);
    auto* out = reinterpret_cast<struct pchm30_stream_out*>(stream);
    if (!out) return;
    out_standby(&out->stream.common);
    pthread_mutex_lock(&adev->lock);
    if (out->pcm_device < 2) adev->pcm_out_busy[out->pcm_device] = false;
    pthread_mutex_unlock(&adev->lock);
    pthread_mutex_destroy(&out->pos_lock);
    pthread_mutex_destroy(&out->lock);
    free(out);
}

static int adev_open_input_stream(struct audio_hw_device* dev,
                                  audio_io_handle_t,
                                  audio_devices_t devices,
                                  struct audio_config* config,
                                  struct audio_stream_in** stream_in,
                                  audio_input_flags_t,
                                  const char*,
                                  audio_source_t) {
    auto* adev = reinterpret_cast<struct pchm30_audio_device*>(dev);
    auto* in = static_cast<struct pchm30_stream_in*>(calloc(1, sizeof(struct pchm30_stream_in)));
    if (!in) return -ENOMEM;

    pthread_mutex_init(&in->lock, nullptr);
    in->adev = adev;
    in->standby = true;
    in->pcm_device = 2; // MultiMedia3 -> TX_CODEC_DMA_TX_3
    in->devices = (devices != AUDIO_DEVICE_NONE) ? devices : AUDIO_DEVICE_IN_BUILTIN_MIC;
    in->sample_rate = (config && (config->sample_rate == 16000 || config->sample_rate == 48000))
                          ? config->sample_rate
                          : kDefaultRate;
    in->channel_mask = (config && config->channel_mask == AUDIO_CHANNEL_IN_STEREO)
                           ? AUDIO_CHANNEL_IN_STEREO
                           : AUDIO_CHANNEL_IN_MONO;
    in->channels = (in->channel_mask == AUDIO_CHANNEL_IN_STEREO) ? 2 : 1;
    in->format = AUDIO_FORMAT_PCM_16_BIT;

    if (config) {
        config->sample_rate = in->sample_rate;
        config->channel_mask = in->channel_mask;
        config->format = in->format;
    }

    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = in_dump;
    in->stream.common.get_device = in_get_device;
    in->stream.common.set_device = in_set_device;
    in->stream.common.set_parameters = in_set_parameters;
    in->stream.common.get_parameters = in_get_parameters;
    in->stream.common.add_audio_effect = in_add_audio_effect;
    in->stream.common.remove_audio_effect = in_remove_audio_effect;

    in->stream.set_gain = in_set_gain;
    in->stream.read = in_read;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;
    in->stream.get_capture_position = in_get_capture_position;
    in->stream.update_sink_metadata = in_update_sink_metadata;

    *stream_in = &in->stream;
    ALOGI("open_input_stream: dev=0x%x rate=%u ch=%u -> pcmC0D%uc",
          in->devices, in->sample_rate, in->channels, in->pcm_device);
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device*,
                                    struct audio_stream_in* stream) {
    auto* in = reinterpret_cast<struct pchm30_stream_in*>(stream);
    if (!in) return;
    in_standby(&in->stream.common);
    pthread_mutex_destroy(&in->lock);
    free(in);
}

static int adev_dump(const struct audio_hw_device*, int) { return 0; }

static int adev_create_audio_patch(struct audio_hw_device* dev,
                                   unsigned int num_sources,
                                   const struct audio_port_config* sources,
                                   unsigned int num_sinks,
                                   const struct audio_port_config* sinks,
                                   audio_patch_handle_t* handle) {
    auto* adev = reinterpret_cast<struct pchm30_audio_device*>(dev);
    if (!handle) return -EINVAL;
    pthread_mutex_lock(&adev->lock);
    audio_devices_t out_devs = AUDIO_DEVICE_NONE;
    for (unsigned int i = 0; i < num_sinks && sinks; ++i) {
        if (sinks[i].type == AUDIO_PORT_TYPE_DEVICE &&
            sinks[i].role == AUDIO_PORT_ROLE_SINK) {
            out_devs = static_cast<audio_devices_t>(out_devs | sinks[i].ext.device.type);
        }
    }
    if (out_devs != AUDIO_DEVICE_NONE && out_devs != adev->out_device) {
        adev->out_device = out_devs;
        if (adev->active_out_mask != 0) {
            apply_out_route_locked(adev, adev->out_device, true);
            adev->route_active = true;
        }
    }
    for (unsigned int i = 0; i < num_sources && sources; ++i) {
        if (sources[i].type == AUDIO_PORT_TYPE_DEVICE &&
            sources[i].role == AUDIO_PORT_ROLE_SOURCE) {
            adev->in_device = sources[i].ext.device.type;
        }
    }
    if (*handle == AUDIO_PATCH_HANDLE_NONE) {
        if (adev->next_patch_handle <= 0) adev->next_patch_handle = 1;
        *handle = adev->next_patch_handle++;
    }
    ALOGI("create_audio_patch: handle=%d out_dev=0x%x in_dev=0x%x",
          *handle, adev->out_device, adev->in_device);
    pthread_mutex_unlock(&adev->lock);
    return 0;
}

static int adev_release_audio_patch(struct audio_hw_device*, audio_patch_handle_t) { return 0; }
static int adev_get_audio_port(struct audio_hw_device*, struct audio_port*) { return 0; }
static int adev_set_audio_port_config(struct audio_hw_device*, const struct audio_port_config*) { return 0; }
static int adev_get_microphones(const struct audio_hw_device*,
                                struct audio_microphone_characteristic_t*,
                                size_t*) { return -ENOSYS; }
static int adev_add_device_effect(struct audio_hw_device*, audio_port_handle_t, effect_handle_t) { return 0; }
static int adev_remove_device_effect(struct audio_hw_device*, audio_port_handle_t, effect_handle_t) { return 0; }

static int adev_close(hw_device_t* device) {
    auto* adev = reinterpret_cast<struct pchm30_audio_device*>(device);
    if (!adev) return 0;
    pthread_mutex_lock(&adev->lock);
    if (adev->mixer) {
        mixer_close(adev->mixer);
        adev->mixer = nullptr;
    }
    pthread_mutex_unlock(&adev->lock);
    pthread_mutex_destroy(&adev->lock);
    free(adev);
    return 0;
}

static int adev_open(const hw_module_t* module, const char* name, hw_device_t** device) {
    if (!name || strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0) return -EINVAL;
    auto* adev = static_cast<struct pchm30_audio_device*>(calloc(1, sizeof(struct pchm30_audio_device)));
    if (!adev) return -ENOMEM;

    pthread_mutex_init(&adev->lock, nullptr);
    adev->mode = AUDIO_MODE_NORMAL;
    adev->out_device = AUDIO_DEVICE_OUT_SPEAKER;
    adev->in_device = AUDIO_DEVICE_IN_BUILTIN_MIC;
    adev->mixer = mixer_open(kCardId);

    adev->hw_dev.common.tag = HARDWARE_DEVICE_TAG;
    adev->hw_dev.common.version = AUDIO_DEVICE_API_VERSION_3_0;
    adev->hw_dev.common.module = const_cast<struct hw_module_t*>(module);
    adev->hw_dev.common.close = adev_close;

    adev->hw_dev.init_check = adev_init_check;
    adev->hw_dev.set_voice_volume = adev_set_voice_volume;
    adev->hw_dev.set_master_volume = adev_set_master_volume;
    adev->hw_dev.get_master_volume = adev_get_master_volume;
    adev->hw_dev.set_master_mute = adev_set_master_mute;
    adev->hw_dev.get_master_mute = adev_get_master_mute;
    adev->hw_dev.set_mode = adev_set_mode;
    adev->hw_dev.set_mic_mute = adev_set_mic_mute;
    adev->hw_dev.get_mic_mute = adev_get_mic_mute;
    adev->hw_dev.set_parameters = adev_set_parameters;
    adev->hw_dev.get_parameters = adev_get_parameters;
    adev->hw_dev.get_input_buffer_size = adev_get_input_buffer_size;
    adev->hw_dev.open_output_stream = adev_open_output_stream;
    adev->hw_dev.close_output_stream = adev_close_output_stream;
    adev->hw_dev.open_input_stream = adev_open_input_stream;
    adev->hw_dev.close_input_stream = adev_close_input_stream;
    adev->hw_dev.get_microphones = adev_get_microphones;
    adev->hw_dev.dump = adev_dump;
    adev->hw_dev.create_audio_patch = adev_create_audio_patch;
    adev->hw_dev.release_audio_patch = adev_release_audio_patch;
    adev->hw_dev.get_audio_port = adev_get_audio_port;
    adev->hw_dev.set_audio_port_config = adev_set_audio_port_config;
    adev->hw_dev.add_device_effect = adev_add_device_effect;
    adev->hw_dev.remove_device_effect = adev_remove_device_effect;

    *device = &adev->hw_dev.common;
    ALOGI("OPPO A11x PCHM30 Linux 6.12 Audio HAL initialized (mixer=%s)",
          adev->mixer ? "OK" : "deferred");
    return 0;
}

static struct hw_module_methods_t g_hal_module_methods = {
    .open = adev_open,
};

extern "C" {
struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "PCHM30 Mainline 6.12 Audio HAL",
        .author = "PCHM30 Mainline Project",
        .methods = &g_hal_module_methods,
        .dso = nullptr,
        .reserved = {0},
    },
};
}
