/**
 * @file app_main.c
 * @brief YMOS VoCat 入口 — FreeRTOS 任务编排与事件分发中枢
 *
 * ══════════════════════════════════════════════════════════════════════════════
 * 系统架构
 * ══════════════════════════════════════════════════════════════════════════════
 * P0 收音链路：MIC(ES7210) → I²S DMA → AFE(WakeNet VAD) → RingBuffer
 *              → audio_in(连续上传) → Opus编码 → WS JSON帧 → 平台
 *
 * P1放音链路：ACOS WS(Opus) → Opus解码 → ES8311 DAC → 功放 → 扬声器
 *              与上行并行运行，平台决定输出内容及打断
 *
 * 依赖：ESP-IDF v6.1 + esp-sr
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_flash.h"
#include "esp_psram.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_netif_types.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "board_config.h"
#include "board_service.h"
#include "event_bus.h"
#include "app_state.h"
#include "session_policy.h"
#include "wifi_service.h"
#include "cfg_service.h"
#include "device_handshake_service.h"
#include "device_mqtt_service.h"
#include "device_ota.h"
#include "log_service.h"
#include "led_service.h"
#include "audio_out.h"
#include "ws_service.h"
#include "proto_service.h"
#include "audio_in.h"
#include "wake_word.h"
#include "wake_model_sync.h"
#include "provisioning_service.h"
#include "button_service.h"
#include "button_policy.h"
#include "ui_service.h"
#include "ui_policy.h"
#include "display_service.h"

static const char *TAG = "app_main";

static bool wake_feed_allowed(void *user_data);

/* ── 内部任务 & 队列 ────────────────────────────────────────── */

static event_bus_t s_bus;
static led_service_t s_led;
static int s_saved_volume;
static int64_t s_volume_save_at_ms;
static int s_brightness, s_saved_brightness;
static int64_t s_brightness_save_at_ms;
static bool s_ui_ready;

#define MAIN_TASK_PRIORITY   5
#define MAIN_TASK_STACK     10240

/* ── 系统初始化 ─────────────────────────────────────────────── */

static esp_err_t system_init(void)
{
    ESP_LOGI(TAG, "=== YMOS VoCat v1.2 starting (ESP-IDF v6.1, touchscreen, device MQTT) ===");

    esp_err_t wake_sync_err = wake_model_sync_from_app();
    if (wake_sync_err != ESP_OK)
        ESP_LOGE(TAG, "Wake model sync failed: %s", esp_err_to_name(wake_sync_err));

#if CONFIG_SPIRAM
    if (esp_psram_get_size() > 0) {
        ESP_LOGI(TAG, "PSRAM size: %zu MB", esp_psram_get_size() / 1024 / 1024);
    }
#endif

    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(cfg_service_init());
    ESP_ERROR_CHECK(app_state_init(s_bus));
    /* wifi_service_init owns netif and default event loop creation. */
    ESP_ERROR_CHECK(wifi_service_init());
    ESP_LOGI(TAG, "Wi-Fi service ready");

    ESP_ERROR_CHECK(board_service_init());
    s_led = led_service_init();
    if (s_led == NULL) {
        ESP_LOGE(TAG, "LED service init failed");
        return ESP_FAIL;
    }

    ESP_ERROR_CHECK(audio_out_init(ES8311_I2C_ADDR));
    int volume = cfg_service_get_int(CFG_KEY_VOLUME, AUDIO_OUT_DEFAULT_VOLUME);
    if (volume < 0 || volume > 100) volume = AUDIO_OUT_DEFAULT_VOLUME;
    ESP_ERROR_CHECK(audio_out_set_volume(volume));
    s_saved_volume = volume;
    ESP_LOGI(TAG, "Audio output ready (volume=%d)", volume);

    ESP_ERROR_CHECK(ws_service_init());
    ESP_ERROR_CHECK(provisioning_service_init(s_bus));
    wake_word_set_feed_gate(wake_feed_allowed, NULL);
    audio_in_config_t input_config = audio_in_default_config();
    input_config.bus = s_bus;
    if (!audio_in_create(&input_config)) return ESP_ERR_NO_MEM;
    ESP_ERROR_CHECK(wake_word_init());
    ESP_LOGI(TAG, "WebSocket service ready");
    esp_err_t button_err = button_service_init();
    if (button_err != ESP_OK) {
        ESP_LOGW(TAG, "Buttons unavailable: %s", esp_err_to_name(button_err));
    }

    /* 音频先取得所需资源；UI 失败降级为语音和 BOOT，不反复重启设备。 */
    s_brightness = ui_brightness_restore(cfg_service_get_int(CFG_KEY_BRIGHTNESS, UI_BRIGHTNESS_DEFAULT));
    s_saved_brightness = s_brightness;
    esp_err_t ui_err = ui_service_init();
    s_ui_ready = ui_err == ESP_OK;
    if (s_ui_ready) {
        ui_err = display_service_set_brightness(s_brightness);
        if (ui_err != ESP_OK) ESP_LOGW(TAG, "Backlight failed: %s", esp_err_to_name(ui_err));
    } else ESP_LOGW(TAG, "Display unavailable: %s; voice and BOOT remain active", esp_err_to_name(ui_err));

    return ESP_OK;
}

/* ── 事件分发 ──────────────────────────────────────────────── */

/* Only this task changes session state or starts/stops the WS client. */
static bool conversation_active;
/* 主任务拥有。结束对话/进入配网先清除此意图，迟到的错误不得重新拉起会话。 */
static bool session_requested;
/* 只持有建连时的任务通知；鉴权后交还 MQTT，不跟踪播报结果。 */
static device_mqtt_delivery_t *reminder_task;
static uint32_t session_started_ms;
/* 每次主动唤醒最多因鉴权失败重新握手一次；普通网络恢复不消耗该次数。 */
static bool voice_auth_refresh_used, awaiting_voice_auth, waiting_for_credentials;
static int64_t retry_at_ms, auth_deadline_ms;
static int64_t standby_retry_at_ms;
static int64_t resume_deadline_ms;
static bool cleanup_pending;
static int64_t cleanup_at_ms;
static bool d3_preconnect_ready;
static int64_t d3_preconnect_deadline_ms;
static char d3_preconnect_url[PROTO_WS_URL_MAX + 1];
static char d3_preconnect_token[PROTO_AUTH_TOKEN_MAX + 1];
static bool d3_retry_pending;
static bool mqtt_network_active;
static bool transfer_session_requested;

