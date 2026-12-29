#include "device_mqtt_service.h"
#include "device_mqtt_storage.h"
#include "app_state.h"
#include "device_ota.h"
#include "wifi_service.h"
#include "cJSON.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if __has_include("device_mqtt_local_config.h")
#include "device_mqtt_local_config.h"
#endif
#ifndef DEVICE_MQTT_FORWARD_TASK_TO_WS
#define DEVICE_MQTT_FORWARD_TASK_TO_WS 1
#endif

/* ADR-0047：仅 WAIT_WAKE 且无活跃会话报 idle；只有活跃通话报 in_call；
 * 深睡/配网/WiFi/WS 连接中/ERROR/INIT 等省略 call_state（未知）。 */
static bool device_transfer_supports_call_state_v3(const char *version)
{
    int major = 0, minor = 0, patch = 0;
    if (version == NULL || sscanf(version, "%d.%d.%d", &major, &minor, &patch) != 3) return false;
    if (major != 1) return major > 1;
    if (minor != 3) return minor > 3;
    return patch >= 0;
}

static bool device_transfer_has_active_call(void)
{
    app_state_t state = app_state_get();
    return state == APP_STATE_LISTENING || state == APP_STATE_PLAYING ||
           state == APP_STATE_WS_CONNECTING_WAKE;
}

static const char *device_transfer_call_state_value(void)
{
    app_state_t state = app_state_get();
    if (state == APP_STATE_WAIT_WAKE) return "idle";
    if (device_transfer_has_active_call()) return "in_call";
    return NULL;
}

static bool device_transfer_supports_confirm(const char *version)
{
    return device_transfer_supports_call_state_v3(version);
}

#ifdef DEVICE_MQTT_HAS_CA
extern const char mqtt_ca[] asm("_binary_device_mqtt_ca_pem_start");
#endif

#define MQTT_AUTO_UPDATE_ACK_ID "auto_update"

static const char *TAG = "device_mqtt";
#define MQTT_CONTROL_QUEUE_SIZE 48
#define MQTT_STATUS_PERIOD_MS 60000

/* 主任务与 worker 只在短临界段交换配置；绝不持此锁进行网络/Flash 操作。 */
typedef struct {
    bool enabled, configured;
    unsigned epoch, revision;
    device_mqtt_configuration_t config;
} mqtt_settings_t;
static mqtt_settings_t *s_settings;
static SemaphoreHandle_t s_settings_lock;
static QueueHandle_t s_control, s_rx, s_ready, s_results;
static atomic_bool s_callback_overflow;
static atomic_uint s_wake_serial;
static atomic_bool s_status_dirty;
static atomic_bool s_dispatch_allowed;
static atomic_bool s_network_active;
static bool s_started;
static device_mqtt_delivery_t *s_main_delivery; /* 仅主任务使用；最多一个借出对象。 */

typedef struct { int id, msg_id, code, raw_code, tls_error, tls_flags; } mqtt_notice_t;
typedef struct { device_mqtt_delivery_t *tasks; bool handled; } mqtt_result_t;
typedef struct { int msg_id; char ota_id[DEVICE_OTA_MAX_ID + 1]; char result[16];
                 bool awaiting_puback; } mqtt_ota_ack_t;
/* worker 独占；assembly 仅 MQTT 回调写，stop/destroy 等回调退出后复位。 */
typedef struct {
    mqtt_settings_t settings;
    esp_mqtt_client_handle_t client;
    bool net_active;
    device_mqtt_retry_t retry;
    device_mqtt_assembly_t assembly;
    bool connected, subscribed, subscription_rejected, pending_dirty, storage_ready, dispatch_paused;
    int status_id, subscribe_id;
    int64_t connect_deadline, subscription_deadline, next_status, persist_at;
    int64_t status_sent_at;
    unsigned seen_wake;
    mqtt_pending_store_t pending;
    unsigned identity_serial, active_identity_serial;
    device_mqtt_delivery_t *active; /* 暂借给主任务；归还前不修改批次内容。 */
} mqtt_worker_t;
static mqtt_worker_t *s_worker;
static mqtt_ota_ack_t s_ota_ack;
static int s_ota_pubacked_msg_id = -1;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)base;
    mqtt_worker_t *w = arg;
    esp_mqtt_event_handle_t e = data;
    if (id == MQTT_EVENT_DATA) {
        bool allowed = !e->retain && e->qos <= 1 && e->topic && e->topic_len > 0 &&
            (size_t)e->topic_len == strlen(w->settings.config.subscribe_topic) &&
            !memcmp(e->topic, w->settings.config.subscribe_topic, e->topic_len);
        if (e->total_data_len <= 0 || e->current_data_offset < 0 || e->data_len <= 0) {
            w->assembly.total = w->assembly.used = 0;
            return;
        }
        device_mqtt_fragment_result_t result = device_mqtt_assemble(&w->assembly, allowed,
            (size_t)e->total_data_len, (size_t)e->current_data_offset, e->data, (size_t)e->data_len);
        if (result == DEVICE_MQTT_FRAGMENT_COMPLETE) {
            char *payload = device_handshake_alloc(w->assembly.used + 1);
            if (payload) memcpy(payload, w->assembly.data, w->assembly.used + 1);
            if (!payload || xQueueSend(s_rx, &payload, 0) != pdTRUE) {
                free(payload);
                atomic_store(&s_callback_overflow, true);
            }
        } else if (result == DEVICE_MQTT_FRAGMENT_REJECTED && !e->current_data_offset) {
            ESP_LOGW(TAG, "Task rejected: topic/retain/size/fragment invalid");
        }
        return;
    }
    mqtt_notice_t notice = { .id = id, .msg_id = e->msg_id };
    if (id == MQTT_EVENT_SUBSCRIBED) {
        notice.code = device_mqtt_suback((const unsigned char *)e->data, e->data_len);
        notice.raw_code = e->data && e->data_len == 1 ? (unsigned char)e->data[0] : -1;
    } else if (id == MQTT_EVENT_ERROR) {
        if (e->error_handle) {
            if (e->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED)
                notice.code = e->error_handle->connect_return_code;
            notice.tls_error = e->error_handle->esp_tls_stack_err;
            notice.tls_flags = e->error_handle->esp_tls_cert_verify_flags;
        }
    } else if (id != MQTT_EVENT_CONNECTED && id != MQTT_EVENT_DISCONNECTED &&
               id != MQTT_EVENT_PUBLISHED) return;
    if (xQueueSend(s_control, &notice, 0) != pdTRUE)
        atomic_store(&s_callback_overflow, true);
}

