#ifndef DEVICE_OTA_H
#define DEVICE_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

typedef enum {
    DEVICE_OTA_IDLE = 0,
    DEVICE_OTA_DOWNLOADING,
    DEVICE_OTA_WAIT_REFRESH,
    DEVICE_OTA_REBOOTING,
} device_ota_phase_t;

esp_err_t device_ota_init(void);
/* 主任务非阻塞轮询：合并 MQTT/握手待确认通知，决定弹窗、下载与健康检查。 */
void device_ota_poll(bool call_state_idle, bool wait_wake, bool network_available,
                     bool allow_background_http, bool audio_busy);
bool device_ota_is_upgrading(void);
bool device_ota_waiting_ack(void);
bool device_ota_has_pending(void);
const char *device_ota_last_active_id(void);
void device_ota_user_confirm(void);
void device_ota_user_defer(void);
bool device_ota_should_prompt(void);
void device_ota_current_offer(char *version, size_t version_size);
void device_ota_current_error(char *text, size_t size);
bool device_ota_should_show_success(char *version, size_t size);
int device_ota_progress_percent(void);
/* 由主任务在收到新的 ota_available 时调用；不持久化签名 URL。 */
void device_ota_offer(const char *ota_id, const char *version,
                      const char *url, const char *sha256);
/* 由主任务在握手成功后调用；刷新同一 ota_id 的过期签名 URL。 */
void device_ota_refresh_url(const char *ota_id, const char *version,
                            const char *url, const char *sha256);
/* 主动推送工单未收到 succeeded PUBACK 时重试回报；返回是否仍在等待确认。 */
bool device_ota_poll_succeeded_ack(void);

#endif
