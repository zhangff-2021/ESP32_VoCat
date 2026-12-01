/**
 * @file audio_in.c
 * @brief 音频采集服务 (P0 收音链路核心)
 *
 * 架构说明（唤醒词模式）：
 *  wake_word.c 的 feed_Task 持续读取 I²S DMA，detect_Task 将 AFE 输出写入 ring buffer。
 *  audio_in_start_from_ringbuf() 启动后从该 ring buffer 读取 PCM，
 *  自身不再初始化 I²S。
 *
 *  链路: (AFE) → ring buffer → Opus 编码 → WS JSON；VAD 仅记录活动状态。
 *
 *  采样: 16 kHz, 16-bit, mono
 *  VAD:  能量阈值 + 静音超时（由 wake_word 通过 AFE 提供统一 PCM 流）
 */

#include "audio_in.h"
#include "board_config.h"
#include "wake_word.h"
#include "ws_service.h"
#include "wifi_service.h"
#include "opus_codec.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include <stdatomic.h>

static const char *TAG = "audio_in";
/* 编码放到 core 0，优先级低于 AFE feed(5)；core 1 留给解码和 PCM 输出。
 * 不改变 AFE/Wi-Fi/lwIP 的绑定，避免全双工时编码、解码串在同一核心。 */
#define AUDIO_UPLOAD_CORE 0
#define AUDIO_UPLOAD_PRIORITY 4
#define AUDIO_SEND_FAILURE_LIMIT 5
#define AUDIO_SEND_FAILURE_WINDOW_MS 1000

/** 全局句柄（供 app_state.c 启动时使用） */
static audio_in_handle_t s_audio_handle = NULL;

/* ===========================================================================
 * 内部结构
 * ========================================================================= */

struct audio_in_impl {
    /* 配置 */
    audio_in_config_t        cfg;
    int                      frame_samples;  /* 每帧 sample 数 */

    /* AFE ring buffer（由 wake_word.c 提供） */
    RingbufHandle_t          ringbuf;

    /* VAD 状态机 */
    vad_state_t              vad_state;
    int16_t                 *vad_buf;       /* 仅注册整句回调时分配；实时上传不需要 */
    size_t                   vad_buf_cap;
    size_t                   vad_buf_len;
    int64_t                  speech_start_ms;
    int64_t                  last_speech_ms;

    /* 能量阈值滑动窗口 */
    int64_t                  energy_sum;    /* 8 帧均方值相加可能超过 int32_t */
    int32_t                  energy_count;
    int32_t                  energy_avg;

    /* Opus 编码器 */
    void                    *opus_enc;
    int16_t                  opus_pcm[320];
    size_t                   opus_samples;

    /* 连续上传由 AFE 的真实采样时钟驱动；每 320 个样本组成 20 ms Opus。 */
    int64_t                  stats_at;
    uint32_t                 stats_packets, encode_max_us, send_max_us;
    uint64_t                 encode_work_us, send_work_us; /* 含调度等待的累计墙钟时间 */
    uint32_t                 sent_end; /* h->lock 保护，成功发送后才推进 */
    uint32_t                 consecutive_send_failures;
    int64_t                  first_send_failure_ms;

    /* 任务 */
    TaskHandle_t             task_h;
    SemaphoreHandle_t        done_sem;
    SemaphoreHandle_t        paused_sem;
    atomic_bool              running;
    atomic_bool              paused;
    atomic_uint              pause_epoch;
    atomic_uint              pause_ack_epoch;
    uint32_t                 connection_generation;

    /* 回调 */
    audio_in_pcm_cb_t        pcm_cb;
    void                    *pcm_cb_arg;
    audio_in_utterance_cb_t  utt_cb;
    void                    *utt_cb_arg;

    /* 互斥 */
    SemaphoreHandle_t        lock;
};

/* ===========================================================================
 * 工具函数
 * ========================================================================= */

static int32_t calc_frame_energy(const int16_t *pcm, int samples)
{
    int64_t sum = 0;
    for (int i = 0; i < samples; i++) {
        int32_t s = pcm[i];
        sum += (int64_t)s * s;
    }
    return (int32_t)(sum / samples);  /* 均方值 */
}