#define D3_PRECONNECT_DEFAULT_REFRESH_SEC 600u
#define D3_PRECONNECT_REFRESH_FLOOR_SEC 60u
#define D3_PRECONNECT_RETRY_MS 10000

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static bool wake_feed_allowed(void *user_data)
{
    (void)user_data;
    if (session_requested || conversation_active || cleanup_pending) {
        return true;
    }
    return d3_preconnect_ready && ws_service_get_state() == WS_STATE_PRECONNECTED;
}

static bool background_http_allowed(void)
{
    if (provisioning_service_is_active()) return false;
    if (conversation_active || cleanup_pending || reminder_task) return false;
    ws_conn_state_t state = ws_service_get_state();
    return state == WS_STATE_DISCONNECTED || state == WS_STATE_PRECONNECTED;
}

static void release_reminder(bool handled)
{
    if (!reminder_task) return;
    device_mqtt_service_release_tasks(reminder_task, handled);
    reminder_task = NULL;
}

static bool reminder_is_transfer_confirm(void)
{
    return reminder_task && reminder_task->kind == DEVICE_DELIVERY_TRANSFER_CONFIRM;
}

static bool prepare_transfer_once(void)
{
    if (!reminder_task) return false;
    if (reminder_task->kind == DEVICE_DELIVERY_TRANSFER_CONFIRM) {
        if (!reminder_task->request_id[0]) return false;
        esp_err_t prepared = ws_service_prepare_transfer_confirm(reminder_task->device_id,
                                                                 reminder_task->request_id);
        if (prepared != ESP_OK) {
            ESP_LOGW(TAG, "Transfer confirm auth preparation failed: %s", esp_err_to_name(prepared));
            return false;
        }
        transfer_session_requested = true;
        /* request_id 交给 WS 后焚毁本地副本；鉴权失败也不重放。 */
        reminder_task->request_id[0] = 0;
        return true;
    }
    if (!reminder_task->join_ticket[0]) return false;
    char ticket[DEVICE_TASK_TICKET_MAX + 1];
    snprintf(ticket, sizeof(ticket), "%s", reminder_task->join_ticket);
    esp_err_t prepared = ws_service_prepare_transfer(reminder_task->device_id, ticket);
    if (prepared == ESP_OK) {
        transfer_session_requested = true;
        /* 票据交给 WS 后焚毁本地副本；鉴权失败也不重放。 */
        reminder_task->join_ticket[0] = 0;
    } else {
        ESP_LOGW(TAG, "Transfer auth preparation failed: %s", esp_err_to_name(prepared));
        return false;
    }
    memset(ticket, 0, sizeof(ticket));
    return true;
}

static void prepare_reminder_once(void)
{
    if (!reminder_task || reminder_task->kind != DEVICE_DELIVERY_TASK || reminder_task->count == 0) return;
    const char *task_ids[DEVICE_TASK_QUEUE_SIZE];
    for (unsigned i = 0; i < reminder_task->count; ++i)
        task_ids[i] = reminder_task->task_ids[i];
    esp_err_t prepared = ws_service_prepare_reminder(reminder_task->device_id,
                                                     task_ids, reminder_task->count);
    if (prepared != ESP_OK)
        ESP_LOGW(TAG, "Reminder auth preparation failed: %s", esp_err_to_name(prepared));
}

/* 停止超时不能清 FIFO 或切采样基准；关闭 transport 后允许上传任务退出。 */
static void stop_session_audio(void)
{
    bool disconnect_now = ws_service_get_state() != WS_STATE_DISCONNECTED;
    (void)audio_in_stop(audio_in_get_handle());
    esp_err_t transport = disconnect_now ? ws_service_disconnect() : ESP_OK;
    esp_err_t input = app_state_back_to_wait_wake();
    cleanup_pending = transport != ESP_OK || input != ESP_OK;
    if (cleanup_pending) {
        cleanup_at_ms = now_ms() + 5000;
        app_state_set(APP_STATE_ERROR);
        ESP_LOGW(TAG, "Session cleanup pending: websocket=%s input=%s; retaining microphone FIFO",
                 esp_err_to_name(transport), esp_err_to_name(input));
        return;
    }
    cleanup_at_ms = 0;
    wake_word_set_pre_roll(false);
    wake_word_clear_audio_buffer();
}

static void end_conversation(const char *reason)
{
    device_mqtt_service_set_dispatch_allowed(false);
    /* 尚未关联到会话的任务保留；主动触屏取消由调用者先消费通知。 */
    release_reminder(false);
    session_requested = conversation_active = false;
    transfer_session_requested = false;
    d3_preconnect_ready = false;
    d3_preconnect_deadline_ms = 0;
    d3_preconnect_url[0] = 0;
    d3_preconnect_token[0] = 0;
    d3_retry_pending = false;
    voice_auth_refresh_used = awaiting_voice_auth = waiting_for_credentials = false;
    retry_at_ms = auth_deadline_ms = resume_deadline_ms = 0;
    standby_retry_at_ms = now_ms() + 1000;
    d3_retry_pending = false;
    /* WS 关闭即平台挂断；不发送额外结束或 cancel 帧。 */
    stop_session_audio();
    device_mqtt_service_on_conversation_state_changed();
    if (wifi_service_get_state() == WIFI_STATE_GOT_IP) led_set_waiting_wake();
    else led_set_wifi_err();
    ESP_LOGI(TAG, "Conversation ended: %s; cleanup_pending=%d", reason, cleanup_pending);
}

static void recover_session(const char *reason)
{
    if (!session_requested || provisioning_service_is_active()) return;
    if (ws_service_activation_active()) {
        ws_service_log_activation_phase("activation.fail");
        ws_service_activation_end();
    }
    ESP_LOGW(TAG, "Session recovery: %s", reason);
    if (!resume_deadline_ms) resume_deadline_ms = now_ms() + 60000;
    conversation_active = false;
    stop_session_audio();
    auth_deadline_ms = 0;
    awaiting_voice_auth = waiting_for_credentials = false;
    retry_at_ms = now_ms() + 5000;
    ESP_LOGW(TAG, "Reconnect scheduled in 5000 ms; session request retained");
    led_set_ws_err();
}

static void handle_voice_auth_failure(const char *reason)
{
    if (!session_requested) return;
    if (transfer_session_requested) {
        ESP_LOGE(TAG, "Transfer ticket rejected; dropping one-time transfer");
        end_conversation(reason);
        return;
    }
    if (!device_handshake_service_is_enabled() || voice_auth_refresh_used) {
        ESP_LOGE(TAG, "Voice authentication failed; automatic retries stopped (check gateway auth protocol)");
        end_conversation(reason);
        return;
    }
    voice_auth_refresh_used = true;
    recover_session(reason);
    if (device_handshake_service_renew_credentials())
        ESP_LOGW(TAG, "Voice authentication rejected; requesting fresh device token once");
    /* 若 HTTP 已因 401/403 等停止，下一次 prepare 会返回 BLOCKED，不能强行 refresh 解锁。 */
}