static void stop_client(mqtt_worker_t *w)
{
    if (w->net_active) {
        wifi_service_set_net_active(false);
        w->net_active = false;
    }
    if (w->client) {
        multi_heap_info_t info;
        heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        ESP_LOGI(TAG, "MQTT stop heap: internal free=%u largest=%u min=%u",
                 (unsigned)info.total_free_bytes, (unsigned)info.largest_free_block,
                 (unsigned)info.minimum_free_bytes);
        /* 不在回调停止自身。destroy 完成后才允许替换回调借用的配置。 */
        esp_mqtt_client_stop(w->client);
        esp_mqtt_client_destroy(w->client);
        w->client = NULL;
    }
    w->connected = w->subscribed = w->subscription_rejected = false;
    w->status_id = w->subscribe_id = -1;
    w->connect_deadline = w->subscription_deadline = 0;
    s_ota_ack.awaiting_puback = false;
    memset(&w->assembly, 0, sizeof(w->assembly));
    xQueueReset(s_control);
    atomic_store(&s_callback_overflow, false);
}

static void connection_failed(mqtt_worker_t *w, int connack)
{
    stop_client(w);
    device_mqtt_retry_failed(&w->retry, connack, now_ms(), esp_random());
    if (w->retry.blocked)
        ESP_LOGE(TAG, "CONNACK %d: authentication refused 5 times; waiting for user wake", connack);
    else ESP_LOGW(TAG, "MQTT retry in %lld ms (CONNACK=%d, auth_failures=%u)",
        (long long)(w->retry.retry_at_ms - now_ms()), connack, w->retry.auth_failures);
}

/* 先查询尺寸再分配，兼容 v1 原结构体和 v2 紧凑记录。读取失败不擦除旧键。 */
static esp_err_t load_blob(const char *key, void **data, size_t *length)
{
    *data = NULL;
    *length = 0;
    nvs_handle_t handle;
    esp_err_t err = nvs_open("device_tasks", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_get_blob(handle, key, NULL, length);
    if (err == ESP_OK) {
        if (!*length || *length > DEVICE_MQTT_STORAGE_MAX) err = ESP_ERR_INVALID_SIZE;
        else if (!(*data = device_handshake_alloc(*length))) err = ESP_ERR_NO_MEM;
        else err = nvs_get_blob(handle, key, *data, length);
    }
    nvs_close(handle);
    return err;
}

static bool task_id_numeric(const char *id)
{
    if (!id || !*id || strlen(id) > DEVICE_TASK_ID_MAX) return false;
    for (const unsigned char *p = (const unsigned char *)id; *p; ++p)
        if (*p < '0' || *p > '9') return false;
    return true;
}

static void pending_init(mqtt_pending_store_t *pending, const char *device_id)
{
    memset(pending, 0, sizeof(*pending));
    pending->version = MQTT_PENDING_VERSION;
    snprintf(pending->device_id, sizeof(pending->device_id), "%s", device_id);
}

static bool pending_valid(const mqtt_pending_store_t *pending, const char *device_id)
{
    if (pending->version != MQTT_PENDING_VERSION || pending->count > DEVICE_TASK_QUEUE_SIZE ||
        !memchr(pending->device_id, 0, sizeof(pending->device_id)) ||
        strcmp(pending->device_id, device_id)) return false;
    for (unsigned i = 0; i < pending->count; ++i) {
        const mqtt_pending_entry_t *entry = &pending->entries[i];
        if (!memchr(entry->id, 0, sizeof(entry->id)) || !task_id_numeric(entry->id) ||
            entry->received_at < 0 || entry->state > 2 || entry->failure_pending > 1)
            return false;
    }
    return true;
}

static esp_err_t save_blob(const char *key, const void *data, size_t size)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("device_tasks", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, key, data, size);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) {
        nvs_stats_t stats = {0};
        esp_err_t stats_err = nvs_get_stats(NULL, &stats);
        ESP_LOGE(TAG, "Task NVS write failed: key=%s bytes=%u error=%s available_entries=%d",
                 key, (unsigned)size, esp_err_to_name(err),
                 stats_err == ESP_OK ? (int)stats.available_entries : -1);
    }
    return err;
}