static void vad_reset(audio_in_handle_t h)
{
    h->vad_buf_len     = 0;
    h->vad_state       = VAD_STATE_IDLE;
    h->speech_start_ms = 0;
    h->last_speech_ms  = 0;
    h->energy_sum      = 0;
    h->energy_count    = 0;
    h->energy_avg      = 0;
}

/* ===========================================================================
 * VAD 状态机
 * ========================================================================= */

static void process_vad_frame(audio_in_handle_t h, const int16_t *pcm,
                              size_t pcm_samples, uint32_t now_ms)
{
    int32_t energy = calc_frame_energy(pcm, pcm_samples);
    h->energy_sum += energy;
    h->energy_count++;

    /* 滑动平均 */
    if (h->energy_count >= 8) {
        h->energy_avg = h->energy_sum / h->energy_count;
        h->energy_sum  = 0;
        h->energy_count = 0;
    }

    bool is_speech = (h->energy_avg > h->cfg.vad_threshold);

    switch (h->vad_state) {
        case VAD_STATE_IDLE:
            if (is_speech) {
                h->vad_state       = VAD_STATE_SPEECH;
                h->speech_start_ms = now_ms;
                h->last_speech_ms  = now_ms;
                h->vad_buf_len     = 0;
                ESP_LOGD(TAG, "VAD: SPEECH start (energy=%ld)", (long)energy);

                /* 事件 */
                event_bus_publish(EV_AUDIO_SPEECH_START, NULL, 0);
            }
            break;

        case VAD_STATE_SPEECH:
            if (is_speech) {
                h->last_speech_ms = now_ms;
            }

            /* 累积 PCM */
            if (h->vad_buf != NULL && h->vad_buf_len + pcm_samples * 2 <= h->vad_buf_cap) {
                memcpy(h->vad_buf + h->vad_buf_len / 2,
                       pcm, pcm_samples * 2);
                h->vad_buf_len += pcm_samples * 2;
            }

            /* 静默超时 */
            if (!is_speech && (now_ms - h->last_speech_ms) >= h->cfg.silence_timeout_ms) {
                h->vad_state = VAD_STATE_SILENCE;
                ESP_LOGD(TAG, "VAD: silence timeout, len=%zu", h->vad_buf_len);
            }
            break;

        case VAD_STATE_SILENCE:
            /* 累积尾部 PCM */
            if (h->vad_buf != NULL && h->vad_buf_len + pcm_samples * 2 <= h->vad_buf_cap) {
                memcpy(h->vad_buf + h->vad_buf_len / 2, pcm, pcm_samples * 2);
                h->vad_buf_len += pcm_samples * 2;
            }
            break;
    }

    /* SPEECH/SILENCE → IDLE（发送句子） */
    if (h->vad_state == VAD_STATE_SILENCE) {
        int64_t speech_dur_ms = h->last_speech_ms - h->speech_start_ms;

        if (speech_dur_ms >= h->cfg.min_utterance_ms) {
            ESP_LOGD(TAG, "VAD: utterance done, dur=%lld ms", speech_dur_ms);

            /* 回调只借用缓存直到返回，无须再次复制整句。默认未注册回调，
             * 仍保留活动事件供空闲计时使用，不积累/复制任何整句 PCM。 */
            if (h->utt_cb && h->vad_buf_len)
                h->utt_cb(h->utt_cb_arg, h->vad_buf, h->vad_buf_len);

            event_bus_publish(EV_AUDIO_SPEECH_END, NULL, 0);
        }

        vad_reset(h);
    }
}

/* ===========================================================================
 * Opus 编码（每帧实时编码 + WS 发送）
 * ========================================================================= */

static void fail_audio_upload(audio_in_handle_t h, esp_err_t err)
{
    if (!h->running) return;
    ESP_LOGW(TAG, "Audio upload failed: %s; requesting recovery", esp_err_to_name(err));
    h->running = false;
    event_bus_publish(EV_AUDIO_UPLOAD_FAILED, (void *)(uintptr_t)h->connection_generation, 0);
}

