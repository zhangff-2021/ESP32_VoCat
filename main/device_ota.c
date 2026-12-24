/* OTA升级执行器：待确认提示、NVS 抑制、HTTPS 双分区下载、sha256、回滚与健康检查。 */
#include "device_ota.h"
#include "device_ota_policy.h"
#include "device_mqtt_service.h"
#include "device_handshake_service.h"
#include "app_state.h"
#include "event_bus.h"
#include "ui_service.h"
#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_restart.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"

#include <stdio.h>
#include <strings.h>
#include <string.h>

static const char *TAG = "device_ota";
#define OTA_NVS_NAMESPACE "device_ota"
#define OTA_NVS_KEY "deferral_v1"
#define OTA_NVS_LAST_OTA_KEY "last_ota_v1"
#define OTA_HEALTH_CHECK_TIMEOUT_MS 180000LL
#define OTA_URL_INVALID_RETRIES 1u

typedef struct {
    char ota_id[DEVICE_OTA_MAX_ID + 1];
    char version[DEVICE_OTA_MAX_VERSION + 1];
    char url[1025];
    char sha256[65];
} ota_offer_t;

static device_ota_policy_t s_policy;
static char s_last_active_ota_id[DEVICE_OTA_MAX_ID + 1];
static ota_offer_t s_pending;
static ota_offer_t s_active;
static device_ota_phase_t s_phase;
static bool s_confirm_requested, s_defer_requested;
static bool s_should_prompt;
static bool s_url_retry_available;
static int64_t s_health_deadline_ms;
static bool s_rollback_cancelled;
static esp_ota_handle_t s_ota_handle;
static bool s_handle_open;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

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
bool device_ota_has_pending(void) { return s_pending.ota_id[0] != 0; }
const char *device_ota_last_active_id(void) { return s_last_active_ota_id; }

void device_ota_user_confirm(void) { s_confirm_requested = true; }
void device_ota_user_defer(void) { s_defer_requested = true; }

bool device_ota_should_prompt(void) { return s_should_prompt; }

void device_ota_current_offer(char *version, size_t version_size)
{
    if (!version || !version_size) return;
    snprintf(version, version_size, "%s", s_pending.version);
}

esp_err_t device_ota_init(void)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        size_t len = sizeof(s_policy);
        err = nvs_get_blob(handle, OTA_NVS_KEY, &s_policy, &len);
        nvs_close(handle);
        if (err != ESP_OK || len != sizeof(s_policy)) {
            memset(&s_policy, 0, sizeof(s_policy));
        }
        if (nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
            size_t id_len = sizeof(s_last_active_ota_id);
            if (nvs_get_str(handle, OTA_NVS_LAST_OTA_KEY, s_last_active_ota_id, &id_len) != ESP_OK) {
                s_last_active_ota_id[0] = 0;
            }
            nvs_close(handle);
        }
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        ESP_LOGE(TAG, "Running OTA partition unavailable");
        return ESP_ERR_NOT_FOUND;
    }
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        s_health_deadline_ms = now_ms() + OTA_HEALTH_CHECK_TIMEOUT_MS;
        ESP_LOGI(TAG, "Pending verification after OTA reboot; health check timeout=%lld ms",
                 (long long)OTA_HEALTH_CHECK_TIMEOUT_MS);
    }
#endif
    return ESP_OK;
}