static esp_err_t save_task_store(mqtt_worker_t *w)
{
    void *data = device_handshake_alloc(DEVICE_MQTT_STORAGE_MAX);
    if (!data) return ESP_ERR_NO_MEM;
    size_t size = device_mqtt_storage_encode_pending(&w->pending, data, DEVICE_MQTT_STORAGE_MAX);
    esp_err_t err = size ? save_blob("pending_v1", data, size) : ESP_ERR_INVALID_SIZE;
    free(data);
    return err;
}

static bool load_pending(mqtt_worker_t *w)
{
    void *data;
    size_t length;
    esp_err_t err = load_blob("pending_v1", &data, &length);
    bool legacy = false;
    bool decoded = err == ESP_OK && device_mqtt_storage_decode_pending(data, length, &w->pending, &legacy);
    free(data);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        pending_init(&w->pending, w->settings.config.username);
        return true;
    }
    if (!decoded) return false;
    if (memchr(w->pending.device_id, 0, sizeof(w->pending.device_id)) &&
        strcmp(w->pending.device_id, w->settings.config.username)) {
        pending_init(&w->pending, w->settings.config.username);
        return true;
    }
    if (!pending_valid(&w->pending, w->settings.config.username)) return false;
    w->pending_dirty |= legacy;
    if (legacy) ESP_LOGI(TAG, "Legacy pending tasks loaded; compact storage migration pending");
    /* 旧版播放/失败状态不再决定任务处理；只保留尚未消费的通知 ID。
     * played_v1 留在 NVS 中供旧固件回退，不读取、不继续写成功历史。 */
    for (unsigned i = 0; i < w->pending.count; ++i) {
        mqtt_pending_entry_t *entry = &w->pending.entries[i];
        if (entry->state || entry->failure_pending) w->pending_dirty = true;
        entry->state = entry->failure_pending = 0;
    }
    return true;
}

static void persist_state(mqtt_worker_t *w)
{
    if (!w->storage_ready || !w->pending_dirty || now_ms() < w->persist_at) return;
    esp_err_t err = save_task_store(w);
    if (err == ESP_OK) {
        w->pending_dirty = false;
        ESP_LOGI(TAG, "Task notifications persisted: count=%u", (unsigned)w->pending.count);
    } else {
        w->persist_at = now_ms() + 5000;
        ESP_LOGE(TAG, "Task notification save failed: %s; next handoff held", esp_err_to_name(err));
    }
}

static void consume_result(mqtt_worker_t *w)
{
    mqtt_result_t event;
    if (xQueueReceive(s_results, &event, 0) != pdTRUE) return;
    if (event.tasks != w->active) {
        ESP_LOGE(TAG, "Unexpected task notification return");
        return;
    }
    device_mqtt_delivery_t *tasks = event.tasks;
    /* 批次始终是队首快照；同 ID 的后续通知也必须保留，重复业务由平台处理。
     * 身份切换后旧对象不得删除新身份的通知（包括 A -> B -> A）。 */
    if (w->storage_ready && tasks->kind == DEVICE_DELIVERY_TASK &&
        w->active_identity_serial == w->identity_serial &&
        !strcmp(tasks->device_id, w->pending.device_id)) {
        if (event.handled) {
            configASSERT(tasks->count <= w->pending.count);
            unsigned remaining = w->pending.count - tasks->count;
            memmove(w->pending.entries, w->pending.entries + tasks->count,
                    remaining * sizeof(w->pending.entries[0]));
            memset(w->pending.entries + remaining, 0,
                   tasks->count * sizeof(w->pending.entries[0]));
            w->pending.count = remaining;
            w->pending_dirty = true;
            w->persist_at = 0;
            ESP_LOGI(TAG, "Task notifications handled: count=%u; playback managed by platform", tasks->count);
        } else {
            /* 仅真实用户唤醒、网络恢复或新通知重新打开交接，避免失败自唤醒循环。 */
            w->dispatch_paused = true;
            ESP_LOGI(TAG, "Task notifications retained: count=%u", tasks->count);
        }
    }
    free(tasks);
    w->active = NULL;
}

static bool ack_topic_from_publish(const char *publish_topic, char *ack_topic, size_t ack_size);