static bool handle_audio_send_failure(audio_in_handle_t h, esp_err_t err)
{
    if (!h->running) return false;
    h->consecutive_send_failures++;
    int64_t now = esp_timer_get_time() / 1000;
    if (h->consecutive_send_failures == 1) h->first_send_failure_ms = now;
    if (h->consecutive_send_failures <= AUDIO_SEND_FAILURE_LIMIT &&
        now - h->first_send_failure_ms < AUDIO_SEND_FAILURE_WINDOW_MS) {
        ESP_LOGW(TAG, "Audio send failed; dropping frame (%s), consecutive=%u",
                 esp_err_to_name(err), h->consecutive_send_failures);
        return false;
    }
    ESP_LOGW(TAG, "Audio send failed too long: consecutive=%u, window=%lld ms",
             h->consecutive_send_failures,
             (long long)(now - h->first_send_failure_ms));
    fail_audio_upload(h, err);
    return true;
}

/* 暂停在拷贝下一批采样或发送前确认，保留半包。不得在持缓存锁/播放锁时等待。 */
static bool wait_upload_enabled(audio_in_handle_t h)
{
    while (h->running && atomic_load(&h->paused)) {
        /* 连续暂停可能在任务尚未离开旧暂停循环前再次请求；每次请求都单独
         * 确认，不能消费上一次信号后误认为本次网络发送已经结束。 */
        atomic_store(&h->pause_ack_epoch, atomic_load(&h->pause_epoch));
        xSemaphoreGive(h->paused_sem);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return h->running;
}

static void encode_and_send(audio_in_handle_t h, const int16_t *pcm, size_t pcm_samples,
                            uint32_t sample_start)
{
    if (h->opus_enc == NULL) {
        opus_enc_config_t cfg = {
            .sample_rate = OPUS_SAMPLE_RATE,
            .channels    = OPUS_CHANNELS,
            .complexity  = OPUS_COMPLEXITY,
            .bitrate     = ACOS_OPUS_BITRATE,
            .frame_ms    = 20,
        };
        h->opus_enc = opus_enc_create(&cfg);
        if (h->opus_enc == NULL) {
            ESP_LOGW(TAG, "opus encoder create failed");
            fail_audio_upload(h, ESP_ERR_NO_MEM);
            return;
        }
    }

    /* 按帧拼接，避免对每个采样执行原子查询。32 ms AFE 帧可能产生两包
     * 20 ms Opus，剩余采样留给下一次读取；不补静音、不重复发送。 */
    uint8_t opus_out[WS_OPUS_FRAME_MAX_BYTES];
    size_t consumed = 0;
    while (consumed < pcm_samples && h->running) {
        if (!wait_upload_enabled(h)) break;
        size_t count = 320 - h->opus_samples;
        if (count > pcm_samples - consumed) count = pcm_samples - consumed;
        memcpy(h->opus_pcm + h->opus_samples, pcm + consumed, count * sizeof(int16_t));
        h->opus_samples += count;
        consumed += count;
        if (h->opus_samples == 320) {
            int64_t encode_at = esp_timer_get_time();
            int opus_len = opus_enc_encode(h->opus_enc, h->opus_pcm, sizeof(h->opus_pcm), opus_out, sizeof(opus_out));
            uint32_t encode_us = (uint32_t)(esp_timer_get_time() - encode_at);
            h->encode_work_us += encode_us;
            if (encode_us > h->encode_max_us) h->encode_max_us = encode_us;
            if (opus_len > 0) {
                if (!wait_upload_enabled(h)) break;
                /* AFE 已按真实时间产出 PCM。取消第二套发送时钟，网络短暂阻塞
                 * 后及时消费有界 FIFO，避免额外等待把延迟累积成录音丢帧。 */
                int64_t sent_at = esp_timer_get_time();
                esp_err_t err = ws_service_send_opus_frame(opus_out, opus_len);
                uint32_t send_us = (uint32_t)(esp_timer_get_time() - sent_at);
                h->send_work_us += send_us;
                if (send_us > h->send_max_us) h->send_max_us = send_us;
                if (err == ESP_OK) {
                    ++h->stats_packets;
                    if (h->consecutive_send_failures) {
                        ESP_LOGI(TAG, "Audio upload recovered after %u dropped frames",
                                 h->consecutive_send_failures);
                        h->consecutive_send_failures = 0;
                        h->first_send_failure_ms = 0;
                    }
                    xSemaphoreTake(h->lock, portMAX_DELAY);
                    h->sent_end = sample_start + consumed;
                    xSemaphoreGive(h->lock);
                }
                else handle_audio_send_failure(h, err);
            } else {
                /* 编码失败交给主任务恢复，不能静默跳过一句话中的采样。 */
                ESP_LOGW(TAG, "Opus encode failed: %d", opus_len);
                fail_audio_upload(h, ESP_FAIL);
            }
            h->opus_samples = 0;
        }
    }
}

/* 每 5 秒在上传任务中采样；耗时是包含抢占的墙钟时间，不是纯 CPU 时间。 */
static void log_upload_stats(audio_in_handle_t h)
{
    int64_t now = esp_timer_get_time();
    if (now - h->stats_at < 5000000) return;
    wake_word_audio_progress_t progress;
    wake_word_get_audio_progress(&progress);
    ESP_LOGI(TAG, "Upload stats: window_ms=%lu packets=%lu audio_ms=%lu fifo_ms=%lu "
             "encode_max_us=%lu send_max_us=%lu encode_work_ms=%lu send_work_ms=%lu",
             (unsigned long)((now - h->stats_at) / 1000), (unsigned long)h->stats_packets,
             (unsigned long)(h->stats_packets * 20),
             (unsigned long)((uint32_t)(progress.written_end - progress.read_end) / 16),
             (unsigned long)h->encode_max_us, (unsigned long)h->send_max_us,
             (unsigned long)(h->encode_work_us / 1000),
             (unsigned long)(h->send_work_us / 1000));
    h->stats_at = now;
    h->stats_packets = h->encode_max_us = h->send_max_us = 0;
    h->encode_work_us = h->send_work_us = 0;
}

/* ===========================================================================
 * ring buffer 读取任务
 * ========================================================================= */

static void audio_in_task(void *param)
{
    audio_in_handle_t h = (audio_in_handle_t)param;
    const size_t item_size = wake_word_get_chunksize() * sizeof(int16_t);
    int16_t *frame_buf = malloc(item_size);

    if (frame_buf == NULL) {
        ESP_LOGE(TAG, "frame_buf malloc failed");
        fail_audio_upload(h, ESP_ERR_NO_MEM);
        xSemaphoreGive(h->done_sem);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "audio_in task started (ringbuf, chunksize=%d, core %d)",
             wake_word_get_chunksize(), xPortGetCoreID());

    while (h->running) {
        if (!wait_upload_enabled(h)) break;
        uint32_t sample_end = 0;
        /* 与生产者共用短缓存锁，复制/归还和采样位置一起推进；网络发送在锁外。 */
        size_t item_size_out = wake_word_read_audio(frame_buf, item_size, &sample_end);
        if (!item_size_out) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (item_size_out > item_size) {
            fail_audio_upload(h, ESP_ERR_INVALID_SIZE);
            break;
        }

        size_t samples_read = item_size_out / sizeof(int16_t);
        uint32_t ts = (uint32_t)(esp_log_timestamp());

        /* PCM 回调 */
        if (h->pcm_cb) {
            h->pcm_cb(h->pcm_cb_arg, frame_buf, item_size_out, ts);
        }

        /* Opus 编码 + WS 发送（实时） */
        encode_and_send(h, frame_buf, samples_read, sample_end - samples_read);

        /* VAD */
        if (h->running) process_vad_frame(h, frame_buf, samples_read, ts);
        log_upload_stats(h);
        /* 积压追赶期间也让低优先级任务获得运行机会；每个 AFE 帧只让出一拍，
         * 不对每包 Opus 另加 20 ms 等待。空队列仍由上面的短等待节流。 */
        if (h->running) vTaskDelay(1);
    }

    free(frame_buf);
    ESP_LOGI(TAG, "audio_in task exited");
    /* 通知 audio_in_stop() 任务已退出；不能使用 xTaskNotifyGive(NULL)，
     * 因为该 IDF 配置下 NULL 不是有效的通知目标。 */
    xSemaphoreGive(h->done_sem);
    vTaskDelete(NULL);
}

/* ===========================================================================
 * 公共 API
 * ========================================================================= */

audio_in_config_t audio_in_default_config(void)
{
    return (audio_in_config_t){
        .sample_rate         = BSP_I2S_SAMPLE_RATE,
        .frame_ms            = 32,             /* 与 AFE 帧对齐 */
        .mic_gain_db         = 30,
        .vad_threshold       = 500,
        .silence_timeout_ms  = VAD_SILENCE_TIMEOUT_MS,
        .min_utterance_ms    = VAD_MIN_UTTERANCE_MS,
        .bus                 = NULL,
    };
}

audio_in_handle_t audio_in_create(const audio_in_config_t *cfg)
{
    audio_in_handle_t h = calloc(1, sizeof(struct audio_in_impl));
    if (h == NULL) return NULL;

    h->cfg = cfg ? *cfg : audio_in_default_config();
    h->frame_samples = h->cfg.sample_rate * h->cfg.frame_ms / 1000;

    /* 默认只有实时上传和活动检测，不申请 20 秒（640 KB）的整句缓存。 */

    h->lock = xSemaphoreCreateMutex();
    if (h->lock == NULL) {
        free(h->vad_buf);
        free(h);
        return NULL;
    }

    h->done_sem = xSemaphoreCreateBinary();
    h->paused_sem = xSemaphoreCreateBinary();
    if (h->done_sem == NULL || h->paused_sem == NULL) {
        if (h->done_sem) vSemaphoreDelete(h->done_sem);
        if (h->paused_sem) vSemaphoreDelete(h->paused_sem);
        vSemaphoreDelete(h->lock);
        free(h->vad_buf);
        free(h);
        return NULL;
    }

    ESP_LOGI(TAG, "audio_in created (no I²S — uses AFE ring buffer), "
             "frame_samples=%d, vad_threshold=%d",
             h->frame_samples, h->cfg.vad_threshold);
    s_audio_handle = h;
    return h;
}

void audio_in_destroy(audio_in_handle_t h)
{
    if (h == NULL) return;
    if (audio_in_stop(h) != ESP_OK) return;

    if (h->opus_enc) {
        opus_enc_destroy(h->opus_enc);
        h->opus_enc = NULL;
    }

    free(h->vad_buf);
    vSemaphoreDelete(h->done_sem);
    vSemaphoreDelete(h->paused_sem);
    vSemaphoreDelete(h->lock);
    if (s_audio_handle == h) s_audio_handle = NULL;
    free(h);
}

audio_in_handle_t audio_in_get_handle(void)
{
    return s_audio_handle;
}

esp_err_t audio_in_start_from_ringbuf(audio_in_handle_t h, RingbufHandle_t ringbuf)
{
    if (h == NULL) return ESP_ERR_INVALID_ARG;
    if (h->running) {
        atomic_store(&h->paused, false);
        return ESP_OK;
    }
    if (ringbuf == NULL) return ESP_ERR_INVALID_ARG;
    if (h->task_h) {
        esp_err_t err = audio_in_stop(h);
        if (err != ESP_OK) return err;
    }

    h->ringbuf = ringbuf;
    h->running = true;
    h->connection_generation = ws_service_generation();
    h->consecutive_send_failures = 0;
    h->first_send_failure_ms = 0;
    h->opus_samples = 0;
    atomic_store(&h->paused, false);
    wake_word_audio_progress_t progress;
    wake_word_get_audio_progress(&progress);
    xSemaphoreTake(h->lock, portMAX_DELAY);
    h->sent_end = progress.read_end;
    xSemaphoreGive(h->lock);
    h->stats_at = esp_timer_get_time();
    h->stats_packets = h->encode_max_us = h->send_max_us = 0;
    h->encode_work_us = h->send_work_us = 0;
    /* 清除上一次任务的完成信号，再创建新任务。 */
    xSemaphoreTake(h->done_sem, 0);

    /* VAD 状态复位 */
    vad_reset(h);
    /* 20 ms 连续上行不等待 Wi-Fi modem sleep。由 Wi-Fi 服务保管模式，
     * 失败只告警；结束/创建任务失败后恢复省电，监听与播放切换不反复切换。 */
    (void)wifi_service_set_audio_active(true);

    BaseType_t ret = xTaskCreatePinnedToCore(
        audio_in_task, "audio_in",
        TASK_STACK_AUDIO_IN,
        h, AUDIO_UPLOAD_PRIORITY, &h->task_h, AUDIO_UPLOAD_CORE);
    if (ret != pdPASS) {
        h->running = false;
        h->task_h = NULL;
        (void)wifi_service_set_audio_active(false);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t audio_in_pause(audio_in_handle_t h)
{
    if (!h) return ESP_ERR_INVALID_ARG;
    if (!h->running) return ESP_OK;
    xSemaphoreTake(h->paused_sem, 0);
    unsigned epoch = atomic_fetch_add(&h->pause_epoch, 1) + 1;
    atomic_store(&h->paused, true);
    int64_t deadline = esp_timer_get_time() + 2000000;
    while (h->running && atomic_load(&h->pause_ack_epoch) != epoch) {
        int64_t left_ms = (deadline - esp_timer_get_time()) / 1000;
        if (left_ms <= 0) return ESP_ERR_TIMEOUT;
        xSemaphoreTake(h->paused_sem, pdMS_TO_TICKS((uint32_t)left_ms));
    }
    return ESP_OK;
}

uint32_t audio_in_get_last_voice_ms(audio_in_handle_t h)
{
    if (!h || !h->running) return 0;
    wake_word_audio_progress_t progress;
    wake_word_get_audio_progress(&progress);
    return progress.last_voice_ms;
}

void audio_in_get_upload_status(audio_in_handle_t h, audio_in_upload_status_t *status)
{
    if (!status) return;
    memset(status, 0, sizeof(*status));
    if (!h) return;
    wake_word_audio_progress_t progress;
    wake_word_get_audio_progress(&progress);
    status->speech_end = progress.speech_end;
    status->running = h->running;
    xSemaphoreTake(h->lock, portMAX_DELAY);
    status->sent_end = h->sent_end;
    xSemaphoreGive(h->lock);
}

esp_err_t audio_in_stop(audio_in_handle_t h)
{
    if (h == NULL) return ESP_ERR_INVALID_ARG;

    h->running = false;
    if (h->task_h) {
        /* 暂停/空队列每 10 ms 检查退出；正在发送的包由 WS 的有界超时约束。 */
        if (xSemaphoreTake(h->done_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
            ESP_LOGW(TAG, "audio_in task did not exit within timeout");
            /* The task still owns the encoder. Never free/reuse it early. */
            return ESP_ERR_TIMEOUT;
        }
        h->task_h = NULL;
    }

    /* 停止 Opus 编码器 */
    if (h->opus_enc) {
        opus_enc_destroy(h->opus_enc);
        h->opus_enc = NULL;
    }

    h->opus_samples = 0;

    /* 任务确实退出后才恢复省电；stop 超时则保持性能模式供后续恢复。 */
    (void)wifi_service_set_audio_active(false);
    ESP_LOGI(TAG, "audio_in stopped");
    return ESP_OK;
}

esp_err_t audio_in_register_pcm_cb(audio_in_handle_t h,
                                   audio_in_pcm_cb_t cb, void *user_data)
{
    if (h == NULL) return ESP_ERR_INVALID_ARG;
    h->pcm_cb     = cb;
    h->pcm_cb_arg = user_data;
    return ESP_OK;
}

esp_err_t audio_in_register_utterance_cb(audio_in_handle_t h,
                                         audio_in_utterance_cb_t cb,
                                         void *user_data)
{
    if (h == NULL) return ESP_ERR_INVALID_ARG;
    /* 与 start/stop 一样由主任务串行调用，只在任务完全停止后调整所有权。 */
    if (h->running || h->task_h) return ESP_ERR_INVALID_STATE;
    if (cb && !h->vad_buf) {
        size_t capacity = (size_t)h->cfg.sample_rate * 20 * sizeof(int16_t);
        h->vad_buf = heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!h->vad_buf) return ESP_ERR_NO_MEM;
        h->vad_buf_cap = capacity;
    } else if (!cb) {
        free(h->vad_buf);
        h->vad_buf = NULL;
        h->vad_buf_cap = 0;
    }
    vad_reset(h);
    h->utt_cb     = cb;
    h->utt_cb_arg = user_data;
    return ESP_OK;
}

vad_state_t audio_in_get_vad_state(audio_in_handle_t h)
{
    if (h == NULL) return VAD_STATE_IDLE;
    return h->vad_state;
}

uint32_t audio_in_get_stack_hiwat(audio_in_handle_t h)
{
    if (h == NULL || h->task_h == NULL) return 0;
    return uxTaskGetStackHighWaterMark(h->task_h);
}