static void prepare_standby_websocket(void)
{
    if (device_ota_is_upgrading() && !device_ota_waiting_ack()) {
        if (ws_service_get_state() != WS_STATE_DISCONNECTED) {
            ESP_LOGI(TAG, "Pausing standby WebSocket during OTA to free internal RAM");
            (void)ws_service_disconnect();
            d3_preconnect_ready = false;
        }
        if (mqtt_network_active) {
            mqtt_network_active = false;
            device_mqtt_service_set_network_active(false);
            ESP_LOGI(TAG, "Pausing MQTT during OTA to free internal RAM");
        }
        return;
    }
    if (wifi_service_get_state() != WIFI_STATE_GOT_IP || provisioning_service_is_active() ||
        session_requested) return;
    if (d3_retry_pending) {
        if (!standby_retry_at_ms || now_ms() < standby_retry_at_ms) return;
        d3_retry_pending = false;
        standby_retry_at_ms = 0;
    }
    /* 只有 transport 完全停止后才能换凭据/建新连接。上一次失败刚刚释放时，
     * WS 组件可能还要再走一轮 DISCONNECTED 回调；这里交给 5s 退避处理。 */
    if (ws_service_get_state() != WS_STATE_DISCONNECTED) return;
    const device_handshake_response_t *configuration = NULL;
    if (device_handshake_service_prepare_websocket(&configuration) != DEVICE_WS_READY) return;
    if (!configuration) return;
    if (d3_preconnect_ready && ws_service_get_state() == WS_STATE_PRECONNECTED) {
        bool credentials_changed = !d3_preconnect_url[0] || !d3_preconnect_token[0] ||
                                   strcmp(d3_preconnect_url, configuration->websocket.url) ||
                                   strcmp(d3_preconnect_token, configuration->websocket.token);
        if (!credentials_changed) return;
        ESP_LOGI(TAG, "D3 preconnect credentials changed; rebuilding WebSocket");
        d3_preconnect_ready = false;
        d3_preconnect_deadline_ms = 0;
        d3_retry_pending = false;
        retry_at_ms = 0;
        auth_deadline_ms = 0;
        awaiting_voice_auth = false;
        (void)ws_service_disconnect();
        return;
    }
    esp_err_t err = ws_service_set_credentials(configuration->websocket.url,
                                               configuration->websocket.token);
    if (err == ESP_OK) {
        wifi_service_set_net_active(true);
        err = ws_service_connect();
        if (err != ESP_OK) wifi_service_set_net_active(false);
    }
    if (err == ESP_OK) {
        snprintf(d3_preconnect_url, sizeof(d3_preconnect_url), "%s", configuration->websocket.url);
        snprintf(d3_preconnect_token, sizeof(d3_preconnect_token), "%s", configuration->websocket.token);
        ESP_LOGI(TAG, "D3 standby WebSocket started; sending preconnect auth");
        standby_retry_at_ms = 0;
        d3_retry_pending = false;
    } else {
        ESP_LOGW(TAG, "D3 standby WebSocket preparation failed: %s", esp_err_to_name(err));
        standby_retry_at_ms = now_ms() + D3_PRECONNECT_RETRY_MS;
        d3_retry_pending = true;
    }
}

static void schedule_standby_preconnect_retry(const char *reason)
{
    if (session_requested || provisioning_service_is_active()) return;
    d3_preconnect_ready = false;
    d3_preconnect_deadline_ms = 0;
    d3_preconnect_url[0] = 0;
    d3_preconnect_token[0] = 0;
    retry_at_ms = now_ms() + D3_PRECONNECT_RETRY_MS;
    standby_retry_at_ms = retry_at_ms;
    d3_retry_pending = true;
    auth_deadline_ms = 0;
    awaiting_voice_auth = false;
    ESP_LOGW(TAG, "D3 preconnect %s; retry scheduled", reason);
    if (wifi_service_get_state() == WIFI_STATE_GOT_IP) {
        app_state_back_to_wait_wake();
        led_set_waiting_wake();
    }
}

static int64_t d3_preconnect_refresh_delay_ms(void)
{
    uint32_t expires = ws_service_get_preconnect_expires_in();
    if (!expires) expires = D3_PRECONNECT_DEFAULT_REFRESH_SEC;
    uint32_t margin = expires / 10;
    if (margin < D3_PRECONNECT_REFRESH_FLOOR_SEC) margin = D3_PRECONNECT_REFRESH_FLOOR_SEC;
    if (margin >= expires) margin = expires / 2;
    return (int64_t)(expires - margin) * 1000LL;
}