static void consume_task(mqtt_worker_t *w, char *payload)
{
    device_mqtt_ota_t ota;
    if (device_mqtt_parse_ota_available(payload, strlen(payload), &ota)) {
        ESP_LOGI(TAG, "OTA available notification: version=%s", ota.version);
        device_ota_offer(ota.ota_id, ota.version, ota.url, ota.sha256);
        device_handshake_wipe(&ota, sizeof(ota));
        return;
    }
    device_mqtt_task_t *message = device_handshake_alloc(sizeof(*message));
    if (!message || !device_mqtt_parse_task(payload, strlen(payload), message)) {
        ESP_LOGW(TAG, "Invalid task JSON/schema or allocation failed");
        free(message);
        return;
    }
    if (!w->storage_ready) {
        ESP_LOGE(TAG, "Task storage unavailable; not accepting id=%s", message->id);
        free(message);
        return;
    }
    if (message->kind == DEVICE_TASK_KIND_TRANSFER_CONFIRM) {
        if (w->pending.count || w->active || w->dispatch_paused ||
            device_transfer_has_active_call()) {
            ESP_LOGW(TAG, "Transfer confirm ignored: busy or session active request_id=%s",
                     message->request_id);
            free(message);
            return;
        }
        device_mqtt_delivery_t *delivery = device_handshake_alloc(sizeof(*delivery));
        if (!delivery) {
            ESP_LOGE(TAG, "Transfer confirm dropped: out of memory request_id=%s",
                     message->request_id);
            free(message);
            return;
        }
        delivery->kind = DEVICE_DELIVERY_TRANSFER_CONFIRM;
        snprintf(delivery->device_id, sizeof(delivery->device_id), "%s",
                 w->settings.config.username);
        delivery->count = 0;
        strcpy(delivery->request_id, message->request_id);
        strcpy(delivery->caller_display, message->caller_display);
        delivery->timeout_sec = message->timeout_sec;
        if (xQueueSend(s_ready, &delivery, 0) != pdTRUE) {
            free(delivery);
            ESP_LOGW(TAG, "Transfer confirm dropped: handoff queue full request_id=%s",
                     message->request_id);
            free(message);
            return;
        }
        w->active = delivery;
        ESP_LOGI(TAG, "Transfer confirm notification ready: request_id=%s", message->request_id);
        free(message);
        return;
    }
    if (message->join_ticket[0]) {
        if (w->pending.count || w->active || w->dispatch_paused) {
            ESP_LOGW(TAG, "Transfer ignored: pending reminders must be handed off first id=%s",
                     message->id);
            free(message);
            return;
        }
        device_mqtt_delivery_t *delivery = device_handshake_alloc(sizeof(*delivery));
        if (!delivery) {
            ESP_LOGE(TAG, "Transfer dropped: out of memory id=%s", message->id);
            free(message);
            return;
        }
        snprintf(delivery->device_id, sizeof(delivery->device_id), "%s",
                 w->settings.config.username);
        delivery->kind = DEVICE_DELIVERY_TRANSFER;
        delivery->count = 1;
        strcpy(delivery->task_ids[0], message->id);
        strcpy(delivery->join_ticket, message->join_ticket);
        strcpy(delivery->jti, message->jti);
        if (xQueueSend(s_ready, &delivery, 0) != pdTRUE) {
            free(delivery);
            ESP_LOGW(TAG, "Transfer dropped: handoff queue full id=%s", message->id);
            free(message);
            return;
        }
        w->active = delivery;
        ESP_LOGI(TAG, "Transfer notification ready: id=%s", message->id);
        free(message);
        return;
    }
    w->dispatch_paused = false; /* 新投递也可重试之前未交接的通知。 */
    if (w->pending.count == DEVICE_TASK_QUEUE_SIZE) {
        ESP_LOGW(TAG, "Task notification queue full: id=%s", message->id);
        free(message);
        return;
    }
    unsigned slot = w->pending.count++;
    mqtt_pending_entry_t *entry = &w->pending.entries[slot];
    memset(entry, 0, sizeof(*entry));
    strcpy(entry->id, message->id);
    time_t received_at = time(NULL);
    entry->received_at = received_at > 0 ? (int64_t)received_at : 0;
    w->pending_dirty = true;
    w->persist_at = 0;
    /* worker 批量提交后才能发给主任务。失败保持 RAM 副本并定时重试存储。 */
    ESP_LOGI(TAG, "Task notification queued: id=%s count=%u voice_adapter=%d; persistence pending", message->id,
             (unsigned)w->pending.count, DEVICE_MQTT_FORWARD_TASK_TO_WS);
    free(message);
}

