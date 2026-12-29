#include "../main/device_mqtt_protocol.h"
#include "../main/device_handshake.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static const char *message = "{\"task_id\":\"42\",\"kind\":\"reminder\",\"content\":\"该吃午饭了\",\"fire_at\":\"2020-11-03T06:00:00.000Z\"}";
static const char *transfer = "{\"task_id\":\"tr-1\",\"kind\":\"transfer\","
    "\"join_ticket\":\"v2.eyJqIjoiam9pbi1qdGktMSJ9.sig\"}";
static const char *platform_transfer = "{\"kind\":\"transfer\",\"transfer_id\":\"tr-2\","
    "\"task_id\":\"tr-2\",\"room_name\":\"gw-44198986\","
    "\"join_ticket\":\"v2.eyJqIjoiam9pbi1qdGktMiJ9.sig\","
    "\"jti\":\"join-jti-2\",\"expires_at\":\"2026-11-27T02:00:00.000Z\","
    "\"timeout_sec\":30}";
static const char *transfer_confirm = "{\"kind\":\"transfer_confirm\",\"request_id\":\"req-1\","
    "\"caller_display\":\"13800138000\",\"timeout_sec\":20}";

static void parser_checks(void)
{
    device_mqtt_task_t task;
    device_mqtt_ota_t ota;
    const char *ota_payload = "{\"kind\":\"ota_available\",\"ota_id\":\"ota-1\","
        "\"version\":\"1.2.0\",\"url\":\"https://example.com/fw.bin\","
        "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}";
    CHECK(device_mqtt_parse_ota_available(ota_payload, strlen(ota_payload), &ota));
    CHECK(!strcmp(ota.ota_id, "ota-1") && !strcmp(ota.version, "1.2.0"));
    CHECK(!device_mqtt_parse_task(ota_payload, strlen(ota_payload), &task));
    CHECK(!device_mqtt_parse_ota_available(message, strlen(message), &ota));
    CHECK(!device_mqtt_parse_ota_available(ota_payload, 10, &ota));
    CHECK(device_mqtt_parse_task(message, strlen(message), &task));
    CHECK(!strcmp(task.id, "42") && task.kind == DEVICE_TASK_KIND_REMINDER);
    /* 迟到、转义内容和 Unicode 文本可接受，只保留任务 ID。 */
    const char *invalid[] = { "", "{}", "[]", "null", "{\"a\":{}}", "{\"a\":[]}",
        "{\"content\":\"bad\\u0000text\"}", "{\"task_id\":\"a\",\"task_id\":\"b\"}",
        "{\"task_id\":\"task-1\",\"kind\":\"reminder\",\"content\":\"x\",\"fire_at\":\"2020-11-03T06:00:00Z\"}",
        "{\"content\":\"a\n\"}" };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        CHECK(!device_mqtt_parse_task(invalid[i], strlen(invalid[i]), &task));
    for (size_t n = 0; n < strlen(message); ++n) CHECK(!device_mqtt_parse_task(message, n, &task));
    CHECK(!device_mqtt_parse_task(message, DEVICE_TASK_PAYLOAD_MAX + 1, &task));
    CHECK(device_mqtt_parse_task(transfer, strlen(transfer), &task));
    CHECK(task.kind == DEVICE_TASK_KIND_TRANSFER);
    CHECK(!strcmp(task.id, "tr-1") && !strcmp(task.join_ticket, "v2.eyJqIjoiam9pbi1qdGktMSJ9.sig"));
    CHECK(!strcmp(task.jti, "join-jti-1"));
    CHECK(device_mqtt_parse_task(platform_transfer, strlen(platform_transfer), &task));
    CHECK(!strcmp(task.id, "tr-2") && !strcmp(task.join_ticket,
          "v2.eyJqIjoiam9pbi1qdGktMiJ9.sig") && !strcmp(task.jti, "join-jti-2"));
    const char *invalid_transfer = "{\"task_id\":\"tr-1\",\"kind\":\"transfer\","
        "\"join_ticket\":\"bad.payload.sig\"}";
    CHECK(!device_mqtt_parse_task(invalid_transfer, strlen(invalid_transfer), &task));
    /* ADR-0047：确认会话不需要 join_ticket，只读取 request_id、来电显示与确认会话参数。 */
    CHECK(device_mqtt_parse_task(transfer_confirm, strlen(transfer_confirm), &task));
    CHECK(task.kind == DEVICE_TASK_KIND_TRANSFER_CONFIRM);
    CHECK(!strcmp(task.request_id, "req-1") && !strcmp(task.caller_display, "13800138000"));
    CHECK(task.timeout_sec == 20 && !task.join_ticket[0] && !task.id[0]);
    const char *confirm_minimal = "{\"kind\":\"transfer_confirm\",\"request_id\":\"req-2\"}";
    CHECK(device_mqtt_parse_task(confirm_minimal, strlen(confirm_minimal), &task));
    CHECK(task.kind == DEVICE_TASK_KIND_TRANSFER_CONFIRM && !strcmp(task.request_id, "req-2"));
    CHECK(!task.caller_display[0] && task.timeout_sec == 0);
    const char *invalid_confirm[] = {
        "{\"kind\":\"transfer_confirm\"}",
        "{\"kind\":\"transfer_confirm\",\"request_id\":\"\"}",
        "{\"kind\":\"transfer_confirm\",\"request_id\":\"req 1\"}",
        "{\"kind\":\"transfer_confirm\",\"request_id\":\"req\\u0001x\"}",
        "{\"kind\":\"transfer_confirm\",\"request_id\":\"req-1\",\"timeout_sec\":\"20\"}",
        "{\"kind\":\"transfer_confirm\",\"request_id\":\"req-1\",\"timeout_sec\":-1}",
        "{\"kind\":\"transfer_confirm\",\"request_id\":\"req-1\",\"caller_display\":42}",
        "{\"kind\":\"transfer_confirm\",\"request_id\":\"req-1\","
        "\"join_ticket\":\"v2.eyJqIjoieCJ9.sig\"}",
    };
    for (unsigned i = 0; i < sizeof(invalid_confirm) / sizeof(invalid_confirm[0]); ++i)
        CHECK(!device_mqtt_parse_task(invalid_confirm[i], strlen(invalid_confirm[i]), &task));
    char long_id[160], long_request[300];
    memset(long_id, 'a', 129); long_id[129] = 0;
    snprintf(long_request, sizeof(long_request),
             "{\"kind\":\"transfer_confirm\",\"request_id\":\"%s\"}", long_id);
    CHECK(!device_mqtt_parse_task(long_request, strlen(long_request), &task));
    const char *legacy_transfer = "{\"kind\":\"transfer\",\"transfer_id\":\"tr-1\","
        "\"room_name\":\"gw-1\",\"ticket\":\"v2.payload.sig\","
        "\"expires_at\":\"2026-11-22T03:12:40.000Z\",\"timeout_sec\":30}";
    CHECK(!device_mqtt_parse_task(legacy_transfer, strlen(legacy_transfer), &task));
    const char *keys[] = { "task_id", "kind", "content", "fire_at" };
    for (unsigned i = 0; i < 4; ++i) {
        cJSON *json = cJSON_Parse(message);
        cJSON_DeleteItemFromObjectCaseSensitive(json, keys[i]);
        char *text = cJSON_PrintUnformatted(json);
        CHECK(!device_mqtt_parse_task(text, strlen(text), &task));
        free(text); cJSON_Delete(json);
    }
    cJSON *json = cJSON_Parse(message);
    cJSON_ReplaceItemInObjectCaseSensitive(json, "content", cJSON_CreateString("引号\"、换行\n、\\路径"));
    char *text = cJSON_PrintUnformatted(json);
    CHECK(device_mqtt_parse_task(text, strlen(text), &task));
    CHECK(!strcmp(task.id, "42")); free(text); cJSON_Delete(json);
    char trailing[512]; snprintf(trailing, sizeof(trailing), "%s true", message);
    CHECK(!device_mqtt_parse_task(trailing, strlen(trailing), &task));
    snprintf(trailing, sizeof(trailing), "%s \r\n", message);
    CHECK(device_mqtt_parse_task(trailing, strlen(trailing), &task));
}
static void fragment_checks(void)
{
    device_mqtt_assembly_t s = {0};
    size_t total = strlen(message);
    for (size_t split = 1; split < total; ++split) {
        CHECK(device_mqtt_assemble(&s, true, total, 0, message, split) == DEVICE_MQTT_FRAGMENT_MORE);
        CHECK(device_mqtt_assemble(&s, false, total, split, message + split, total - split) == DEVICE_MQTT_FRAGMENT_COMPLETE);
        CHECK(!strcmp(s.data, message));
    }
    CHECK(device_mqtt_assemble(&s, false, total, 0, message, total) == DEVICE_MQTT_FRAGMENT_REJECTED);
    CHECK(device_mqtt_assemble(&s, true, 4097, 0, message, 1) == DEVICE_MQTT_FRAGMENT_REJECTED);
    CHECK(device_mqtt_assemble(&s, true, total, 0, message, 20) == DEVICE_MQTT_FRAGMENT_MORE);
    CHECK(device_mqtt_assemble(&s, true, total, 19, message + 19, 2) == DEVICE_MQTT_FRAGMENT_REJECTED);
    CHECK(device_mqtt_assemble(&s, true, total, 0, message, 20) == DEVICE_MQTT_FRAGMENT_MORE);
    CHECK(device_mqtt_assemble(&s, true, total + 1, 20, message + 20, 2) == DEVICE_MQTT_FRAGMENT_REJECTED);
    CHECK(device_mqtt_assemble(&s, true, 1, 0, "\0", 1) == DEVICE_MQTT_FRAGMENT_REJECTED);
    CHECK(device_mqtt_assemble(&s, true, total, 0, message, total) == DEVICE_MQTT_FRAGMENT_COMPLETE);
}
static void retry_checks(void)
{
    for (unsigned seed = 0; seed < 41; ++seed) {
        device_mqtt_retry_t s = {0};
        for (unsigned i = 0; i < 100; ++i) {
            device_mqtt_retry_failed(&s, 0, 10000, seed);
            CHECK(!s.blocked && s.retry_at_ms >= 10800 && s.retry_at_ms <= 70000);
        }
    }
    device_mqtt_retry_t s = {0};
    for (unsigned i = 1; i <= 5; ++i) {
        device_mqtt_retry_failed(&s, 5, 100, 20);
        CHECK(s.blocked == (i == 5) && s.auth_failures == i);
    }
    device_mqtt_retry_wake(&s); CHECK(!s.blocked && !s.auth_failures && !s.retry_at_ms);
    unsigned char codes[] = {0,1,2,128,3,255};
    for (unsigned i = 0; i < 6; ++i) CHECK(device_mqtt_suback(codes+i, 1) == (i < 3 ? (int)i : -1));
    CHECK(device_mqtt_suback(codes, 2) == -1 && device_mqtt_suback(NULL, 1) == -1);
}
int main(void)
{
    parser_checks(); fragment_checks(); retry_checks();
    printf("Device MQTT protocol: %u checks passed\n", checks);
    return 0;
}