static void retry_voice_connection(int64_t now)
{
    if (!session_requested || cleanup_pending || !retry_at_ms || now < retry_at_ms ||
        wifi_service_get_state() != WIFI_STATE_GOT_IP || provisioning_service_is_active()) return;
    const device_handshake_response_t *configuration = NULL;
    device_ws_readiness_t readiness = device_handshake_service_prepare_websocket(&configuration);
    if (readiness == DEVICE_WS_BLOCKED) {
        if (transfer_session_requested) {
            ESP_LOGW(TAG, "Transfer dropped: device handshake blocked");
            end_conversation("transfer device handshake blocked");
            return;
        }
        end_conversation("device handshake blocked; check configuration/platform");
        return;
    }
    if (readiness == DEVICE_WS_WAITING) {
        if (!waiting_for_credentials) {
            waiting_for_credentials = true;
            ESP_LOGI(TAG, "Waiting for valid HTTP handshake credentials before WebSocket");
        }
        return; /* 只等待后台结果，不反复 stop，不占用音频/HTTP 工作任务。 */
    }
    waiting_for_credentials = false;
    if (reminder_is_transfer_confirm() && ws_service_get_state() != WS_STATE_PRECONNECTED) {
        ESP_LOGW(TAG, "Transfer confirm dropped: D3 preconnect unavailable");
        end_conversation("transfer confirm preconnect unavailable");
        return;
    }
    ws_service_activation_begin();
    if (ws_service_get_state() == WS_STATE_PRECONNECTED) {
        d3_preconnect_ready = false;
        d3_preconnect_deadline_ms = 0;
        d3_retry_pending = false;
        d3_preconnect_url[0] = 0;
        d3_preconnect_token[0] = 0;
        ESP_LOGI(TAG, "Activating D3 preconnected WebSocket; credentials=%s",
                 readiness == DEVICE_WS_READY ? "device handshake" : "legacy NVS (handshake disabled)");
        if (reminder_task && reminder_task->kind != DEVICE_DELIVERY_TASK) {
            if (!prepare_transfer_once()) {
                ESP_LOGW(TAG, "Transfer dropped: one-time auth preparation failed");
                end_conversation("transfer auth preparation failed");
                return;
            }
        } else {
            prepare_reminder_once();
        }
        esp_err_t activate = ws_service_activate_preconnect();
        if (activate == ESP_OK) {
            ws_service_log_activation_phase("activation.auth_sent");
            retry_at_ms = 0;
            awaiting_voice_auth = false;
            auth_deadline_ms = now_ms() + 20000;
            return;
        }
        ESP_LOGW(TAG, "D3 preconnect activation failed: %s; reconnecting",
                 esp_err_to_name(activate));
        if (transfer_session_requested) {
            ESP_LOGW(TAG, "Transfer dropped: preconnect activation failed");
            end_conversation("transfer preconnect activation failed");
            return;
        }
    }
    ESP_LOGI(TAG, "Connecting WebSocket; credentials=%s",
             readiness == DEVICE_WS_READY ? "device handshake" : "legacy NVS (handshake disabled)");
    /* 先停旧连接，再整组复制配置；下一次 poll 清除握手快照不会影响本连接。 */
    esp_err_t err = ws_service_disconnect();
    if (err == ESP_OK) err = ws_service_set_credentials(
        configuration ? configuration->websocket.url : NULL,
        configuration ? configuration->websocket.token : NULL);
    if (err == ESP_OK) {
        if (reminder_task && reminder_task->kind != DEVICE_DELIVERY_TASK) {
            if (!prepare_transfer_once()) {
                ESP_LOGW(TAG, "Transfer dropped: one-time auth preparation failed");
                end_conversation("transfer auth preparation failed");
                return;
            }
        } else {
            prepare_reminder_once();
        }
    }
    if (err == ESP_OK) {
        wifi_service_set_net_active(true);
        err = ws_service_connect();
        if (err != ESP_OK) wifi_service_set_net_active(false);
    }
    if (err == ESP_OK) {
        retry_at_ms = 0;
        awaiting_voice_auth = false;
        auth_deadline_ms = now_ms() + 20000;
    } else {
        ESP_LOGW(TAG, "WebSocket prepare/start failed: %s", esp_err_to_name(err));
        if (transfer_session_requested) {
            ESP_LOGW(TAG, "Transfer dropped: websocket prepare/start failed");
            end_conversation("transfer websocket start failed");
        } else {
            retry_at_ms = now_ms() + 5000;
        }
    }
}

static void start_audio_session(const char *reason)
{
    if (conversation_active) return; /* 重复鉴权通知不得重置正在上传的 FIFO。 */
    /* 模式切换和 FIFO 清理在创建上传任务之前完成，采样位置使用同一基准。 */
    if (wake_word_get_mode() != WAKE_WORD_MODE_LITE &&
        wake_word_set_mode(WAKE_WORD_MODE_LITE) != ESP_OK) {
        recover_session("could not select listening AFE");
        return;
    }
    wake_word_clear_audio_buffer();
    if (app_state_start_listening() != ESP_OK) {
        recover_session("could not start audio upload");
        return;
    }
    conversation_active = true;
    session_started_ms = (uint32_t)now_ms();
    resume_deadline_ms = 0;
    release_reminder(true); /* 仅表示通知已关联到会话，绝非播放完成 ACK。 */
    device_mqtt_service_on_conversation_state_changed();
    led_set_listening();
    ESP_LOGI(TAG, "Full-duplex session active; source=%s; continuous microphone and playback", reason);
    ws_service_log_activation_phase("activation.audio_started");
    ESP_LOGI(TAG, "Idle timeout: %u s; input=platform speech_started/stopped, output=PCM level",
             SESSION_SILENCE_TIMEOUT_MS / 1000u);
}

/* 唤醒词、按键和触屏共用入口：待机不上传，认证成功后才开始监听。 */
static void start_conversation(const char *reason)
{
    if (cleanup_pending) return;
    if (provisioning_service_is_active()) {
        wake_word_reset();
        ESP_LOGI(TAG, "Talk ignored during Wi-Fi setup");
        return;
    }
    if (wifi_service_get_state() != WIFI_STATE_GOT_IP) {
        wake_word_reset();
        led_set_wifi_err();
        ESP_LOGW(TAG, "Talk ignored: Wi-Fi not ready");
        return;
    }
    device_mqtt_service_set_dispatch_allowed(false);
    if (session_requested) {
        return; /* 连接中或会话中重复按键不重复发送请求。 */
    }
    session_requested = true;
    device_handshake_service_cancel_inflight();
    resume_deadline_ms = now_ms() + 60000;
    voice_auth_refresh_used = awaiting_voice_auth = waiting_for_credentials = false;
    if (wake_word_set_mode(WAKE_WORD_MODE_LITE) != ESP_OK) {
        end_conversation("could not prepare microphone");
        return;
    }
    (void)wifi_service_set_audio_active(true);
    d3_preconnect_ready = false;
    d3_preconnect_deadline_ms = 0;
    d3_retry_pending = false;
    d3_preconnect_url[0] = 0;
    d3_preconnect_token[0] = 0;
    app_state_set(APP_STATE_WS_CONNECTING_WAKE);
    device_mqtt_service_on_conversation_state_changed();
    retry_at_ms = now_ms();
    led_set_connecting();
    if (ws_service_get_state() == WS_STATE_PRECONNECTED) {
        ESP_LOGI(TAG, "Conversation requested: %s; activating D3 preconnect", reason);
    } else if (ws_service_get_state() == WS_STATE_CONNECTED) {
        start_audio_session(reason);
    } else {
        ESP_LOGI(TAG, "Conversation requested: %s; opening WebSocket", reason);
    }
}

