/* OTA升级确认策略与 UI 命中规则的主机回归；不连接平台、不写 Flash。 */
#include "../main/device_ota_policy.h"
#include "../main/ui_policy.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)

static void policy_checks(void)
{
    device_ota_policy_t policy = {0};
    CHECK(device_ota_policy_should_prompt(&policy, "1.0.0", "1.2.0", "ota-1", true, true));
    CHECK(!device_ota_policy_should_prompt(&policy, "1.0.0", "1.2.0", "ota-1", false, true));
    CHECK(!device_ota_policy_should_prompt(&policy, "1.0.0", "1.2.0", "ota-1", true, false));

    device_ota_policy_defer(&policy, "1.0.0", "1.2.0", "ota-1");
    CHECK(device_ota_policy_is_deferred(&policy, "1.0.0", "1.2.0"));
    CHECK(!device_ota_policy_should_prompt(&policy, "1.0.0", "1.2.0", "ota-1", true, true));
    CHECK(!device_ota_policy_is_deferred(&policy, "1.1.0", "1.2.0"));

    CHECK(device_ota_policy_refresh(&policy, "1.0.0", "1.2.0", "ota-2"));
    CHECK(!policy.has_deferral);
    CHECK(device_ota_policy_should_prompt(&policy, "1.0.0", "1.2.0", "ota-2", true, true));

    device_ota_policy_defer(&policy, "1.0.0", "1.2.0", "ota-2");
    CHECK(device_ota_policy_refresh(&policy, "1.0.0", "1.3.0", "ota-2"));
    CHECK(!policy.has_deferral);
    CHECK(device_ota_policy_should_prompt(&policy, "1.0.0", "1.3.0", "ota-2", true, true));

    device_ota_policy_clear_deferral(&policy);
    CHECK(!device_ota_policy_refresh(&policy, "1.2.0", "1.2.0", "ota-3"));
    CHECK(!device_ota_policy_should_prompt(&policy, "1.2.0", "1.2.0", "ota-3", true, true));
}

static void ui_checks(void)
{
    CHECK(ui_hit_test(UI_PAGE_OTA_CONFIRM, 100, 250) == UI_ACTION_OTA_DEFER);
    CHECK(ui_hit_test(UI_PAGE_OTA_CONFIRM, 220, 250) == UI_ACTION_OTA_CONFIRM);
    CHECK(ui_hit_test(UI_PAGE_OTA_CONFIRM, 160, 100) == UI_ACTION_NONE);
    CHECK(ui_hit_test(UI_PAGE_CONFIRM, 100, 250) != UI_ACTION_OTA_DEFER);
    CHECK(ui_hit_test(UI_PAGE_CONFIRM, 220, 250) != UI_ACTION_OTA_CONFIRM);
}

int main(void)
{
    policy_checks();
    ui_checks();
    printf("device_ota: %u checks passed\n", checks);
    return 0;
}