static void publish_status(mqtt_worker_t *w)
{
    if (!w->connected) return;
    if (w->status_id >= 0) {
        if (now_ms() - w->status_sent_at >= 90000) connection_failed(w, 0);
        return; /* 至多一条待 PUBACK 的 status，断网不能无限堆积。 */
    }
    bool dirty = atomic_exchange(&s_status_dirty, false);
    if (!dirty && now_ms() < w->next_status) return;
    char ip[16] = {0}, payload[320];
    wifi_service_get_ip_str(ip, sizeof(ip));
    const char *version = esp_app_get_description()->version;
    const char *call_state = device_transfer_call_state_value();
    bool supports_v3 = device_transfer_supports_call_state_v3(version);
    bool supports_confirm = device_transfer_supports_confirm(version);
    cJSON *root = cJSON_CreateObject();
    if (!root) { w->next_status = now_ms() + 1000; return; }
    bool ok = cJSON_AddStringToObject(root, "firmware_version", version) &&
        cJSON_AddStringToObject(root, "board", "esp-vocat-v1.2") &&
        cJSON_AddStringToObject(root, "ip", ip) &&
        cJSON_AddNumberToObject(root, "rssi", wifi_service_get_rssi());
    if (ok && call_state != NULL) ok = cJSON_AddStringToObject(root, "call_state", call_state) != NULL;
    if (ok && supports_v3) ok = cJSON_AddBoolToObject(root, "supports_call_state_v3", true) != NULL;
    if (ok && supports_confirm) ok = cJSON_AddBoolToObject(root, "supports_transfer_confirm", true) != NULL;
    if (ok) ok = cJSON_PrintPreallocated(root, payload, sizeof(payload), false);
    cJSON_Delete(root);
    int id = ok ? esp_mqtt_client_enqueue(w->client, w->settings.config.publish_topic,
                                         payload, 0, 1, 0, true) : -1;
    if (id >= 0) {
        w->status_id = id;
        w->status_sent_at = now_ms();
        w->next_status = now_ms() + MQTT_STATUS_PERIOD_MS;
        /* 只在周期上报时记录，不打印凭据或业务正文。enqueue 成功不代表 broker 已接收。 */
        ESP_LOGI(TAG, "Status queued: msg_id=%d topic=%s; awaiting PUBACK", id,
                 w->settings.config.publish_topic);
    } else {
        atomic_store(&s_status_dirty, true);
        w->next_status = now_ms() + 1000;
    }
}

void device_mqtt_service_on_conversation_state_changed(void)
{
    atomic_store(&s_status_dirty, true);
}

static void consume_notice(mqtt_worker_t *w, const mqtt_notice_t *event)
{
    if (!w->client) return;
    switch (event->id) {
    case MQTT_EVENT_CONNECTED:
        w->connected = true;
        w->connect_deadline = 0;
        w->retry.auth_failures = 0;
        if (w->net_active) {
            wifi_service_set_net_active(false);
            w->net_active = false;
        }
        ESP_LOGI(TAG, "MQTT connected: client_id=%s username=%s (3.1.1, TLS)",
                 w->settings.config.client_id, w->settings.config.username);
        w->subscribe_id = esp_mqtt_client_subscribe(w->client, w->settings.config.subscribe_topic, 1);
        w->subscription_deadline = now_ms() + 10000;
        w->next_status = 0;
        if (w->subscribe_id < 0) connection_failed(w, 0);
        break;
    case MQTT_EVENT_SUBSCRIBED:
        if (event->msg_id != w->subscribe_id) break;
        w->subscription_deadline = 0;
        if (event->code < 0) {
            w->subscribed = false;
            w->subscription_rejected = true;
            ESP_LOGE(TAG, "SUBACK rejected: code=%d topic=%s; connection retained, tasks unavailable",
                     event->raw_code, w->settings.config.subscribe_topic);
        } else {
            w->subscription_rejected = false;
            w->subscribed = true;
            ESP_LOGI(TAG, "SUBACK granted QoS=%d: topic=%s", event->code, w->settings.config.subscribe_topic);
            if (event->code != 1)
                ESP_LOGW(TAG, "Broker granted QoS %d despite requested QoS 1", event->code);
        }
        break;
    case MQTT_EVENT_PUBLISHED: {
        if (event->msg_id == w->status_id) {
            ESP_LOGI(TAG, "Status PUBACK: msg_id=%d; next report in %lld ms", event->msg_id,
                     (long long)(w->next_status > now_ms() ? w->next_status - now_ms() : 0));
            w->status_id = -1;
            w->retry.failures = 0;
        }
        if (s_ota_ack.awaiting_puback && event->msg_id == s_ota_ack.msg_id) {
            ESP_LOGI(TAG, "OTA ack PUBACK: ota_id=%s result=%s msg_id=%d",
                     s_ota_ack.ota_id, s_ota_ack.result, event->msg_id);
            s_ota_ack.awaiting_puback = false;
            s_ota_pubacked_msg_id = event->msg_id;
        }
        break;
    }
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT error: CONNACK=%d tls=%d verify_flags=0x%x (credentials redacted)",
                 event->code, event->tls_error, (unsigned)event->tls_flags);
        connection_failed(w, event->code);
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected; check network and platform ACL (topics came from handshake)");
        connection_failed(w, 0);
        break;
    default: break;
    }
}

static void start_client(mqtt_worker_t *w)
{
    multi_heap_info_t info;
    heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "MQTT start heap: internal free=%u largest=%u min=%u",
             (unsigned)info.total_free_bytes, (unsigned)info.largest_free_block,
             (unsigned)info.minimum_free_bytes);
#ifdef DEVICE_MQTT_HAS_CA
    const char *certificate = mqtt_ca;
#else
    const char *certificate = NULL;