/* 界面状态只描述当前输出，切换表情不启停麦克风/播放器。 */
static void poll_conversation(void)
{
    if (!conversation_active || ws_service_get_state() != WS_STATE_CONNECTED) return;
    audio_in_handle_t input = audio_in_get_handle();
    audio_in_upload_status_t upload;
    audio_in_get_upload_status(input, &upload);
    if (!upload.running) {
        recover_session("continuous audio upload stopped");
        return;
    }
    uint32_t output_voice = audio_out_get_last_voice_ms();
    ws_speech_status_t speech;
    ws_service_get_speech_status(&speech);
    /* 活动由其他任务更新；读取后取 now，避免把刚产生的时间当作回绕旧值。 */
    if (session_silence_expired((uint32_t)now_ms(), session_started_ms,
                              speech.speaking, speech.stopped_ms, output_voice)) {
        end_conversation("30s quiet after platform speech stop and downlink audio");
        return;
    }
    app_state_t desired = audio_out_is_streaming() ? APP_STATE_PLAYING : APP_STATE_LISTENING;
    if (app_state_get() == desired) return;
    app_state_set(desired);
    device_mqtt_service_on_conversation_state_changed();
    if (desired == APP_STATE_PLAYING) led_set_speaking();
    else led_set_listening();
}

/* 首页轻触是会话开关；设置菜单只发自身动作，不会调用此入口。 */
static void handle_talk_action(const char *reason)
{
    if (provisioning_service_is_active()) return;
    if (session_requested) {
        release_reminder(true); /* 用户拒绝本次唤醒，不能又被同一通知自动拉起。 */
        end_conversation(reason);
        return;
    }
    if (ws_service_get_state() != WS_STATE_PRECONNECTED || !d3_preconnect_ready) {
        wake_word_reset();
        ESP_LOGI(TAG, "Touch ignored: D3 preconnect not ready, state=%d ready=%d",
                 ws_service_get_state(), d3_preconnect_ready);
        return;
    }
    device_mqtt_service_on_wake();
    start_conversation(reason);
}

static esp_err_t start_saved_wifi(void)
{
    char ssid[33], password[65];
    cfg_get_wifi_credential(ssid, sizeof(ssid), password, sizeof(password));
    if (!ssid[0]) return ESP_ERR_NOT_FOUND;
    esp_err_t err = wifi_service_start(ssid, password);
    if (err != ESP_OK) ESP_LOGW(TAG, "Wi-Fi start failed: %s", esp_err_to_name(err));
    return err;
}

static void enter_provisioning(const char *reason)
{
    if (provisioning_service_is_active()) return;
    release_reminder(true);
    end_conversation(reason);
    esp_err_t err = provisioning_service_start();
    if (err == ESP_OK) {
        app_state_set(APP_STATE_PROVISIONING);
        device_mqtt_service_on_conversation_state_changed();
        led_set_connecting();
        ESP_LOGI(TAG, "Wi-Fi setup active; submit credentials on the local web page");
    } else {
        ESP_LOGE(TAG, "Wi-Fi setup failed: %s", esp_err_to_name(err));
        (void)start_saved_wifi();
    }
}

static void leave_provisioning(const char *reason)
{
    if (!provisioning_service_is_active()) return;
    esp_err_t err = provisioning_service_stop();
    app_state_back_to_wait_wake();
    led_set_wifi_err();
    ESP_LOGI(TAG, "Wi-Fi setup closed: %s; reconnecting saved network", reason);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi setup stop failed: %s", esp_err_to_name(err));
        return;
    }
    if (start_saved_wifi() == ESP_ERR_NOT_FOUND) {
        ESP_LOGI(TAG, "No saved network; hold BOOT for 3s to configure Wi-Fi");
    }
}

static void change_volume(bool increase)
{
    int current = audio_out_get_volume();
    int next = button_volume_next(current, increase);
    if (next == current) return;
    esp_err_t err = audio_out_set_volume(next);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Volume change failed: %s", esp_err_to_name(err));
        return;
    }
    /* 连按只修改 RAM/Codec，停止调节 1.5 秒后合并写一次 NVS。 */
    s_volume_save_at_ms = now_ms() + 1500;
    ESP_LOGI(TAG, "Volume: %d -> %d", current, next);
}

static void save_volume_if_due(int64_t now)
{
    if (!s_volume_save_at_ms || now < s_volume_save_at_ms) return;
    int volume = audio_out_get_volume();
    if (volume == s_saved_volume) { s_volume_save_at_ms = 0; return; }
    esp_err_t err = cfg_service_set_int(CFG_KEY_VOLUME, volume);
    if (err == ESP_OK) {
        s_saved_volume = volume;
        s_volume_save_at_ms = 0;
        ESP_LOGI(TAG, "Volume saved: %d", volume);
    } else {
        s_volume_save_at_ms = now + 5000;
        ESP_LOGW(TAG, "Volume save failed; retry in 5s: %s", esp_err_to_name(err));
    }
}

static void change_brightness(bool increase)
{
    if (!s_ui_ready) return;
    int next = ui_brightness_next(s_brightness, increase);
    if (next == s_brightness) return;
    esp_err_t err = display_service_set_brightness(next);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Brightness change failed: %s", esp_err_to_name(err));
        return;
    }
    s_brightness = next;
    s_brightness_save_at_ms = now_ms() + 1500;
    ESP_LOGI(TAG, "Brightness: %d%%", next);
}

static void save_brightness_if_due(int64_t now)
{
    if (!s_brightness_save_at_ms || now < s_brightness_save_at_ms) return;
    if (s_brightness == s_saved_brightness) { s_brightness_save_at_ms = 0; return; }
    esp_err_t err = cfg_service_set_int(CFG_KEY_BRIGHTNESS, s_brightness);
    if (err == ESP_OK) {
        s_saved_brightness = s_brightness;
        s_brightness_save_at_ms = 0;
        ESP_LOGI(TAG, "Brightness saved: %d%%", s_brightness);
    } else {
        s_brightness_save_at_ms = now + 5000;
        ESP_LOGW(TAG, "Brightness save failed; retry in 5s: %s", esp_err_to_name(err));
    }
}

/* 业务状态由主任务生成快照；UI 不读取会话变量，也不持有网络/NVS 锁。
 * 平台 HTTP 握手接入时，在这里增加状态映射即可，绘图模块不依赖握手实现。 */