static void save_deferral(void)
{
    nvs_handle_t handle = 0;
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return;
    esp_err_t err = ESP_OK;
    if (s_policy.has_deferral) {
        err = nvs_set_blob(handle, OTA_NVS_KEY, &s_policy, sizeof(s_policy));
    } else {
        err = nvs_erase_key(handle, OTA_NVS_KEY);
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    esp_err_t close_err = nvs_close(handle);
    if (err == ESP_OK) err = close_err;
    if (err != ESP_OK) ESP_LOGW(TAG, "Deferral save failed: %s", esp_err_to_name(err));
}

static void save_last_active_ota(const char *ota_id)
{
    if (!ota_id || !ota_id[0] || !strcmp(ota_id, "auto_update")) return;
    snprintf(s_last_active_ota_id, sizeof(s_last_active_ota_id), "%s", ota_id);
    nvs_handle_t handle = 0;
    if (nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return;
    esp_err_t err = nvs_set_str(handle, OTA_NVS_LAST_OTA_KEY, ota_id);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) ESP_LOGW(TAG, "Last active OTA ID save failed: %s", esp_err_to_name(err));
}

static void clear_offer(ota_offer_t *offer)
{
    memset(offer, 0, sizeof(*offer));
}

static void report_result(const char *ota_id, const char *result)
{
    if (ota_id && ota_id[0] && strcmp(ota_id, "auto_update") != 0) {
        device_mqtt_service_report_ota_ack(ota_id, result, esp_app_get_description()->version);
    }
}

static void fail_active(const char *result)
{
    if (s_handle_open) {
        esp_ota_abort(s_ota_handle);
        s_ota_handle = 0;
        s_handle_open = false;
    }
    if (!strcmp(s_active.ota_id, "auto_update")) {
        ESP_LOGE(TAG, "auto_update OTA failed: %s", result);
    }
    report_result(s_active.ota_id, result);
    clear_offer(&s_active);
    clear_offer(&s_pending);
    s_phase = DEVICE_OTA_IDLE;
}

static void start_url_refresh(void)
{
    if (s_url_retry_available) {
        s_url_retry_available = false;
        device_handshake_service_renew_credentials();
    } else {
        ESP_LOGE(TAG, "OTA URL refresh retry exhausted");
        fail_active("failed");
    }
}

static void start_download(bool url_retry_available)
{
    if (s_phase != DEVICE_OTA_IDLE || !s_active.ota_id[0] || !s_active.url[0]) return;
    s_phase = DEVICE_OTA_DOWNLOADING;
    s_url_retry_available = url_retry_available;
    device_ota_policy_clear_deferral(&s_policy);
    save_deferral();
    ESP_LOGI(TAG, "OTA download started: version=%s", s_active.version);
}

static void finish_download(void)
{
    if (s_handle_open) {
        esp_ota_abort(s_ota_handle);
        s_ota_handle = 0;
        s_handle_open = false;
    }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    esp_err_t err = target ? esp_ota_get_partition_sha256(target, actual) : ESP_ERR_NOT_FOUND;
    if (err != ESP_OK || strlen(actual) != 64 || strcasecmp(actual, expected) != 0) {
        ESP_LOGE(TAG, "OTA sha256 mismatch; rejecting write");
        fail_active("failed");
        return;
    }
    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA set boot partition failed: %s", esp_err_to_name(err));
        fail_active("failed");
        return;
    }
    save_last_active_ota(s_active.ota_id);
    ESP_LOGI(TAG, "OTA write complete; restarting to new firmware");
    s_phase = DEVICE_OTA_REBOOTING;
    clear_offer(&s_active);
    clear_offer(&s_pending);
    esp_restart();
}