#endif
    if (!certificate) return; /* init 已拒绝启动；保留完整代码的编译检查。 */
    const device_mqtt_configuration_t *c = &w->settings.config;
    esp_mqtt_client_config_t config = {
        .broker.address.uri = c->endpoint,
        .broker.verification.certificate = certificate,
        .broker.verification.skip_cert_common_name_check = false,
        .credentials.client_id = c->client_id,
        .credentials.username = c->username,
        .credentials.authentication.password = c->password,
        .session.protocol_ver = MQTT_PROTOCOL_V_3_1_1,
        .session.keepalive = 60,
        .session.disable_clean_session = false,
        .network.disable_auto_reconnect = true,
        .network.timeout_ms = 10000,
        .task.priority = 3, .task.stack_size = 6144,
        .buffer.size = 1024, .buffer.out_size = 1024,
        .outbox.limit = 16384,
    };
    w->client = esp_mqtt_client_init(&config);
    wifi_service_set_net_active(true);
    w->net_active = true;
    if (!w->client ||
        esp_mqtt_client_register_event(w->client, ESP_EVENT_ANY_ID, mqtt_event, w) != ESP_OK ||
        esp_mqtt_client_start(w->client) != ESP_OK) {
        if (w->client) esp_mqtt_client_destroy(w->client);
        w->client = NULL;
        connection_failed(w, 0);
        return;
    }
    w->connect_deadline = now_ms() + 25000;
}

static void mqtt_worker_step(mqtt_worker_t *w, mqtt_settings_t *next)
{
    consume_result(w);
    persist_state(w);
    xSemaphoreTake(s_settings_lock, portMAX_DELAY);
    bool changed = w->settings.revision != s_settings->revision;
    if (changed) *next = *s_settings;
    xSemaphoreGive(s_settings_lock);
    if (changed) {
        stop_client(w);
        /* 旧连接已收到的消息先归入旧身份，之后才替换回调借用的凭据。 */
        char *payload;
        while (xQueueReceive(s_rx, &payload, 0) == pdTRUE) {
            if (w->settings.configured) consume_task(w, payload);
            free(payload);
        }
        bool new_identity = next->configured &&
            (!memchr(w->pending.device_id, 0, sizeof(w->pending.device_id)) ||
             strcmp(w->pending.device_id, next->config.username));
        bool online_again = next->enabled && next->configured &&
            (!w->settings.enabled || !w->settings.configured || next->epoch != w->settings.epoch ||
             memcmp(&next->config, &w->settings.config, sizeof(next->config)));
        device_handshake_wipe(&w->settings, sizeof(w->settings));
        w->settings = *next;
        device_handshake_wipe(next, sizeof(*next));
        if (new_identity) {
            memset(&w->pending, 0, sizeof(w->pending));
            ++w->identity_serial;
            w->pending_dirty = false;
            w->persist_at = 0;
            w->dispatch_paused = false;
            w->storage_ready = load_pending(w);
            if (!w->storage_ready)
                ESP_LOGE(TAG, "Task storage unavailable/corrupt; notification handoff blocked");
        }
        if (online_again) w->dispatch_paused = false;
        /* 短暂掉网不能解除鉴权熔断，只有真实用户唤醒或重启可以。 */
    }
    unsigned wake = atomic_load(&s_wake_serial);
    if (wake != w->seen_wake) {
        w->seen_wake = wake;
        w->dispatch_paused = false;
        device_mqtt_retry_wake(&w->retry);
    }
    mqtt_notice_t event;
    while (xQueueReceive(s_control, &event, 0) == pdTRUE) consume_notice(w, &event);
    char *payload;
    while (xQueueReceive(s_rx, &payload, 0) == pdTRUE) {
        if (w->settings.configured) consume_task(w, payload);
        free(payload);
    }
    if (!atomic_load(&s_network_active) && w->client) {
        ESP_LOGI(TAG, "Network active paused; stopping MQTT client to free TLS heap");
        stop_client(w);
    }
    if (atomic_exchange(&s_callback_overflow, false)) {
        ESP_LOGE(TAG, "MQTT receive/control queue full; resynchronizing");
        connection_failed(w, 0);
    }
    if ((w->connect_deadline && now_ms() >= w->connect_deadline) ||
        (w->subscription_deadline && now_ms() >= w->subscription_deadline))
        connection_failed(w, 0);
    if (atomic_load(&s_network_active) && w->settings.enabled && w->settings.configured && !w->client &&
        !w->retry.blocked && now_ms() >= w->retry.retry_at_ms) start_client(w);
    persist_state(w);
    publish_status(w);
    if (!atomic_load(&s_dispatch_allowed) && w->active) {
        /* 空闲快照之后用户可能先唤醒。只回收尚在队列、未借出的批次，
         * 等待主任务允许交接后重新合并；主任务已领取的对象不能改动。 */
        device_mqtt_delivery_t *unclaimed = NULL;
        if (xQueueReceive(s_ready, &unclaimed, 0) == pdTRUE) {
            configASSERT(unclaimed == w->active);
            free(unclaimed);
            w->active = NULL;
        }
    }
    if (DEVICE_MQTT_FORWARD_TASK_TO_WS && atomic_load(&s_dispatch_allowed) &&
        w->settings.enabled && w->settings.configured && w->storage_ready &&
        !w->pending_dirty && !w->active && w->pending.count && !w->dispatch_paused) {
        device_mqtt_delivery_t *tasks = device_handshake_alloc(sizeof(*tasks));
        if (tasks) {
            strcpy(tasks->device_id, w->pending.device_id);
            tasks->count = w->pending.count;
            for (unsigned i = 0; i < tasks->count; ++i)
                strcpy(tasks->task_ids[i], w->pending.entries[i].id);
            if (tasks->count && xQueueSend(s_ready, &tasks, 0) == pdTRUE) {
                w->active = tasks;
                w->active_identity_serial = w->identity_serial;
                ESP_LOGI(TAG, "Task notifications ready: count=%u", tasks->count);
            } else free(tasks);
        }
    }
}

