#include "harmonia_spectrum.h"

#include <math.h>
#include <string.h>

#include "esp_attr.h"

/* 时域环形区只由音频任务写；镜像区由发布序列号保护，UI 侧只读。 */
static float s_ring[HARMONIA_SPEC_FFT_N];
static uint32_t s_write_pos;
static float s_snapshot[HARMONIA_SPEC_FFT_N];
static volatile uint32_t s_publish_seq;
static volatile uint32_t s_sample_epoch;

/*
 * 频域工作区只由 UI 消费方使用：放 PSRAM 的 ext BSS，不占内部 RAM，也不压
 * 12KB LVGL 任务栈。音频热路径（s_ring 发布）不会访问这些数组；flash 缓存
 * 冻结期间 LVGL 任务不会运行，因此没有跨缓存冻结的访问风险。
 */
static EXT_RAM_BSS_ATTR float s_fft_re[HARMONIA_SPEC_FFT_N];
static EXT_RAM_BSS_ATTR float s_fft_im[HARMONIA_SPEC_FFT_N];
static EXT_RAM_BSS_ATTR float s_window[HARMONIA_SPEC_FFT_N];
static EXT_RAM_BSS_ATTR float s_cos[HARMONIA_SPEC_FFT_N / 2u];
static EXT_RAM_BSS_ATTR float s_sin[HARMONIA_SPEC_FFT_N / 2u];
static bool s_table_ready;

/* 26 段覆盖人耳可闻的主要音乐频段：40Hz..16kHz 对数等分。 */
#define SPEC_FREQ_LO_HZ     40.0f
#define SPEC_FREQ_HI_HZ     16000.0f
/* 满幅单频正弦（幅度 1.0）为 0dBFS；把 -54..-6dB 映射到柱高 0..100。 */
#define SPEC_DB_FLOOR       (-54.0f)
#define SPEC_DB_CEIL        (-6.0f)

static void spectrum_init_tables(void)
{
    if (s_table_ready) {
        return;
    }
    const float two_pi = 6.28318530717958647692f;
    for (uint32_t i = 0; i < HARMONIA_SPEC_FFT_N; ++i) {
        /* Hann 窗抑制旁瓣，避免大音量低频把相邻柱整体抬高。 */
        s_window[i] = 0.5f - 0.5f * cosf(two_pi * (float)i / (float)(HARMONIA_SPEC_FFT_N - 1u));
    }
    for (uint32_t i = 0; i < HARMONIA_SPEC_FFT_N / 2u; ++i) {
        float angle = two_pi * (float)i / (float)HARMONIA_SPEC_FFT_N;
        s_cos[i] = cosf(angle);
        s_sin[i] = sinf(angle);
    }
    s_table_ready = true;
}

void harmonia_spectrum_reset(void)
{
    memset(s_ring, 0, sizeof(s_ring));
    memset(s_snapshot, 0, sizeof(s_snapshot));
    s_write_pos = 0;
    s_sample_epoch = 0;
    s_publish_seq = 0;
}

void harmonia_spectrum_push_pcm(const float *interleaved, size_t frames)
{
    if (interleaved == NULL || frames == 0) {
        return;
    }
    /* 只存单声道混合样本，最近的 512 帧足够做一次约 10~12ms 的频域观察。 */
    uint32_t pos = s_write_pos;
    for (size_t i = 0; i < frames; ++i) {
        float mono = 0.5f * (interleaved[i * 2u] + interleaved[i * 2u + 1u]);
        s_ring[(pos + 1u) & (HARMONIA_SPEC_FFT_N - 1u)] = mono;
        pos++;
    }
    s_write_pos = pos;

    /* 奇数序列号表示镜像正在更新，最多阻塞 UI 的一个 33ms 定时器周期。 */
    uint32_t seq = s_publish_seq;
    __atomic_store_n(&s_publish_seq, seq + 1u, __ATOMIC_RELEASE);
    uint32_t start = pos + 1u - HARMONIA_SPEC_FFT_N;
    uint32_t head = start & (HARMONIA_SPEC_FFT_N - 1u);
    uint32_t first = HARMONIA_SPEC_FFT_N - head;
    memcpy(s_snapshot, &s_ring[head], first * sizeof(float));
    memcpy(&s_snapshot[first], s_ring, (HARMONIA_SPEC_FFT_N - first) * sizeof(float));
    __atomic_store_n(&s_sample_epoch, pos, __ATOMIC_RELAXED);
    __atomic_store_n(&s_publish_seq, seq + 2u, __ATOMIC_RELEASE);
}