static void update_ui_snapshot(int64_t now)
{
    static int64_t next_update;
    if (!s_ui_ready || now < next_update) return;
    next_update = now + 150;
    ui_snapshot_t snapshot = {0};
    snapshot.volume = audio_out_get_volume();
    snapshot.brightness = s_brightness;
    snapshot.provisioning = provisioning_service_is_active();
    snapshot.wifi_connected = wifi_service_get_ssid(snapshot.ssid, sizeof(snapshot.ssid));
    wifi_state_t wifi = wifi_service_get_state();
    snapshot.wifi_connecting = wifi == WIFI_STATE_CONNECTING || wifi == WIFI_STATE_CONNECTED;
    if (snapshot.provisioning) {
        snapshot.status = UI_STATUS_PROVISIONING;
        provisioning_service_get_info(snapshot.ap_ssid, sizeof(snapshot.ap_ssid),
                                      snapshot.provisioning_url, sizeof(snapshot.provisioning_url));
    } else if (!snapshot.wifi_connected) {
        snapshot.status = snapshot.wifi_connecting ? UI_STATUS_WIFI_CONNECTING : UI_STATUS_OFFLINE;
    } else {
        switch (app_state_get()) {
        case APP_STATE_LISTENING: snapshot.status = UI_STATUS_LISTENING; break;
        case APP_STATE_PLAYING:
            snapshot.status = UI_STATUS_SPEAKING;
            break;
        case APP_STATE_WS_CONNECTING:
        case APP_STATE_WS_CONNECTING_WAKE: snapshot.status = UI_STATUS_CONNECTING; break;
        case APP_STATE_ERROR: snapshot.status = UI_STATUS_ERROR; break;
        default:
            snapshot.status = session_requested ? UI_STATUS_CONNECTING :
                (d3_preconnect_ready && ws_service_get_state() == WS_STATE_PRECONNECTED)
                    ? UI_STATUS_WAIT_WAKE : UI_STATUS_PRECONNECTING;
            break;
        }
    }
    if (device_ota_is_upgrading()) {
        snapshot.status = UI_STATUS_OTA_UPGRADING;
        device_ota_current_offer(snapshot.ota_version, sizeof(snapshot.ota_version));
        snapshot.ota_progress = device_ota_progress_percent();
    } else if (device_ota_should_prompt()) {
        snapshot.status = UI_STATUS_WAIT_WAKE;
        device_ota_current_offer(snapshot.ota_version, sizeof(snapshot.ota_version));
    }
    device_ota_current_error(snapshot.ota_error, sizeof(snapshot.ota_error));
    snprintf(snapshot.current_version, sizeof(snapshot.current_version), "%s",
             esp_app_get_description()->version);
    if (device_ota_should_show_success(NULL, 0)) {
        snapshot.ota_success = true;
        snapshot.status = UI_STATUS_WAIT_WAKE;
    }
    if (snapshot.ota_error[0]) {
        device_ota_current_offer(snapshot.ota_version, sizeof(snapshot.ota_version));
    }
    ui_service_update(&snapshot);
}

static bool tagged_ws_event(event_type_t id)
{
    return id == EV_WS_CONNECTED || id == EV_WS_AUTH_OK || id == EV_WS_ERROR ||
           id == EV_WS_DISCONNECTED || id == EV_WS_SERVER_ERROR ||
           id == EV_WS_AUTH_FAILED || id == EV_WS_PRECONNECT_READY ||
           id == EV_WS_SESSION_CLOSED ||
           id == EV_AUDIO_UPLOAD_FAILED;
}

static void handle_ws_session_end_event(event_type_t type)
{
    if (type == EV_WS_SESSION_CLOSED) {
        ESP_LOGI(TAG, "Platform ended session normally; ending conversation");
        end_conversation("platform closed session");
    } else if (type == EV_WS_DISCONNECTED) {
        d3_preconnect_ready = false;
        d3_preconnect_deadline_ms = 0;
        d3_retry_pending = false;
        d3_preconnect_url[0] = 0;
        d3_preconnect_token[0] = 0;
        schedule_standby_preconnect_retry("transport disconnected");
        if (session_requested) recover_session("WebSocket transport disconnected");
    }
}

/* MQTT 只触发唤醒；在线会话由平台直接插播，不重连、不重复提交 task_ids。 */
static void poll_reminder(void)
{
    if (reminder_task || cleanup_pending || provisioning_service_is_active() ||
        wifi_service_get_state() != WIFI_STATE_GOT_IP ||
        !device_mqtt_service_voice_enabled()) return;
    if (session_requested && !conversation_active) return; /* 等当前连接认证。 */
    if (conversation_active && ws_service_get_state() != WS_STATE_CONNECTED) return;
    reminder_task = device_mqtt_service_take_tasks();
    if (!reminder_task) return;
    if (conversation_active) {
        if (reminder_task->kind != DEVICE_DELIVERY_TASK) {
            bool is_confirm = reminder_task->kind == DEVICE_DELIVERY_TRANSFER_CONFIRM;
            ESP_LOGW(TAG, "%s dropped: busy (%s; one-time request not replayed)",
                     is_confirm ? "Transfer confirm" : "Transfer",
                     is_confirm ? reminder_task->request_id : reminder_task->task_ids[0]);
            release_reminder(true);
            return;
        }
        ESP_LOGI(TAG, "Task notification handled by active session: count=%u; platform pushes audio",
                 reminder_task->count);
        release_reminder(true);
        return;
    }
    if (!d3_preconnect_ready || ws_service_get_state() != WS_STATE_PRECONNECTED) {
        bool is_confirm = reminder_task->kind == DEVICE_DELIVERY_TRANSFER_CONFIRM;
        bool is_transfer = reminder_task->kind == DEVICE_DELIVERY_TRANSFER;
        ESP_LOGW(TAG, "%s dropped: D3 preconnect unavailable%s",
                 is_confirm ? "Transfer confirm" : is_transfer ? "Transfer" : "Task notification",
                 (is_confirm || is_transfer) ? "; one-time request not replayed" : "");
        if (!is_confirm) {
            device_mqtt_service_report_inbound_failure(reminder_task,
                                                        is_transfer ? "transfer_preconnect_unavailable" :
                                                                      "task_preconnect_unavailable",
                                                        !is_transfer);
        }
        release_reminder(true);
        return;
    }
    ESP_LOGI(TAG, "%s wakes full-duplex session: count=%u",
             reminder_task->kind == DEVICE_DELIVERY_TRANSFER_CONFIRM ? "Transfer confirm notification" :
             reminder_task->kind == DEVICE_DELIVERY_TRANSFER ? "Transfer notification" : "Task notification",
             reminder_task->count);
    start_conversation("MQTT notification");
    if (!session_requested) release_reminder(false);
}

