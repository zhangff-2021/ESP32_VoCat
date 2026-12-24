/* OTA升级的纯决策逻辑：NVS 抑制、去重与弹窗条件。无 ESP-IDF 依赖，主机测试共用。 */
#ifndef DEVICE_OTA_POLICY_H
#define DEVICE_OTA_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define DEVICE_OTA_MAX_VERSION 64u
#define DEVICE_OTA_MAX_ID 64u

typedef struct {
    char current_version[DEVICE_OTA_MAX_VERSION + 1];
    char target_version[DEVICE_OTA_MAX_VERSION + 1];
    char deferred_ota_id[DEVICE_OTA_MAX_ID + 1];
    bool has_deferral;
} device_ota_policy_t;

static inline bool device_ota_text_valid(const char *value)
{
    return value && *value;
}

static inline void device_ota_policy_clear_deferral(device_ota_policy_t *policy)
{
    policy->has_deferral = false;
    policy->deferred_ota_id[0] = 0;
    policy->current_version[0] = 0;
    policy->target_version[0] = 0;
}

static inline bool device_ota_policy_is_deferred(const device_ota_policy_t *policy,
                                                  const char *current_version,
                                                  const char *target_version)
{
    return policy->has_deferral &&
           !strcmp(policy->current_version, current_version) &&
           !strcmp(policy->target_version, target_version);
}

static inline void device_ota_policy_defer(device_ota_policy_t *policy,
                                           const char *current_version,
                                           const char *target_version,
                                           const char *ota_id)
{
    policy->has_deferral = true;
    snprintf(policy->current_version, sizeof(policy->current_version), "%s", current_version);
    snprintf(policy->target_version, sizeof(policy->target_version), "%s", target_version);
    snprintf(policy->deferred_ota_id, sizeof(policy->deferred_ota_id), "%s", ota_id);
}

/* 收到新的 ota_id 或目标版本变化时解除抑制；返回 true 表示调用方需要持久化。 */
static inline bool device_ota_policy_refresh(device_ota_policy_t *policy,
                                             const char *current_version,
                                             const char *target_version,
                                             const char *ota_id)
{
    if (!device_ota_text_valid(current_version) || !device_ota_text_valid(target_version) ||
        !device_ota_text_valid(ota_id) || !strcmp(current_version, target_version)) return false;
    if (policy->has_deferral && strcmp(policy->deferred_ota_id, ota_id) != 0)
    {
        device_ota_policy_clear_deferral(policy);
        return true;
    }
    if (policy->has_deferral && strcmp(policy->target_version, target_version) != 0)
    {
        device_ota_policy_clear_deferral(policy);
        return true;
    }
    return false;
}

static inline bool device_ota_policy_should_prompt(const device_ota_policy_t *policy,
                                                    const char *current_version,
                                                    const char *target_version,
                                                    const char *ota_id,
                                                    bool call_state_idle,
                                                    bool wait_wake)
{
    if (!device_ota_text_valid(current_version) || !device_ota_text_valid(target_version) ||
        !device_ota_text_valid(ota_id) || !strcmp(current_version, target_version)) return false;
    return call_state_idle && wait_wake &&
           !device_ota_policy_is_deferred(policy, current_version, target_version);
}

#endif
