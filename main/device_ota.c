/* OTA升级执行器：待确认提示、NVS 抑制、HTTPS 双分区下载、sha256、回滚与健康检查。 */
#include "device_ota.h"
#include "device_ota_policy.h"
#include "device_mqtt_service.h"
#include "device_handshake_service.h"
#include "wifi_service.h"
#include "tls_trust_anchor.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_https_ota.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "psa/crypto.h"

#include <stdio.h>
#include <strings.h>
#include <string.h>

static const char *TAG = "device_ota";
#define OTA_NVS_NAMESPACE "device_ota"
#define OTA_NVS_KEY "deferral_v1"
#define OTA_NVS_LAST_OTA_KEY "last_ota_v1"
#define OTA_NVS_PENDING_ACK_KEY "pending_ack_v1"
#define OTA_AUTO_UPDATE_OTA_ID "auto_update"
#define OTA_HEALTH_CHECK_TIMEOUT_MS 180000LL
#define OTA_REFRESH_TIMEOUT_MS 60000LL
#define OTA_ACK_RETRY_INTERVAL_MS 5000LL
#define OTA_ACK_RETRY_LIMIT 12
#define OTA_DOWNLOAD_STEPS_PER_POLL 8
#define OTA_DOWNLOAD_STALL_TIMEOUT_MS 30000LL
#define OTA_DOWNLOAD_RETRY_LIMIT 3
#define OTA_DOWNLOAD_RETRY_BASE_MS 2000LL
#define OTA_SHA_BUF_SIZE 4096

typedef struct {
    char ota_id[DEVICE_OTA_MAX_ID + 1];
    char version[DEVICE_OTA_MAX_VERSION + 1];
    char url[1025];
    char sha256[65];
    bool is_auto_update;
} ota_offer_t;

typedef struct {
    char ota_id[DEVICE_OTA_MAX_ID + 1];
    char result[16];
    int msg_id;
    int attempts;
    int64_t next_attempt_ms;
} pending_ack_t;