static void main_task(void *arg)
{
    (void)arg;
    /* 后台 HTTP 负责获取凭据；开启后语音连接必须通过有效快照，不回退到旧 key。 */
    esp_err_t handshake_err = device_handshake_service_init();
    if (handshake_err != ESP_OK)
        ESP_LOGW(TAG, "Device HTTP handshake unavailable: %s", esp_err_to_name(handshake_err));
    esp_err_t ota_err = device_ota_init();
    if (ota_err != ESP_OK)
        ESP_LOGW(TAG, "Device OTA unavailable: %s", esp_err_to_name(ota_err));
    esp_err_t mqtt_err = device_mqtt_service_init();
    if (mqtt_err != ESP_OK)
        ESP_LOGW(TAG, "Device MQTT unavailable: %s", esp_err_to_name(mqtt_err));
    conversation_active = false;
    resume_deadline_ms = 0;
    ESP_LOGI(TAG, "Boot session=%08lx reset_reason=%d build=unified-full-duplex-v1; fresh wake required",
             (unsigned long)esp_random(), esp_reset_reason());
    app_state_set(APP_STATE_WAIT_WAKE);
    device_mqtt_service_on_conversation_state_changed();
    led_set_wifi_err();
    if (start_saved_wifi() != ESP_OK) enter_provisioning("no usable Wi-Fi configuration");

    while (1) {
        event_t event;
        if (event_bus_receive(s_bus, &event, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (tagged_ws_event(event.type) &&
                ((uint32_t)(uintptr_t)event.payload != ws_service_generation() ||
                 (!session_requested && event.type != EV_WS_CONNECTED &&
                  event.type != EV_WS_PRECONNECT_READY &&
                  event.type != EV_WS_DISCONNECTED &&
                  event.type != EV_WS_ERROR &&
                  event.type != EV_WS_AUTH_FAILED &&
                  event.type != EV_WS_SESSION_CLOSED))) continue;
            switch (event.type) {
            case EV_WIFI_GOT_IP:
                if (provisioning_service_is_active() || wifi_service_get_state() != WIFI_STATE_GOT_IP) break;
                provisioning_service_confirm();
                const device_handshake_response_t *cached_configuration = NULL;
                d3_preconnect_ready = false;
                d3_preconnect_deadline_ms = 0;
                d3_retry_pending = false;
                if (device_handshake_service_prepare_websocket(&cached_configuration) == DEVICE_WS_READY) {
                    ESP_LOGI(TAG, "Wi-Fi ready; reusing cached credentials for D3 preconnect");
                    prepare_standby_websocket();
                } else {
                    d3_preconnect_url[0] = 0;
                    d3_preconnect_token[0] = 0;
                    device_handshake_service_renew_credentials();
                }
                /* D3 主链路：联网后立即建立 WSS 预连接；重复 IP 事件不能打断正在进行的对话。 */
                if (!session_requested) {
                    ESP_LOGI(TAG, "Wi-Fi ready; waiting for wake word before connecting");
                    app_state_back_to_wait_wake();
                    led_set_waiting_wake();
                }
                break;
            case EV_PROVISIONING_DONE:
                if ((uint32_t)(uintptr_t)event.payload == provisioning_service_generation())
                    leave_provisioning("credentials submitted");
                break;
            case EV_PROVISIONING_TIMEOUT:
                if (provisioning_service_is_active() && provisioning_service_timed_out())
                    leave_provisioning("10-minute timeout");
                break;
            case EV_WIFI_DISCONNECTED:
            case EV_WIFI_CONNECT_FAILED:
                /* 配网时以及已经恢复 IP 时，忽略队列中迟到的断线通知。 */
                if (provisioning_service_is_active() || wifi_service_get_state() == WIFI_STATE_GOT_IP ||
                    wifi_service_get_state() == WIFI_STATE_IDLE) break;
                if (event.type == EV_WIFI_CONNECT_FAILED && wifi_service_get_state() != WIFI_STATE_FAIL) break;
                if (event.type == EV_WIFI_CONNECT_FAILED) {
                    provisioning_service_rollback();
                    enter_provisioning("Wi-Fi connection failed");
                } else {
                    end_conversation("Wi-Fi disconnected");
                }
                break;
            /* 按键和 UI 共用业务动作；所有网络/Codec/NVS 操作留在主任务。 */
            case EV_BUTTON_VOLUME_DOWN:
            case EV_BUTTON_VOLUME_UP:
                change_volume(event.type == EV_BUTTON_VOLUME_UP);
                break;
            case EV_UI_TALK:
                handle_talk_action("home touch");
                break;
            case EV_BUTTON_TALK:
                if (!session_requested) {
                    device_mqtt_service_on_wake();
                    start_conversation("REC button");
                }
                break;
            case EV_UI_BRIGHTNESS_DOWN:
            case EV_UI_BRIGHTNESS_UP:
                change_brightness(event.type == EV_UI_BRIGHTNESS_UP);
                break;
            case EV_BUTTON_END_TALK:
                if (!provisioning_service_is_active()) {
                    release_reminder(true);
                    end_conversation("REC held for 2s");
                }
                break;
            case EV_BUTTON_PROVISION:
                enter_provisioning("BOOT held for 3s");
                break;
            case EV_UI_PROVISION:
                enter_provisioning("touch menu");
                break;
            case EV_UI_PROVISION_EXIT:
                leave_provisioning("touch menu cancelled");
                break;
            case EV_UI_OTA_CONFIRM:
                device_ota_user_confirm();
                break;
            case EV_UI_OTA_DEFER:
                device_ota_user_defer();
                break;
            case EV_WS_CONNECTED:
                ESP_LOGI(TAG, "WebSocket transport connected; authenticating");
                wifi_service_set_net_active(false);
                awaiting_voice_auth = true;
                if (session_requested) {
                    auth_deadline_ms = now_ms() + 10000;
                    if (ws_service_authenticate() != ESP_OK) recover_session("auth send failed");
                    else ws_service_log_activation_phase("activation.auth_sent");
                } else if (ws_service_preconnect() != ESP_OK) {
                    d3_preconnect_ready = false;
                    d3_preconnect_deadline_ms = 0;
                    retry_at_ms = now_ms() + D3_PRECONNECT_RETRY_MS;
                    ESP_LOGW(TAG, "D3 preconnect auth send failed; retry scheduled");
                }
                break;
            case EV_WS_PRECONNECT_READY:
                d3_preconnect_ready = true;
                d3_retry_pending = false;
                d3_preconnect_deadline_ms = now_ms() + d3_preconnect_refresh_delay_ms();
                auth_deadline_ms = retry_at_ms = 0;
                awaiting_voice_auth = false;
                if (!mqtt_network_active) {
                    mqtt_network_active = true;
                    device_mqtt_service_set_network_active(true);
                    ESP_LOGI(TAG, "D3 standby ready; starting deferred MQTT connection");
                }
                ESP_LOGI(TAG, "D3 WebSocket preconnected; expires_in=%us refresh_in=%llds",
                         (unsigned)ws_service_get_preconnect_expires_in(),
                         (long long)((d3_preconnect_deadline_ms - now_ms()) / 1000));
                break;
            case EV_WS_AUTH_OK:
                auth_deadline_ms = retry_at_ms = 0;
                awaiting_voice_auth = false;
                ESP_LOGI(TAG, "WebSocket authenticated; audio upload ready");
                ws_service_log_activation_phase("activation.auth_ok");
                d3_preconnect_ready = false;
                d3_preconnect_deadline_ms = 0;
                d3_retry_pending = false;
                d3_preconnect_url[0] = 0;
                d3_preconnect_token[0] = 0;
                if (!mqtt_network_active) {
                    mqtt_network_active = true;
                    device_mqtt_service_set_network_active(true);
                    ESP_LOGI(TAG, "Voice session active; starting deferred MQTT connection");
                }
                start_audio_session(reminder_task ? "MQTT wake" : "wake/reconnect");
                break;

            case EV_WS_SESSION_CLOSED:
            case EV_WS_DISCONNECTED:
                handle_ws_session_end_event(event.type);
                break;
            case EV_WS_ERROR:
                schedule_standby_preconnect_retry("transport error");
                if (session_requested) recover_session("WebSocket transport/receive failure");
                break;
            case EV_WS_SERVER_ERROR:
                if (session_requested) recover_session("server protocol error (see ws_service error code)");
                break;
            case EV_WS_AUTH_FAILED:
                d3_preconnect_ready = false;
                d3_preconnect_deadline_ms = 0;
                d3_retry_pending = false;
                d3_preconnect_url[0] = 0;
                d3_preconnect_token[0] = 0;
                device_handshake_service_clear_cached_credentials();
                if (!device_handshake_service_renew_credentials()) {
                    (void)device_handshake_service_refresh();
                }
                schedule_standby_preconnect_retry("authentication rejected");
                if (session_requested) handle_voice_auth_failure("gateway authentication rejected");
                break;
            case EV_AUDIO_UPLOAD_FAILED:
                recover_session("audio upload failed");
                break;
            case EV_AUDIO_WAKE_DETECTED:
                if (!session_requested) {
                    device_mqtt_service_on_wake();
                    start_conversation("wake word");
                }
                break;
            case EV_AUDIO_INPUT_ERROR:
                recover_session("audio input error");
                break;
            default: break;
            }
        }
        int64_t now = now_ms();
        if (cleanup_pending && now >= cleanup_at_ms) stop_session_audio();
        device_handshake_service_poll(wifi_service_get_state() == WIFI_STATE_GOT_IP &&
                                      !provisioning_service_is_active(),
                                      background_http_allowed());
        bool ota_wait_wake = app_state_get() == APP_STATE_WAIT_WAKE;
        bool ota_busy = conversation_active || session_requested || cleanup_pending ||
                        provisioning_service_is_active() || reminder_task != NULL;
        device_ota_poll(
            ota_wait_wake && !ota_busy,
            ota_wait_wake,
            wifi_service_get_state() == WIFI_STATE_GOT_IP && !provisioning_service_is_active(),
            background_http_allowed(),
            ota_busy);
        prepare_standby_websocket();
        device_mqtt_service_set_dispatch_allowed(
            wifi_service_get_state() == WIFI_STATE_GOT_IP &&
            !provisioning_service_is_active() && !cleanup_pending && !reminder_task &&
            (!session_requested || conversation_active));
        device_mqtt_service_poll(device_handshake_service_is_enabled() && !device_handshake_service_is_blocked() &&
            wifi_service_get_state() == WIFI_STATE_GOT_IP && !provisioning_service_is_active(),
            device_handshake_service_mqtt_epoch(), device_handshake_service_get_configuration());
        poll_reminder();
        const device_handshake_response_t *ota_config =
            device_handshake_service_get_configuration();
        if (ota_config && ota_config->ota_available.ota_id[0]) {
            device_ota_offer(ota_config->ota_available.ota_id,
                             ota_config->ota_available.version,
                             ota_config->ota_available.url,
                             ota_config->ota_available.sha256);
        }
        poll_conversation();
        save_volume_if_due(now);
        save_brightness_if_due(now);
        update_ui_snapshot(now);
        if (resume_deadline_ms && now >= resume_deadline_ms) {
            end_conversation("conversation recovery expired");
        }
        if (d3_preconnect_ready && d3_preconnect_deadline_ms &&
            now >= d3_preconnect_deadline_ms && !session_requested && !cleanup_pending) {
            d3_preconnect_ready = false;
            d3_preconnect_deadline_ms = 0;
            d3_retry_pending = false;
            retry_at_ms = 0;
            standby_retry_at_ms = 0;
            auth_deadline_ms = 0;
            (void)ws_service_disconnect();
            ESP_LOGI(TAG, "D3 preconnect refresh window reached; reconnecting WSS with cached credentials");
        }
        if (auth_deadline_ms && now >= auth_deadline_ms) {
            if (awaiting_voice_auth) handle_voice_auth_failure("gateway authentication timed out");
            else if (!d3_preconnect_ready && !session_requested) {
                d3_preconnect_ready = false;
                d3_preconnect_deadline_ms = 0;
                d3_retry_pending = false;
                d3_preconnect_url[0] = 0;
                d3_preconnect_token[0] = 0;
                retry_at_ms = now + D3_PRECONNECT_RETRY_MS;
                standby_retry_at_ms = retry_at_ms;
                d3_retry_pending = true;
                auth_deadline_ms = 0;
                ESP_LOGW(TAG, "D3 preconnect timeout; retry scheduled");
            } else recover_session("WebSocket connection timed out");
        }
        retry_voice_connection(now);
        led_service_poll(s_led, esp_log_timestamp());
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
/* ── 应用入口 ───────────────────────────────────────────────── */

void app_main(void)
{
    s_bus = event_bus_create(32);
    if (s_bus == NULL) {
        ESP_LOGE(TAG, "xQueueCreate failed");
        abort();
    }

    if (system_init() != ESP_OK) {
        ESP_LOGE(TAG, "system_init failed, rebooting in 3s");
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
    }

    xTaskCreatePinnedToCore(main_task, "main", MAIN_TASK_STACK,
                            NULL, MAIN_TASK_PRIORITY, NULL, 0);

    ESP_LOGI(TAG, "app_main done, main_task running on core 0");
}