static void mqtt_worker(void *arg)
{
    mqtt_worker_t *w = arg;
    /* scratch 在初始化时一次分配；不让已宣布 ready 的 worker 因迟到分配失败退出。 */
    mqtt_settings_t *next = (mqtt_settings_t *)(w + 1);
    while (1) {
        mqtt_worker_step(w, next);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

esp_err_t device_mqtt_service_init(void)
{
    if (s_started) return ESP_OK;
#ifndef DEVICE_MQTT_HAS_CA
    ESP_LOGW(TAG, "MQTT disabled: supply main/certs/device_mqtt_ca.pem and rebuild; TLS verification required");
    return ESP_ERR_NOT_FOUND;
#endif
    s_settings = device_handshake_alloc(sizeof(*s_settings));
    mqtt_worker_t *worker = device_handshake_alloc(sizeof(*worker) + sizeof(mqtt_settings_t));
    s_settings_lock = xSemaphoreCreateMutex();
    s_control = xQueueCreate(MQTT_CONTROL_QUEUE_SIZE, sizeof(mqtt_notice_t));
    s_rx = xQueueCreate(DEVICE_TASK_QUEUE_SIZE, sizeof(char *));
    s_ready = xQueueCreate(1, sizeof(device_mqtt_delivery_t *));
    s_results = xQueueCreate(1, sizeof(mqtt_result_t));
    if (!s_settings || !worker || !s_settings_lock || !s_control || !s_rx || !s_ready || !s_results ||
        xTaskCreatePinnedToCore(mqtt_worker, "device_mqtt", 6144, worker, 2, NULL, 0) != pdPASS) {
        free(worker); free(s_settings); s_settings = NULL;
        if (s_settings_lock) vSemaphoreDelete(s_settings_lock);
        if (s_control) vQueueDelete(s_control);
        if (s_rx) vQueueDelete(s_rx);
        if (s_ready) vQueueDelete(s_ready);
        if (s_results) vQueueDelete(s_results);
        return ESP_ERR_NO_MEM;
    }
    s_worker = worker;
    s_started = true;
    ESP_LOGI(TAG, "MQTT service ready; task wake=%d, pending=%u, playback managed by platform",
             DEVICE_MQTT_FORWARD_TASK_TO_WS, DEVICE_TASK_QUEUE_SIZE);
    return ESP_OK;
}

void device_mqtt_service_poll(bool enabled, unsigned epoch, const device_handshake_response_t *configuration)
{
    if (!s_started) return;
    xSemaphoreTake(s_settings_lock, portMAX_DELAY);
    if (s_settings->epoch != epoch || s_settings->enabled != enabled) {
        s_settings->epoch = epoch;
        s_settings->enabled = enabled;
        s_settings->configured = false;
        device_handshake_wipe(&s_settings->config, sizeof(s_settings->config));
        ++s_settings->revision;
    }
    /* WS token 续期时 NULL 不等于 MQTT 失效；网络/身份变化由 epoch 单独标记。 */
    if (enabled && configuration &&
        (!s_settings->configured || memcmp(&s_settings->config, &configuration->mqtt, sizeof(s_settings->config)))) {
        s_settings->config = configuration->mqtt;
        s_settings->configured = true;
        ++s_settings->revision;
    }
    xSemaphoreGive(s_settings_lock);
}

void device_mqtt_service_on_wake(void) { atomic_fetch_add(&s_wake_serial, 1); }
void device_mqtt_service_set_dispatch_allowed(bool allowed) { atomic_store(&s_dispatch_allowed, allowed); }
void device_mqtt_service_set_network_active(bool active) { atomic_store(&s_network_active, active); }
bool device_mqtt_service_voice_enabled(void) { return s_started && DEVICE_MQTT_FORWARD_TASK_TO_WS; }

device_mqtt_delivery_t *device_mqtt_service_take_tasks(void)
{
    if (!s_started || s_main_delivery) return NULL;
    if (xQueueReceive(s_ready, &s_main_delivery, 0) != pdTRUE) return NULL;
    xSemaphoreTake(s_settings_lock, portMAX_DELAY);
    bool current = s_settings->enabled && s_settings->configured &&
                   !strcmp(s_main_delivery->device_id, s_settings->config.username);
    xSemaphoreGive(s_settings_lock);
    if (!current) { device_mqtt_service_release_tasks(s_main_delivery, false); return NULL; }
    return s_main_delivery;
}

void device_mqtt_service_release_tasks(device_mqtt_delivery_t *tasks, bool handled)
{
    if (!tasks || tasks != s_main_delivery) return;
    mqtt_result_t event = { .tasks = tasks, .handled = handled };
    /* 前一结果未消费就不可能借出下一对象，队列必有空位。 */
    BaseType_t sent = xQueueSend(s_results, &event, 0);
    configASSERT(sent == pdTRUE);
    s_main_delivery = NULL;
}

void device_mqtt_service_report_inbound_failure(const device_mqtt_delivery_t *tasks,
                                                const char *reason, bool retryable)
{
    if (!tasks || !s_started || !tasks->count) return;
    if (!s_worker) return;
    bool available = s_worker->client != NULL && s_worker->settings.configured;
    char publish_topic[sizeof(s_worker->settings.config.publish_topic)];
    if (available) snprintf(publish_topic, sizeof(publish_topic), "%s",
                            s_worker->settings.config.publish_topic);
    if (!available) return;
    char ack_topic[129];
    if (!ack_topic_from_publish(publish_topic, ack_topic, sizeof(ack_topic))) return;

    cJSON *root = cJSON_CreateObject();
    cJSON *ids = root ? cJSON_CreateArray() : NULL;
    bool ok = root && ids;
    for (unsigned i = 0; ok && i < tasks->count; ++i)
        ok = cJSON_AddItemToArray(ids, cJSON_CreateString(tasks->task_ids[i]));
    if (ok) ok = cJSON_AddItemToObject(root, "task_ids", ids);
    if (ok) ok = cJSON_AddBoolToObject(root, "audio_received", retryable);
    if (ok && reason && *reason) ok = cJSON_AddStringToObject(root, "reason", reason);
    if (ok && tasks->jti[0]) ok = cJSON_AddStringToObject(root, "jti", tasks->jti);
    char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
    if (json && strlen(json) < 768) {
        int msg_id = esp_mqtt_client_enqueue(s_worker->client, ack_topic, json, 0, 1, 0, true);
        if (msg_id >= 0) {
            ESP_LOGW(TAG, "Inbound failure reported: task_count=%u reason=%s retryable=%d",
                     tasks->count, reason ? reason : "unavailable", retryable);
        }
    }
    cJSON_free(json);
    cJSON_Delete(ids);
    cJSON_Delete(root);
}

static bool ack_topic_from_publish(const char *publish_topic, char *ack_topic, size_t ack_size)
{
    const char *suffix = strstr(publish_topic, "/status");
    if (!suffix || (size_t)(suffix - publish_topic) >= ack_size) return false;
    size_t prefix = (size_t)(suffix - publish_topic);
    static const char ack_suffix[] = "/ack";
    if (prefix + sizeof(ack_suffix) > ack_size) return false;
    memcpy(ack_topic, publish_topic, prefix);
    memcpy(ack_topic + prefix, ack_suffix, sizeof(ack_suffix));
    return true;
}

bool device_mqtt_service_report_ota_ack(const char *ota_id, const char *ota_result,
                                        const char *firmware_version)
{
    if (!s_started || !s_worker || !ota_id || !ota_id[0] || !ota_result || !ota_result[0] ||
        !firmware_version || !firmware_version[0]) return false;
    bool auto_update = !strcmp(ota_id, MQTT_AUTO_UPDATE_ACK_ID);
    if (!s_worker->client || !s_worker->settings.configured || !s_worker->connected) return false;
    if (!auto_update && s_ota_ack.awaiting_puback) return false;
    char publish_topic[sizeof(s_worker->settings.config.publish_topic)];
    snprintf(publish_topic, sizeof(publish_topic), "%s", s_worker->settings.config.publish_topic);
    char ack_topic[129];
    if (!ack_topic_from_publish(publish_topic, ack_topic, sizeof(ack_topic))) return false;
    cJSON *root = cJSON_CreateObject();
    bool ok = root &&
        cJSON_AddStringToObject(root, "ota_id", ota_id) &&
        cJSON_AddStringToObject(root, "ota_result", ota_result) &&
        cJSON_AddStringToObject(root, "firmware_version", firmware_version);
    char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
    int msg_id = -1;
    if (json && strlen(json) < 768) {
        msg_id = esp_mqtt_client_enqueue(s_worker->client, ack_topic, json, 0, 1, 0, true);
    }
    if (msg_id >= 0) {
        if (auto_update) {
            ESP_LOGI(TAG, "auto_update OTA ack queued: ota_result=%s msg_id=%d", ota_result, msg_id);
        } else {
            s_ota_ack.msg_id = msg_id;
            s_ota_ack.awaiting_puback = true;
            snprintf(s_ota_ack.ota_id, sizeof(s_ota_ack.ota_id), "%s", ota_id);
            snprintf(s_ota_ack.result, sizeof(s_ota_ack.result), "%s", ota_result);
            ESP_LOGI(TAG, "OTA ack queued: ota_id=%s ota_result=%s msg_id=%d; awaiting PUBACK",
                     ota_id, ota_result, msg_id);
        }
    } else {
        ESP_LOGW(TAG, "OTA ack failed: ota_result=%s", ota_result);
    }
    cJSON_free(json);
    cJSON_Delete(root);
    return msg_id >= 0;
}

void device_mqtt_service_report_auto_update_failure(const char *firmware_version)
{
    (void)device_mqtt_service_report_ota_ack(MQTT_AUTO_UPDATE_ACK_ID, "failed",
                                             firmware_version);
}

bool device_mqtt_service_ota_ack_pubacked(int msg_id)
{
    return msg_id >= 0 && s_ota_pubacked_msg_id == msg_id;
}

int device_mqtt_service_current_ota_ack_msg_id(void)
{
    return s_ota_ack.msg_id;
}