static bool download_step(void)
{
    esp_http_client_config_t http_config = {
        .url = s_active.url,
        .timeout_ms = 30000,
        .buffer_size = 2048,
        .buffer_size_tx = 512,
    };
    esp_https_ota_config_t ota_config = {
        .http_config = &http_config,
    };
    s_ota_handle = 0;
    s_handle_open = false;
    ESP_LOGI(TAG, "HTTPS OTA request: version=%s", s_active.version);
    esp_err_t err = esp_https_ota_begin(&ota_config, &s_ota_handle);
    if (err == ESP_ERR_HTTP_BASE) {
        ESP_LOGW(TAG, "OTA URL invalid/expired; refreshing handshake");
        start_url_refresh();
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(err));
        fail_active("failed");
        return false;
    }
    s_handle_open = true;
    char expected[65], actual[65];
    snprintf(expected, sizeof(expected), "%s", s_active.sha256);
    while (true) {
        err = esp_https_ota_perform(s_ota_handle);
        if (err != ESP_OK && err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;
        if (err == ESP_OK) break;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA perform failed: %s", esp_err_to_name(err));
        fail_active("failed");
        return false;
    }
    if (!esp_https_ota_is_complete_data_received(s_ota_handle)) {
        ESP_LOGE(TAG, "OTA truncated download");
        fail_active("failed");
        return false;
    }
    const esp_partition_t *partition = esp_ota_get_next_update_partition(NULL);
    if (!partition) {
        ESP_LOGE(TAG, "No inactive OTA partition");
        fail_active("failed");
        return false;
    }
    err = esp_ota_get_partition_sha256(partition, actual);
    if (err != ESP_OK || strlen(actual) != 64 || strcasecmp(actual, expected) != 0) {
        ESP_LOGE(TAG, "OTA sha256 mismatch; rejecting write");
        fail_active("failed");
        return false;
    }
    if (esp_https_ota_finish(s_ota_handle) != ESP_OK) {
        ESP_LOGE(TAG, "OTA finish failed");
        s_ota_handle = 0;
        s_handle_open = false;
        fail_active("failed");
        return false;
    }
    s_ota_handle = 0;
    s_handle_open = false;
    memset(actual, 0, sizeof(actual));
    memset(expected, 0, sizeof(expected));
    finish_download();
    return true;
}

void device_ota_offer(const char *ota_id, const char *version,
                      const char *url, const char *sha256)
{
    if (!ota_id || !ota_id[0] || !version || !version[0] || !url || !url[0] ||
        !sha256 || strlen(sha256) != 64) return;
    if (s_phase != DEVICE_OTA_IDLE || !device_ota_text_valid(ota_id) ||
        !device_ota_text_valid(version) || !device_ota_text_valid(url) ||
        !device_ota_sha256_hex(sha256)) return;
    if (s_pending.ota_id[0] && strcmp(s_pending.ota_id, ota_id) != 0 &&
        s_active.ota_id[0] && strcmp(s_active.ota_id, ota_id) == 0) return;
    if (s_active.ota_id[0] && strcmp(s_active.ota_id, ota_id) == 0)
        device_ota_refresh_url(ota_id, version, url, sha256);
    if (s_pending.ota_id[0] && strcmp(s_pending.ota_id, ota_id) == 0)
        device_ota_refresh_url(ota_id, version, url, sha256);
    if (s_pending.ota_id[0] && strcmp(s_pending.ota_id, ota_id) != 0) {
        device_ota_policy_clear_deferral(&s_policy);
        save_deferral();
    }
    save_last_active_ota(ota_id);
    snprintf(s_pending.ota_id, sizeof(s_pending.ota_id), "%s", ota_id);
    snprintf(s_pending.version, sizeof(s_pending.version), "%s", version);
    snprintf(s_pending.url, sizeof(s_pending.url), "%s", url);
    snprintf(s_pending.sha256, sizeof(s_pending.sha256), "%s", sha256);
    ESP_LOGI(TAG, "OTA offer queued: version=%s", version);
}

void device_ota_refresh_url(const char *ota_id, const char *version,
                            const char *url, const char *sha256)
{
    if (!device_ota_text_valid(ota_id) || !device_ota_text_valid(version) ||
        !device_ota_text_valid(url) || !device_ota_sha256_hex(sha256)) return;
    ota_offer_t *target = NULL;
    if (s_active.ota_id[0] && !strcmp(s_active.ota_id, ota_id)) target = &s_active;
    else if (s_pending.ota_id[0] && !strcmp(s_pending.ota_id, ota_id)) target = &s_pending;
    if (!target) return;
    if (strcmp(target->ota_id, ota_id) == 0 && target->version[0] &&
        strcmp(target->version, version) != 0) {
        device_ota_policy_clear_deferral(&s_policy);
        save_deferral();
    }
    save_last_active_ota(ota_id);
    snprintf(target->url, sizeof(target->url), "%s", url);
    snprintf(target->sha256, sizeof(target->sha256), "%s", sha256);
    snprintf(target->version, sizeof(target->version), "%s", version);
    ESP_LOGI(TAG, "OTA signed URL refreshed");
}