bool harmonia_spectrum_copy(float out[HARMONIA_SPEC_FFT_N], uint32_t *epoch_out)
{
    if (out == NULL) {
        return false;
    }
    /* 一次发布期间连续读两遍：只有前后序列号一致且为偶数才采用。 */
    for (int attempt = 0; attempt < 2; ++attempt) {
        uint32_t before = __atomic_load_n(&s_publish_seq, __ATOMIC_ACQUIRE);
        if ((before & 1u) != 0u) {
            continue;
        }
        memcpy(out, s_snapshot, sizeof(s_snapshot));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t after = __atomic_load_n(&s_publish_seq, __ATOMIC_ACQUIRE);
        if (before == after) {
            if (epoch_out != NULL) {
                *epoch_out = __atomic_load_n(&s_sample_epoch, __ATOMIC_RELAXED);
            }
            return true;
        }
    }
    return false;
}

static void spectrum_fft_512(void)
{
    /* 迭代基 2 FFT，原位计算；N=512 固定，编译器会把循环尽量展开。 */
    for (uint32_t i = 1u, j = 0u; i < HARMONIA_SPEC_FFT_N; ++i) {
        uint32_t bit = HARMONIA_SPEC_FFT_N >> 1u;
        for (; (j & bit) != 0u; bit >>= 1u) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float tr = s_fft_re[i];
            float ti = s_fft_im[i];
            s_fft_re[i] = s_fft_re[j];
            s_fft_im[i] = s_fft_im[j];
            s_fft_re[j] = tr;
            s_fft_im[j] = ti;
        }
    }
    for (uint32_t len = 2u; len <= HARMONIA_SPEC_FFT_N; len <<= 1u) {
        uint32_t half = len >> 1u;
        uint32_t step = HARMONIA_SPEC_FFT_N / len;
        for (uint32_t k = 0; k < half; ++k) {
            float wr = s_cos[k * step];
            float wi = -s_sin[k * step];
            for (uint32_t i = k; i < HARMONIA_SPEC_FFT_N; i += len) {
                uint32_t j = i + half;
                float tr = s_fft_re[j] * wr - s_fft_im[j] * wi;
                float ti = s_fft_re[j] * wi + s_fft_im[j] * wr;
                s_fft_re[j] = s_fft_re[i] - tr;
                s_fft_im[j] = s_fft_im[i] - ti;
                s_fft_re[i] += tr;
                s_fft_im[i] += ti;
            }
        }
    }
}

void harmonia_spectrum_analyze(const float samples[HARMONIA_SPEC_FFT_N],
                               uint32_t sample_rate,
                               uint8_t out[HARMONIA_SPEC_BARS])
{
    if (samples == NULL || out == NULL) {
        return;
    }
    if (sample_rate < 8000u || sample_rate > 384000u) {
        sample_rate = 48000u;
    }
    spectrum_init_tables();
    for (uint32_t i = 0; i < HARMONIA_SPEC_FFT_N; ++i) {
        s_fft_re[i] = samples[i] * s_window[i];
        s_fft_im[i] = 0.0f;
    }
    spectrum_fft_512();

    const float ratio = SPEC_FREQ_HI_HZ / SPEC_FREQ_LO_HZ;
    const uint32_t last_bin = HARMONIA_SPEC_FFT_N / 2u - 1u;
    for (uint32_t bar = 0; bar < HARMONIA_SPEC_BARS; ++bar) {
        float lo = SPEC_FREQ_LO_HZ * powf(ratio, (float)bar / (float)HARMONIA_SPEC_BARS);
        float hi = SPEC_FREQ_LO_HZ * powf(ratio, (float)(bar + 1u) / (float)HARMONIA_SPEC_BARS);
        int b0 = (int)floorf(lo * (float)HARMONIA_SPEC_FFT_N / (float)sample_rate);
        int b1 = (int)floorf(hi * (float)HARMONIA_SPEC_FFT_N / (float)sample_rate);
        if (b0 < 1) {
            b0 = 1;
        }
        if (b1 < b0) {
            b1 = b0;
        }
        if (b1 > (int)last_bin) {
            b1 = (int)last_bin;
        }
        float peak = 0.0f;
        for (int b = b0; b <= b1; ++b) {
            float re = s_fft_re[b];
            float im = s_fft_im[b];
            float mag = sqrtf(re * re + im * im);
            if (mag > peak) {
                peak = mag;
            }
        }
        /* Hann 窗下满幅正弦的峰值谱线为 N/4；乘 4/N 还原到 0dBFS=1.0。 */
        float amp = peak * (4.0f / (float)HARMONIA_SPEC_FFT_N);
        float db = (amp > 1e-7f) ? 20.0f * log10f(amp) : -140.0f;
        float level = (db - SPEC_DB_FLOOR) * 100.0f / (SPEC_DB_CEIL - SPEC_DB_FLOOR);
        if (level < 0.0f) {
            level = 0.0f;
        } else if (level > 100.0f) {
            level = 100.0f;
        }
        out[bar] = (uint8_t)(level + 0.5f);
    }
}