static device_ota_policy_t s_policy;
static char s_last_active_ota_id[DEVICE_OTA_MAX_ID + 1];
static ota_offer_t s_pending;
static ota_offer_t s_active;
static device_ota_phase_t s_phase;
static bool s_confirm_requested, s_defer_requested;
static bool s_should_prompt;
static char s_last_error[32];
static bool s_show_success;
static int64_t s_success_until_ms;
static char s_success_version[DEVICE_OTA_MAX_VERSION + 1];
static bool s_url_retry_available;
static bool s_refresh_completed;
static int64_t s_refresh_deadline_ms;
static char s_auto_failed_version[DEVICE_OTA_MAX_VERSION + 1];
static char s_auto_failed_sha256[65];
static int64_t s_health_deadline_ms;
static bool s_just_cancelled_rollback;
static int s_succeeded_ack_msg_id;
static int64_t s_succeeded_ack_next_ms;
static int s_last_ota_msg_id;
static int s_open_wait_ticks;
static bool s_open_pending;
static int s_download_retries;
static int64_t s_retry_after_ms;
static int s_download_progress;
static bool s_download_net_active;
static bool s_waiting_accepted_ack;
static int s_accepted_ack_msg_id;
static int64_t s_accepted_ack_deadline_ms;
static int s_last_downloaded_bytes;
static int64_t s_last_download_progress_ms;
static esp_https_ota_handle_t s_https_ota;
static volatile int s_http_status;
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_storage;
static pending_ack_t s_pending_ack;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void lock_state(void) { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock_state(void) { if (s_lock) xSemaphoreGive(s_lock); }

static bool device_ota_sha256_hex(const char *value)
{
    if (!value || strlen(value) != 64) return false;
    for (size_t i = 0; i < 64; ++i) {
        char c = value[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool device_ota_is_upgrading(void) { return s_phase != DEVICE_OTA_IDLE; }
bool device_ota_waiting_ack(void) { return s_waiting_accepted_ack; }
bool device_ota_has_pending(void) { return s_pending.ota_id[0] != 0; }
const char *device_ota_last_active_id(void) { return s_last_active_ota_id; }

void device_ota_user_confirm(void) {
    lock_state();
    if (s_show_success) {
        s_show_success = false;
        unlock_state();
        return;
    }
    s_last_error[0] = 0;
    s_confirm_requested = true;
    unlock_state();
}
void device_ota_user_defer(void) {
    lock_state();
    s_last_error[0] = 0;
    s_defer_requested = true;
    unlock_state();
}

bool device_ota_should_prompt(void) { return s_should_prompt; }

void device_ota_current_offer(char *version, size_t version_size)
{
    if (!version || !version_size) return;
    lock_state();
    snprintf(version, version_size, "%s", s_pending.version[0] ? s_pending.version : s_active.version);
    unlock_state();
}
void device_ota_current_error(char *text, size_t size)
{
    if (!text || !size) return;
    lock_state();
    snprintf(text, size, "%s", s_last_error);
    unlock_state();
}
bool device_ota_should_show_success(char *version, size_t size)
{
    lock_state();
    bool show = s_show_success && now_ms() < s_success_until_ms;
    if (!show) s_show_success = false;
    if (show && version && size) snprintf(version, size, "%s", s_success_version);
    unlock_state();
    return show;
}

int device_ota_progress_percent(void)
{
    lock_state();
    int progress = s_download_progress;
    unlock_state();
    return progress;
}

static void save_deferral(void)
{
    nvs_handle_t handle = 0;
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return;
    esp_err_t err;
    if (s_policy.has_deferral) {
        err = nvs_set_blob(handle, OTA_NVS_KEY, &s_policy, sizeof(s_policy));
    } else {
        err = nvs_erase_key(handle, OTA_NVS_KEY);
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) ESP_LOGW(TAG, "Deferral save failed: %s", esp_err_to_name(err));
}

static void save_last_active_ota(const char *ota_id)
{
    if (!ota_id || !ota_id[0] || !strcmp(ota_id, OTA_AUTO_UPDATE_OTA_ID)) return;
    if (!strcmp(s_last_active_ota_id, ota_id)) return;
    snprintf(s_last_active_ota_id, sizeof(s_last_active_ota_id), "%s", ota_id);
    nvs_handle_t handle = 0;
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return;
    esp_err_t err = nvs_set_str(handle, OTA_NVS_LAST_OTA_KEY, ota_id);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) ESP_LOGW(TAG, "Last active OTA ID save failed: %s", esp_err_to_name(err));
}

static void clear_saved_last_ota(void)
{
    s_last_active_ota_id[0] = 0;
    memset(&s_pending_ack, 0, sizeof(s_pending_ack));
    nvs_handle_t handle = 0;
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_erase_key(handle, OTA_NVS_LAST_OTA_KEY);
        nvs_erase_key(handle, OTA_NVS_PENDING_ACK_KEY);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

static void save_pending_ack(const char *ota_id, const char *result)
{
    if (!ota_id || !ota_id[0] || !strcmp(ota_id, OTA_AUTO_UPDATE_OTA_ID)) return;
    nvs_handle_t handle = 0;
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return;
    char encoded[DEVICE_OTA_MAX_ID + 32];
    snprintf(encoded, sizeof(encoded), "%s|%s", result, ota_id);
    esp_err_t err = nvs_set_str(handle, OTA_NVS_PENDING_ACK_KEY, encoded);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) ESP_LOGW(TAG, "Pending OTA ack save failed: %s", esp_err_to_name(err));
}

static void load_pending_ack(void)
{
    nvs_handle_t handle = 0;
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return;
    char encoded[DEVICE_OTA_MAX_ID + 32];
    size_t encoded_len = sizeof(encoded);
    esp_err_t err = nvs_get_str(handle, OTA_NVS_PENDING_ACK_KEY, encoded, &encoded_len);
    nvs_close(handle);
    char *separator = err == ESP_OK ? strchr(encoded, '|') : NULL;
    if (separator && separator != encoded && separator[1] &&
        s_last_active_ota_id[0] &&
        strcmp(separator + 1, s_last_active_ota_id) == 0) {
        snprintf(s_pending_ack.result, sizeof(s_pending_ack.result), "%.*s",
                 (int)(separator - encoded), encoded);
        snprintf(s_pending_ack.ota_id, sizeof(s_pending_ack.ota_id), "%s", separator + 1);
        s_pending_ack.next_attempt_ms = now_ms() + OTA_ACK_RETRY_INTERVAL_MS;
    } else {
        memset(&s_pending_ack, 0, sizeof(s_pending_ack));
    }
}

static bool send_ack_once(const char *ota_id, const char *result)
{
    if (!ota_id || !ota_id[0] || !strcmp(ota_id, OTA_AUTO_UPDATE_OTA_ID)) return false;
    if (!device_mqtt_service_report_ota_ack(ota_id, result, esp_app_get_description()->version)) return false;
    s_last_ota_msg_id = device_mqtt_service_current_ota_ack_msg_id();
    if (!strcmp(result, "accepted")) s_accepted_ack_msg_id = s_last_ota_msg_id;
    save_pending_ack(ota_id, result);
    return true;
}

static void poll_succeeded_ack_locked(void)
{
    if (!s_succeeded_ack_next_ms) return;
    if (device_mqtt_service_ota_ack_pubacked(s_succeeded_ack_msg_id)) {
        s_succeeded_ack_next_ms = 0;
        s_succeeded_ack_msg_id = -1;
        clear_saved_last_ota();
        ESP_LOGI(TAG, "OTA succeeded ack confirmed by broker PUBACK");
        return;
    }
    if (s_pending_ack.ota_id[0] || now_ms() < s_succeeded_ack_next_ms) return;
    if (send_ack_once(s_last_active_ota_id, "succeeded")) {
        s_succeeded_ack_msg_id = s_last_ota_msg_id;
        s_succeeded_ack_next_ms = now_ms() + OTA_ACK_RETRY_INTERVAL_MS;
    }
}

static void flush_pending_ack(bool force)
{
    if (!s_pending_ack.ota_id[0]) return;
    if (!force && now_ms() < s_pending_ack.next_attempt_ms) return;
    if (send_ack_once(s_pending_ack.ota_id, s_pending_ack.result)) {
        if (!strcmp(s_pending_ack.result, "succeeded")) {
            s_succeeded_ack_msg_id = s_last_ota_msg_id;
        }
        memset(&s_pending_ack, 0, sizeof(s_pending_ack));
        return;
    }
    if (++s_pending_ack.attempts >= OTA_ACK_RETRY_LIMIT) {
        ESP_LOGW(TAG, "OTA ack retry exhausted: ota_id=%s result=%s",
                 s_pending_ack.ota_id, s_pending_ack.result);
        memset(&s_pending_ack, 0, sizeof(s_pending_ack));
        return;
    }
    s_pending_ack.next_attempt_ms = now_ms() + OTA_ACK_RETRY_INTERVAL_MS;
}

static void report_result(const char *ota_id, const char *result)
{
    if (!ota_id || !ota_id[0] || !strcmp(ota_id, OTA_AUTO_UPDATE_OTA_ID)) return;
    flush_pending_ack(true);
    if (send_ack_once(ota_id, result)) {
        if (!strcmp(result, "succeeded")) {
            s_succeeded_ack_msg_id = s_last_ota_msg_id;
            s_succeeded_ack_next_ms = now_ms() + OTA_ACK_RETRY_INTERVAL_MS;
        }
        memset(&s_pending_ack, 0, sizeof(s_pending_ack));
        return;
    }
    memset(&s_pending_ack, 0, sizeof(s_pending_ack));
    snprintf(s_pending_ack.ota_id, sizeof(s_pending_ack.ota_id), "%s", ota_id);
    snprintf(s_pending_ack.result, sizeof(s_pending_ack.result), "%s", result);
    s_pending_ack.next_attempt_ms = now_ms() + OTA_ACK_RETRY_INTERVAL_MS;
}

static void close_https_ota(void)
{
    if (s_https_ota) {
        esp_https_ota_abort(s_https_ota);
        s_https_ota = NULL;
    }
}

static void set_download_net_active(bool active)
{
    if (s_download_net_active == active) return;
    s_download_net_active = active;
    (void)wifi_service_set_net_active(active);
}

static bool schedule_download_retry(const char *reason)
{
    if (s_download_retries >= OTA_DOWNLOAD_RETRY_LIMIT) {
        ESP_LOGE(TAG, "OTA download retry exhausted after %d retries: %s",
                 s_download_retries, reason);
        return false;
    }
    s_download_retries++;
    close_https_ota();
    s_open_pending = true;
    s_open_wait_ticks = 0;
    s_retry_after_ms = now_ms() + OTA_DOWNLOAD_RETRY_BASE_MS * s_download_retries;
    ESP_LOGW(TAG, "OTA download retry %d/%d scheduled after %s in %lld ms",
             s_download_retries, OTA_DOWNLOAD_RETRY_LIMIT, reason,
             (long long)(OTA_DOWNLOAD_RETRY_BASE_MS * s_download_retries));
    return true;
}

static void clear_offer(ota_offer_t *offer)
{
    memset(offer, 0, sizeof(*offer));
}

static void remember_auto_failure(void)
{
    if (!s_active.is_auto_update) return;
    snprintf(s_auto_failed_version, sizeof(s_auto_failed_version), "%s", s_active.version);
    snprintf(s_auto_failed_sha256, sizeof(s_auto_failed_sha256), "%s", s_active.sha256);
}

static void fail_active(const char *result)
{
    char failed_ota_id[DEVICE_OTA_MAX_ID + 1];
    snprintf(failed_ota_id, sizeof(failed_ota_id), "%s", s_active.ota_id);
    close_https_ota();
    set_download_net_active(false);
    s_download_progress = 0;
    s_waiting_accepted_ack = false;
    s_accepted_ack_msg_id = -1;
    s_accepted_ack_deadline_ms = 0;
    remember_auto_failure();
    if (s_active.is_auto_update) {
        s_last_error[0] = 0;
        ESP_LOGE(TAG, "auto_update OTA failed: %s", result);
        device_mqtt_service_report_auto_update_failure(esp_app_get_description()->version);
        clear_offer(&s_active);
        clear_offer(&s_pending);
    } else {
        snprintf(s_last_error, sizeof(s_last_error), "升级失败");
        if (s_pending.ota_id[0] == 0) {
            s_pending = s_active;
        }
        clear_offer(&s_active);
    }
    report_result(failed_ota_id, result);
    s_should_prompt = false;
    s_phase = DEVICE_OTA_IDLE;
}

static esp_err_t ota_http_event_handler(esp_http_client_event_t *evt)
{
    if (evt && evt->event_id == HTTP_EVENT_ON_STATUS_CODE && evt->client) {
        s_http_status = esp_http_client_get_status_code(evt->client);
    }
    return ESP_OK;
}

static esp_err_t open_https_ota(void)
{
    close_https_ota();
    s_http_status = 0;
    esp_http_client_config_t http_config = {
        .url = s_active.url,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .buffer_size_tx = 512,
        .event_handler = ota_http_event_handler,
#ifdef DEVICE_PLATFORM_TLS_CA
        .cert_pem = tls_trust_anchor_ca_pem(),
#else
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };
    esp_https_ota_config_t ota_config = { .http_config = &http_config, .buffer_caps = MALLOC_CAP_SPIRAM };
    esp_err_t err = esp_https_ota_begin(&ota_config, &s_https_ota);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_begin failed: %s http_status=%d", esp_err_to_name(err), s_http_status);
        s_https_ota = NULL;
        ESP_LOGW(TAG, "HTTPS OTA begin failed: %s http_status=%d", esp_err_to_name(err), s_http_status);
    }
    return err;
}

static void start_download(bool url_retry_available)
{
    s_phase = DEVICE_OTA_DOWNLOADING;
    s_url_retry_available = url_retry_available;
    s_refresh_completed = false;
    s_open_wait_ticks = 0;
    s_open_pending = true;
    s_download_retries = 0;
    s_retry_after_ms = 0;
    s_download_progress = 0;
    set_download_net_active(true);
    device_ota_policy_clear_deferral(&s_policy);
    save_deferral();
}

static void open_download_now(void)
{
    ESP_LOGI(TAG, "Opening OTA HTTPS after background pause: internal_free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    esp_err_t err = open_https_ota();
    if (err != ESP_OK) {
        if (s_http_status == 403 && s_url_retry_available) {
            s_url_retry_available = false;
            close_https_ota();
            s_refresh_completed = false;
            s_refresh_deadline_ms = now_ms() + OTA_REFRESH_TIMEOUT_MS;
            s_phase = DEVICE_OTA_WAIT_REFRESH;
            device_handshake_service_refresh();
            ESP_LOGW(TAG, "OTA URL rejected (403); refreshing handshake once");
            return;
        }
        if (schedule_download_retry("HTTPS begin failed")) return;
        fail_active("failed");
        return;
    }
    s_open_pending = false;
    s_retry_after_ms = 0;
    s_download_progress = 0;
    s_last_downloaded_bytes = 0;
    s_last_download_progress_ms = now_ms();
    ESP_LOGI(TAG, "OTA download started: version=%s internal_free=%u",
             s_active.version, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

/* 流式哈希非运行分区中实际写入的镜像字节（与 sha256sum firmware.bin 口径一致），不提交 otadata。 */
static bool verify_written_sha256(void)
{
    int image_len = esp_https_ota_get_image_len_read(s_https_ota);
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (image_len <= 0 || !target) {
        ESP_LOGE(TAG, "OTA image length or target partition unavailable: %d", image_len);
        return false;
    }
    uint8_t *buf = malloc(OTA_SHA_BUF_SIZE);
    if (!buf) return false;
    psa_hash_operation_t sha = PSA_HASH_OPERATION_INIT;
    bool ok = psa_hash_setup(&sha, PSA_ALG_SHA_256) == PSA_SUCCESS;
    int remaining = image_len;
    size_t offset = 0;
    while (ok && remaining > 0) {
        size_t chunk = remaining > OTA_SHA_BUF_SIZE ? OTA_SHA_BUF_SIZE : (size_t)remaining;
        if (esp_partition_read(target, offset, buf, chunk) != ESP_OK ||
            psa_hash_update(&sha, buf, chunk) != PSA_SUCCESS) {
            ok = false;
            break;
        }
        offset += chunk;
        remaining -= (int)chunk;
    }
    uint8_t digest[32];
    size_t digest_len = 0;
    if (ok) ok = psa_hash_finish(&sha, digest, sizeof(digest), &digest_len) == PSA_SUCCESS &&
                 digest_len == sizeof(digest);
    psa_hash_abort(&sha);
    free(buf);
    char hex[65];
    for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    if (!ok || strcasecmp(hex, s_active.sha256) != 0) {
        ESP_LOGE(TAG, "OTA sha256 mismatch; refusing to commit boot partition");
        return false;
    }
    return true;
}

static void download_step(void)
{
    if (!s_https_ota) {
        if (s_open_pending) return;
        fail_active("failed");
        return;
    }
    esp_err_t err = ESP_OK;
    for (int i = 0; i < OTA_DOWNLOAD_STEPS_PER_POLL; ++i) {
        err = esp_https_ota_perform(s_https_ota);
        if (esp_https_ota_get_image_len_read(s_https_ota) != s_last_downloaded_bytes) {
            s_last_download_progress_ms = now_ms();
        }
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;
        if (now_ms() - s_last_download_progress_ms > OTA_DOWNLOAD_STALL_TIMEOUT_MS) break;
    }
    int read_bytes = esp_https_ota_get_image_len_read(s_https_ota);
    int image_size = esp_https_ota_get_image_size(s_https_ota);
    if (image_size > 0) {
        int percent = (int)(((int64_t)read_bytes * 100) / image_size);
        if (percent < 0) percent = 0;
        if (percent > 100) percent = 100;
        s_download_progress = percent;
    }
    if (read_bytes != s_last_downloaded_bytes) {
        s_last_downloaded_bytes = read_bytes;
        s_last_download_progress_ms = now_ms();
        if ((read_bytes % (64 * 1024)) < (8 * 1024)) {
            ESP_LOGI(TAG, "OTA progress=%d bytes internal_free=%u",
                     read_bytes, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
    } else if (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS &&
               now_ms() - s_last_download_progress_ms > OTA_DOWNLOAD_STALL_TIMEOUT_MS) {
        ESP_LOGE(TAG, "OTA download stalled >%lld ms at %d bytes; aborting",
                 (long long)OTA_DOWNLOAD_STALL_TIMEOUT_MS, read_bytes);
        if (schedule_download_retry("download stalled")) return;
        fail_active("failed");
        return;
    }
    if (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS) return;
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(s_https_ota)) {
        ESP_LOGE(TAG, "OTA download failed: %s http_status=%d", esp_err_to_name(err), s_http_status);
        if (s_http_status == 403 && s_url_retry_available) {
            close_https_ota();
            s_url_retry_available = false;
            s_refresh_completed = false;
            s_refresh_deadline_ms = now_ms() + OTA_REFRESH_TIMEOUT_MS;
            s_phase = DEVICE_OTA_WAIT_REFRESH;
            device_handshake_service_refresh();
            ESP_LOGW(TAG, "OTA URL rejected (403); refreshing handshake once");
            return;
        }
        if (schedule_download_retry("download failed")) return;
        fail_active("failed");
        return;
    }
    ESP_LOGI(TAG, "OTA download loop finished: err=%s read=%d complete=%d target_len_check_start",
             esp_err_to_name(err), esp_https_ota_get_image_len_read(s_https_ota),
             (int)esp_https_ota_is_complete_data_received(s_https_ota));
    if (!verify_written_sha256()) {
        fail_active("failed");
        return;
    }
    esp_err_t finish_err = esp_https_ota_finish(s_https_ota);
    s_https_ota = NULL;
    if (finish_err != ESP_OK) {
        ESP_LOGE(TAG, "OTA finish failed: %s", esp_err_to_name(finish_err));
        fail_active("failed");
        return;
    }
    save_last_active_ota(s_active.ota_id);
    set_download_net_active(false);
    s_download_progress = 100;
    ESP_LOGI(TAG, "OTA verified and boot partition updated; restarting");
    s_phase = DEVICE_OTA_REBOOTING;
    clear_offer(&s_active);
    clear_offer(&s_pending);
    s_should_prompt = false;
    esp_restart();
}

esp_err_t device_ota_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
    nvs_handle_t handle = 0;
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        size_t len = sizeof(s_policy);
        if (nvs_get_blob(handle, OTA_NVS_KEY, &s_policy, &len) != ESP_OK || len != sizeof(s_policy)) {
            memset(&s_policy, 0, sizeof(s_policy));
        }
        nvs_close(handle);
    }
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        size_t id_len = sizeof(s_last_active_ota_id);
        if (nvs_get_str(handle, OTA_NVS_LAST_OTA_KEY, s_last_active_ota_id, &id_len) != ESP_OK) {
            s_last_active_ota_id[0] = 0;
        }
        nvs_close(handle);
    }
    if (!esp_ota_get_running_partition()) {
        ESP_LOGE(TAG, "Running OTA partition unavailable");
        return ESP_ERR_NOT_FOUND;
    }
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        s_health_deadline_ms = now_ms() + OTA_HEALTH_CHECK_TIMEOUT_MS;
        ESP_LOGI(TAG, "Pending verification after OTA reboot; health check timeout=%lld ms",
                 (long long)OTA_HEALTH_CHECK_TIMEOUT_MS);
        if (device_handshake_service_refresh() == ESP_OK) {
            ESP_LOGI(TAG, "Forced online handshake for OTA health check");
        } else {
            ESP_LOGW(TAG, "Failed to force online handshake for OTA health check");
        }
    }
#endif
    s_succeeded_ack_msg_id = -1;
    s_last_ota_msg_id = -1;
    s_accepted_ack_msg_id = -1;
    load_pending_ack();
    if (s_last_active_ota_id[0] && s_pending_ack.ota_id[0] &&
        !strcmp(s_pending_ack.result, "succeeded") &&
        !strcmp(s_pending_ack.ota_id, s_last_active_ota_id)) {
        s_succeeded_ack_next_ms = now_ms() + OTA_ACK_RETRY_INTERVAL_MS;
        memset(&s_pending_ack, 0, sizeof(s_pending_ack));
    }
    return ESP_OK;
}

static void apply_offer(ota_offer_t *offer)
{
    const char *current_version = esp_app_get_description()->version;
    if (device_ota_policy_refresh(&s_policy, current_version, offer->version, offer->ota_id)) {
        save_deferral();
    }
    if (s_phase == DEVICE_OTA_WAIT_REFRESH && !s_active.is_auto_update &&
        !strcmp(s_active.ota_id, offer->ota_id)) {
        snprintf(s_active.url, sizeof(s_active.url), "%s", offer->url);
        snprintf(s_active.sha256, sizeof(s_active.sha256), "%s", offer->sha256);
        s_refresh_completed = true;
    }
    if (s_active.ota_id[0] && !strcmp(s_active.ota_id, offer->ota_id)) {
        snprintf(s_active.url, sizeof(s_active.url), "%s", offer->url);
        snprintf(s_active.sha256, sizeof(s_active.sha256), "%s", offer->sha256);
        snprintf(s_active.version, sizeof(s_active.version), "%s", offer->version);
        return;
    }
    if (s_pending.ota_id[0] && !strcmp(s_pending.ota_id, offer->ota_id) &&
        !strcmp(s_pending.version, offer->version) && !strcmp(s_pending.url, offer->url) &&
        !strcmp(s_pending.sha256, offer->sha256)) {
        return;
    }
    if (s_pending.ota_id[0] && strcmp(s_pending.ota_id, offer->ota_id) != 0) {
        device_ota_policy_clear_deferral(&s_policy);
        save_deferral();
    }
    save_last_active_ota(offer->ota_id);
    s_pending = *offer;
    ESP_LOGI(TAG, "OTA offer queued: version=%s", offer->version);
}

void device_ota_offer(const char *ota_id, const char *version,
                      const char *url, const char *sha256)
{
    if (!ota_id || !ota_id[0] || !version || !version[0] || !url || !url[0] ||
        strncmp(url, "https://", 8) != 0 || !device_ota_text_valid(ota_id) ||
        !device_ota_text_valid(version) || !device_ota_sha256_hex(sha256)) return;
    if (strcmp(version, esp_app_get_description()->version) == 0) {
        ESP_LOGI(TAG, "Ignoring OTA offer for already running version=%s", version);
        return;
    }
    lock_state();
    if (s_phase != DEVICE_OTA_IDLE && (s_phase != DEVICE_OTA_WAIT_REFRESH ||
        strcmp(s_active.ota_id, ota_id) != 0)) {
        unlock_state();
        return;
    }
    ota_offer_t offer = {0};
    snprintf(offer.ota_id, sizeof(offer.ota_id), "%s", ota_id);
    snprintf(offer.version, sizeof(offer.version), "%s", version);
    snprintf(offer.url, sizeof(offer.url), "%s", url);
    snprintf(offer.sha256, sizeof(offer.sha256), "%s", sha256);
    apply_offer(&offer);
    unlock_state();
}

void device_ota_refresh_url(const char *ota_id, const char *version,
                            const char *url, const char *sha256)
{
    device_ota_offer(ota_id, version, url, sha256);
}

static void poll_health_check(bool call_state_idle, bool wait_wake, bool network_available)
{
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    if (s_health_deadline_ms) {
        const device_handshake_response_t *cfg = device_handshake_service_get_configuration();
        bool healthy = wait_wake && call_state_idle && network_available &&
            device_handshake_service_is_enabled() && !device_handshake_service_is_blocked() &&
            device_handshake_service_has_online_handshake();
        if (healthy) {
            esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            if (err == ESP_OK) {
                s_health_deadline_ms = 0;
                s_just_cancelled_rollback = true;
                s_show_success = true;
                s_success_until_ms = now_ms() + 15000;
                snprintf(s_success_version, sizeof(s_success_version), "%s",
                         esp_app_get_description()->version);
                ESP_LOGI(TAG, "OTA health check passed; rollback cancelled");
            }
        } else if (now_ms() >= s_health_deadline_ms) {
            ESP_LOGE(TAG, "OTA health check timeout; rebooting to trigger rollback");
            esp_restart();
        }
    }
#endif
    if (s_just_cancelled_rollback && s_last_active_ota_id[0] && !s_succeeded_ack_next_ms) {
        if (send_ack_once(s_last_active_ota_id, "succeeded")) {
            s_succeeded_ack_msg_id = s_last_ota_msg_id;
            s_succeeded_ack_next_ms = now_ms() + OTA_ACK_RETRY_INTERVAL_MS;
            s_just_cancelled_rollback = false;
        }
    }
    poll_succeeded_ack_locked();
}

bool device_ota_poll_succeeded_ack(void)
{
    lock_state();
    poll_succeeded_ack_locked();
    bool waiting = s_succeeded_ack_next_ms != 0 || s_pending_ack.ota_id[0] != 0;
    unlock_state();
    return !waiting;
}

void device_ota_poll(bool call_state_idle, bool wait_wake, bool network_available,
                     bool allow_background_http, bool audio_busy)
{
    lock_state();
    poll_health_check(call_state_idle, wait_wake, network_available);
    flush_pending_ack(false);

    if (s_waiting_accepted_ack) {
        if (s_accepted_ack_msg_id >= 0 &&
            device_mqtt_service_ota_ack_pubacked(s_accepted_ack_msg_id)) {
            s_waiting_accepted_ack = false;
            ESP_LOGI(TAG, "OTA accepted ack confirmed by broker PUBACK");
        } else if (now_ms() >= s_accepted_ack_deadline_ms) {
            s_waiting_accepted_ack = false;
            ESP_LOGW(TAG, "OTA accepted ack PUBACK timeout; starting download");
        } else {
            unlock_state();
            return;
        }
    }

    if (s_phase == DEVICE_OTA_WAIT_REFRESH) {
        if (s_refresh_completed) {
            start_download(false);
        } else if (now_ms() >= s_refresh_deadline_ms) {
            ESP_LOGE(TAG, "OTA URL refresh timeout without ota_available");
            fail_active("failed");
        }
        unlock_state();
        return;
    }
    if (s_phase == DEVICE_OTA_DOWNLOADING) {
        bool can_read = network_available && (!s_active.is_auto_update || (allow_background_http && !audio_busy));
        if (can_read && s_open_pending) {
            /* 先让 app_main 断开待机 WSS 与 MQTT，给 HTTPS OTA 的 TLS 握手腾出内部 RAM。 */
            if (s_retry_after_ms && now_ms() < s_retry_after_ms) {
                unlock_state();
                return;
            }
            if (++s_open_wait_ticks >= 5) open_download_now();
        } else if (can_read) {
            download_step();
        }
        unlock_state();
        return;
    }
    if (s_phase == DEVICE_OTA_REBOOTING) {
        unlock_state();
        return;
    }

    const char *current_version = esp_app_get_description()->version;
    if (s_confirm_requested) {
        s_confirm_requested = false;
        s_defer_requested = false;
        s_should_prompt = false;
        if (s_pending.ota_id[0]) {
            device_ota_policy_clear_deferral(&s_policy);
            save_deferral();
            s_active = s_pending;
            clear_offer(&s_pending);
            report_result(s_active.ota_id, "accepted");
            s_waiting_accepted_ack = true;
            s_accepted_ack_deadline_ms = now_ms() + 15000;
            start_download(true);
        }
        unlock_state();
        return;
    }
    if (s_defer_requested) {
        s_defer_requested = false;
        s_should_prompt = false;
        s_last_error[0] = 0;
        if (s_pending.ota_id[0]) {
            device_ota_policy_defer(&s_policy, current_version, s_pending.version, s_pending.ota_id);
            save_deferral();
            report_result(s_pending.ota_id, "deferred");
            clear_offer(&s_pending);
        }
        unlock_state();
        return;
    }

    if (!s_pending.ota_id[0]) {
        const device_handshake_response_t *response = device_handshake_service_get_configuration();
        if (response && response->firmware.version[0] &&
            strcmp(response->firmware.version, current_version) != 0 &&
            !(strcmp(s_auto_failed_version, response->firmware.version) == 0 &&
              strcmp(s_auto_failed_sha256, response->firmware.sha256) == 0) &&
            network_available && allow_background_http && !audio_busy &&
            strncmp(response->firmware.url, "https://", 8) == 0 &&
            device_ota_sha256_hex(response->firmware.sha256)) {
            memset(&s_active, 0, sizeof(s_active));
            snprintf(s_active.ota_id, sizeof(s_active.ota_id), "auto_update");
            snprintf(s_active.version, sizeof(s_active.version), "%s", response->firmware.version);
            snprintf(s_active.url, sizeof(s_active.url), "%s", response->firmware.url);
            snprintf(s_active.sha256, sizeof(s_active.sha256), "%s", response->firmware.sha256);
            s_active.is_auto_update = true;
            start_download(true);
        }
        unlock_state();
        return;
    }

    s_should_prompt = device_ota_policy_should_prompt(
        &s_policy, current_version, s_pending.version, s_pending.ota_id, call_state_idle, wait_wake);
    unlock_state();
}