void device_ota_poll(bool call_state_idle, bool wait_wake, bool network_available,
                     bool allow_background_http, bool audio_busy)
{
    const char *current_version = esp_app_get_description()->version;
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    if (s_health_deadline_ms) {
        if (!wait_wake || !call_state_idle || !network_available) {
            if (now_ms() >= s_health_deadline_ms) {
                ESP_LOGE(TAG, "OTA health check timeout; rebooting to trigger rollback");
                esp_restart();
            }
            return;
        }
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            s_health_deadline_ms = 0;
            ESP_LOGI(TAG, "OTA health check passed; rollback cancelled");
            s_rollback_cancelled = true;
        } else {
            ESP_LOGW(TAG, "OTA health check cancel rollback failed: %s", esp_err_to_name(err));
        }
    }
#endif
    if (s_rollback_cancelled && s_last_active_ota_id[0]) {
        report_result(s_last_active_ota_id, "succeeded");
        s_last_active_ota_id[0] = 0;
        nvs_handle_t handle = 0;
        if (nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
            nvs_erase_key(handle, OTA_NVS_LAST_OTA_KEY);
            nvs_commit(handle);
            nvs_close(handle);
        }
    }

    if (s_phase == DEVICE_OTA_DOWNLOADING) {
        if (network_available && allow_background_http && !audio_busy) {
            download_step();
        }
        return;
    }
    if (s_phase == DEVICE_OTA_REBOOTING) return;

    if (!s_pending.ota_id[0] && !s_active.ota_id[0]) {
        const device_handshake_response_t *response =
            device_handshake_service_get_configuration();
        if (response && response->firmware.version[0] &&
            strcmp(response->firmware.version, current_version) != 0 &&
            network_available && allow_background_http && !audio_busy) {
            snprintf(s_active.ota_id, sizeof(s_active.ota_id), "auto_update");
            snprintf(s_active.version, sizeof(s_active.version), "%s", response->firmware.version);
            snprintf(s_active.url, sizeof(s_active.url), "%s", response->firmware.url);
            snprintf(s_active.sha256, sizeof(s_active.sha256), "%s", response->firmware.sha256);
            start_download(true);
            download_step();
        }
        return;
    }

    if (s_confirm_requested) {
        s_confirm_requested = false;
        s_should_prompt = false;
        if (s_pending.ota_id[0]) {
            device_ota_policy_clear_deferral(&s_policy);
            save_deferral();
            s_active = s_pending;
            clear_offer(&s_pending);
            report_result(s_active.ota_id, "accepted");
            save_last_active_ota(s_active.ota_id);
            if (network_available && allow_background_http && !audio_busy) {
                start_download(true);
                download_step();
            } else {
                start_download(true);
                ESP_LOGI(TAG, "OTA deferred until network/audio idle");
            }
        }
        return;
    }
    if (s_defer_requested) {
        s_defer_requested = false;
        s_should_prompt = false;
        if (s_pending.ota_id[0]) {
            device_ota_policy_defer(&s_policy, current_version, s_pending.version, s_pending.ota_id);
            save_deferral();
            report_result(s_pending.ota_id, "deferred");
            clear_offer(&s_pending);
        }
        return;
    }

    if (!s_pending.ota_id[0]) return;
    bool should_prompt = device_ota_policy_should_prompt(
        &s_policy, current_version, s_pending.version, s_pending.ota_id, call_state_idle, wait_wake);
    if (!should_prompt) {
        s_should_prompt = false;
        return;
    }
    s_should_prompt = true;
}

