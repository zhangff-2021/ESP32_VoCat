/**
 * proto_service.c -- Full-duplex gateway protocol frame parser & builder.
 *
 *   鉴权/error 控制连接；speech 边界供待机计时，response 不控制连续收发。
 *   结果使用有界副本，释放 JSON 树后仍有效。
 *
 *   Frame builders are pure snprintf wrappers; Base64 encoding of Opus
 *   happens in ws_service.c (using mbedtls_base64_encode).
 */

#include "proto_service.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include "cJSON.h"

#include "esp_random.h"
#include "esp_timer.h"

/* 先限制递归深度，再交给 cJSON 校验语法；拒绝解码 NUL，避免 ID 截断。 */
static bool safe_structure(const char *json)
{
    int depth = 0;
    bool quoted = false;
    for (const char *p = json; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (quoted && c < 32) return false;
        if (quoted && c == '\\') {
            if (!*++p) return false;
            if (*p == 'u' && strncmp(p + 1, "0000", 4) == 0) return false;
        } else if (c == '"') quoted = !quoted;
        else if (!quoted) {
            if (c == '{' || c == '[') { if (++depth > 12) return false; }
            else if ((c == '}' || c == ']') && --depth < 0) return false;
        }
    }
    return !quoted && depth == 0;
}

/* 同一对象中关键键重复时拒绝，而不是按字段顺序猜测含义。 */
static bool unique_keys(const cJSON *node)
{
    for (const cJSON *child = node->child; child; child = child->next) {
        if (cJSON_IsObject(node))
            for (const cJSON *other = child->next; other; other = other->next)
                if (strcmp(child->string, other->string) == 0) return false;
        if (!unique_keys(child)) return false;
    }
    return true;
}

static bool copy_field(const cJSON *object, const char *key, char *out, size_t size, int *len)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!value || cJSON_IsNull(value)) return true;
    if (!cJSON_IsString(value) || strlen(value->valuestring) >= size) return false;
    strcpy(out, value->valuestring);
    if (len) *len = (int)strlen(out);
    return true;
}

proto_event_t proto_parse_speech_event(const char *json_str)
{
    if (!json_str || !safe_structure(json_str)) return PROTO_EVT_UNKNOWN;
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithOpts(json_str, &end, true);
    if (!root) return PROTO_EVT_UNKNOWN;
    proto_event_t event = PROTO_EVT_UNKNOWN;
    if (cJSON_IsObject(root) && unique_keys(root)) {
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
        if (cJSON_IsString(type)) {
            if (strcmp(type->valuestring, "input_audio_buffer.speech_started") == 0)
                event = PROTO_EVT_SPEECH_STARTED;
            else if (strcmp(type->valuestring, "input_audio_buffer.speech_stopped") == 0)
                event = PROTO_EVT_SPEECH_STOPPED;
        }
    }
    cJSON_Delete(root);
    return event;
}

proto_result_t proto_parse_json(const char *json_str, proto_msg_t *msg)
{
    if (!msg) return PROTO_ERR_INVALID_JSON;
    memset(msg, 0, sizeof(*msg));
    msg->error_code = -1;
    if (!json_str || !safe_structure(json_str)) return PROTO_ERR_INVALID_JSON;
    /* 不使用 cJSON 全局错误指针；网络回调和接收 worker 可并发解析。 */
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithOpts(json_str, &end, true);
    if (!root) return PROTO_ERR_INVALID_JSON;
    proto_result_t result = PROTO_ERR_PARSE_FIELD;
    if (!cJSON_IsObject(root) || !unique_keys(root)) goto done;
    if (!copy_field(root, "type", msg->raw_type, sizeof(msg->raw_type), &msg->raw_type_len)) goto done;
    if (!msg->raw_type[0]) { result = PROTO_ERR_NO_TYPE; goto done; }
    const char *type = msg->raw_type;
    /* 语音回合事件只是可选通知。其 response/工具正文不参与设备收发状态，
     * 不为兼容不同模型强制 response ID、status 或输出数组的结构。 */
    if (strcmp(type, "__proxy_connected__") == 0) {
        msg->evt = PROTO_EVT_PROXY_CONNECTED;
    } else if (strcmp(type, "session.closed") == 0) {
        msg->evt = PROTO_EVT_SESSION_CLOSED;
        const cJSON *reason = cJSON_GetObjectItemCaseSensitive(root, "reason");
        if (cJSON_IsString(reason)) {
            snprintf(msg->session_close_reason, sizeof(msg->session_close_reason), "%s", reason->valuestring);
            msg->session_close_reason_len = (int)strlen(msg->session_close_reason);
        }
    } else if (strcmp(type, "__preconnect_ready__") == 0) {
        msg->evt = PROTO_EVT_PRECONNECT_READY;
        const cJSON *expires = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
        if (cJSON_IsNumber(expires) && expires->valueint > 0 &&
            expires->valueint <= INT_MAX)
            msg->preconnect_expires_in = (uint32_t)expires->valueint;
    } else if (strcmp(type, "input_audio_buffer.speech_started") == 0 ||
               strcmp(type, "conversation.item.input_audio_transcription.started") == 0) {
        msg->evt = PROTO_EVT_SPEECH_STARTED;
    } else if (strcmp(type, "input_audio_buffer.speech_stopped") == 0 ||
               strcmp(type, "conversation.item.input_audio_transcription.completed") == 0) {
        msg->evt = PROTO_EVT_SPEECH_STOPPED;
    } else if (strcmp(type, "response.audio.done") == 0 || strcmp(type, "response.output_audio.done") == 0) {
        msg->evt = PROTO_EVT_RESPONSE_DONE;
    } else if (strcmp(type, "response.done") == 0) {
        msg->evt = PROTO_EVT_RESPONSE_TERMINAL;
    } else if (strcmp(type, "response.cancelled") == 0 || strcmp(type, "response.canceled") == 0) {
        msg->evt = PROTO_EVT_RESPONSE_TERMINAL;
    } else if (strcmp(type, "response.created") == 0) {
        msg->evt = PROTO_EVT_RESPONSE_CREATED;
    } else if (strcmp(type, "response.output_item.added") == 0 || strcmp(type, "response.output_item.done") == 0) {
        msg->evt = PROTO_EVT_RESPONSE_MESSAGE;
    } else if (strcmp(type, "response.function_call_arguments.done") == 0) {
        msg->evt = PROTO_EVT_RESPONSE_TOOL;
    } else if (strcmp(type, "error") == 0) {
        msg->evt = PROTO_EVT_ERROR;
        const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
        if (!error) error = root; /* 兼容旧网关的顶层错误字段。 */
        if (!cJSON_IsObject(error)) goto done;
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
        if (cJSON_IsNumber(code)) msg->error_code = code->valueint;
        else if (!copy_field(error, "code", msg->error_code_text, sizeof(msg->error_code_text), &msg->error_code_text_len)) goto done;
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(error, "message");
        if (message && !cJSON_IsString(message)) goto done;
        if (cJSON_IsString(message)) {
            snprintf(msg->error_msg, sizeof(msg->error_msg), "%s", message->valuestring);
            msg->error_msg_len = (int)strlen(msg->error_msg);
        }
    } else { result = PROTO_ERR_UNKNOWN_TYPE; goto done; }
    result = PROTO_OK;
done:
    cJSON_Delete(root);
    return result;
}

/* ---- builders ---------------------------------------------------------- */
bool proto_is_auth_error(const proto_msg_t *msg)
{
    if (!msg || msg->evt != PROTO_EVT_ERROR) return false;
    if (msg->error_code == 2000 || msg->error_code == 401 || msg->error_code == 403) return true;
    static const char *codes[] = { "invalid_api_key", "api_key_invalid", "invalid_token",
        "token_expired", "authentication_error", "unauthorized", "forbidden" };
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i)
        if (strcmp(msg->error_code_text, codes[i]) == 0) return true;
    return false;
}

size_t proto_build_auth_frame(char *buf, size_t buf_size, const char *token)
{
    if (!buf || !buf_size) return 0;
    buf[0] = 0;
    if (!token || !*token || strlen(token) > PROTO_AUTH_TOKEN_MAX) return 0;
    static const char prefix[] = "{\"type\":\"auth\",\"api_key\":\"";
    size_t length = sizeof(prefix) - 1;
    /* 先测完整长度再写入；转义引号、反斜线和控制字节，失败时不返回半条凭据。 */
    for (const unsigned char *p = (const unsigned char *)token; *p; ++p)
        length += *p < 32 ? 6 : (*p == '"' || *p == '\\') ? 2 : 1;
    length += 2; /* 末尾引号和右花括号，不包含 NUL。 */
    if (buf_size <= length) return 0;
    memcpy(buf, prefix, sizeof(prefix) - 1);
    char *out = buf + sizeof(prefix) - 1;
    static const char hex[] = "0123456789abcdef";
    for (const unsigned char *p = (const unsigned char *)token; *p; ++p) {
        if (*p < 32) {
            *out++ = '\\'; *out++ = 'u'; *out++ = '0'; *out++ = '0';
            *out++ = hex[*p >> 4]; *out++ = hex[*p & 15];
        } else {
            if (*p == '"' || *p == '\\') *out++ = '\\';
            *out++ = (char)*p;
        }
    }
    *out++ = '"'; *out++ = '}'; *out = 0;
    return length;
}

size_t proto_build_preconnect_auth_frame(char *buf, size_t buf_size, const char *token)
{
    size_t length = proto_build_auth_frame(buf, buf_size, token);
    if (!length) return 0;
    static const char suffix[] = ",\"preconnect\":true}";
    size_t needed = length - 1 + sizeof(suffix) - 1;
    if (buf_size <= needed) { buf[0] = 0; return 0; }
    memcpy(buf + length - 1, suffix, sizeof(suffix) - 1);
    buf[needed] = 0;
    return needed;
}

size_t proto_build_reminder_auth_frame(char *buf, size_t buf_size, const char *token,
                                       const char *device_id,
                                       const char *const *task_ids, size_t task_count)
{
    if (!buf || !buf_size) return 0;
    buf[0] = 0;
    if (!token || !*token || strlen(token) > PROTO_AUTH_TOKEN_MAX ||
        !device_id || !*device_id || strlen(device_id) > 64 || !task_ids ||
        task_count == 0 || task_count > PROTO_REMINDER_TASK_IDS_MAX) return 0;
    for (size_t i = 0; i < task_count; ++i)
    {
        const char *id = task_ids[i];
        if (!id || !*id || strlen(id) > 128) return 0;
        for (const unsigned char *p = (const unsigned char *)id; *p; ++p)
            if (*p < '0' || *p > '9') return 0;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *ids = cJSON_CreateArray();
    bool ok = root && ids &&
        cJSON_AddStringToObject(root, "type", "auth") &&
        cJSON_AddStringToObject(root, "api_key", token) &&
        cJSON_AddStringToObject(root, "device_id", device_id);
    for (size_t i = 0; ok && i < task_count; ++i) {
        cJSON *id = cJSON_CreateString(task_ids[i]);
        if (!id || !cJSON_AddItemToArray(ids, id)) {
            cJSON_Delete(id);
            ok = false;
        }
    }
    if (ok) {
        ok = cJSON_AddItemToObject(root, "task_ids", ids);
        if (ok) ids = NULL;
    }
    char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
    size_t length = json ? strlen(json) : 0;
    if (!length || length >= buf_size) {
        if (buf_size) buf[0] = 0;
        length = 0;
    } else {
        memcpy(buf, json, length + 1);
    }
    cJSON_free(json);
    cJSON_Delete(ids);
    cJSON_Delete(root);
    return length;
}

size_t proto_build_transfer_auth_frame(char *buf, size_t buf_size, const char *token,
                                       const char *device_id, const char *join_ticket)
{
    if (!buf || !buf_size) return 0;
    buf[0] = 0;
    if (!token || !*token || strlen(token) > PROTO_AUTH_TOKEN_MAX ||
        !device_id || !*device_id || strlen(device_id) > 64 ||
        !join_ticket || strncmp(join_ticket, "v2.", 3) != 0 ||
        strlen(join_ticket) > PROTO_TRANSFER_TICKET_MAX) return 0;
    cJSON *root = cJSON_CreateObject();
    bool ok = root &&
        cJSON_AddStringToObject(root, "type", "auth") &&
        cJSON_AddStringToObject(root, "api_key", token) &&
        cJSON_AddStringToObject(root, "device_id", device_id) &&
        cJSON_AddStringToObject(root, "join_ticket", join_ticket);
      const char *dot = strchr(join_ticket + 3, '.');
      if (!dot || dot == join_ticket + 3 || !dot[1] || strchr(dot + 1, '.')) ok = false;
    char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
    size_t length = json ? strlen(json) : 0;
    if (!length || length >= buf_size) {
        if (buf_size) buf[0] = 0;
        length = 0;
    } else {
        memcpy(buf, json, length + 1);
    }
    cJSON_free(json);
    cJSON_Delete(root);
    return length;
}

static bool transfer_confirm_request_id_valid(const char *id)
{
    if (!id || !*id || strlen(id) > PROTO_TRANSFER_CONFIRM_REQUEST_ID_MAX) return false;
    for (const unsigned char *p = (const unsigned char *)id; *p; ++p)
        if (*p < 0x21 || *p == 0x7f) return false;
    return true;
}

size_t proto_build_transfer_confirm_auth_frame(char *buf, size_t buf_size, const char *token,
                                               const char *device_id, const char *request_id)
{
    if (!buf || !buf_size) return 0;
    buf[0] = 0;
    if (!token || !*token || strlen(token) > PROTO_AUTH_TOKEN_MAX ||
        !device_id || !*device_id || strlen(device_id) > 64 ||
        !transfer_confirm_request_id_valid(request_id)) return 0;
    cJSON *root = cJSON_CreateObject();
    bool ok = root &&
        cJSON_AddStringToObject(root, "type", "auth") &&
        cJSON_AddStringToObject(root, "api_key", token) &&
        cJSON_AddStringToObject(root, "device_id", device_id) &&
        cJSON_AddStringToObject(root, "request_id", request_id);
    char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
    size_t length = json ? strlen(json) : 0;
    if (!length || length >= buf_size) {
        if (buf_size) buf[0] = 0;
        length = 0;
    } else {
        memcpy(buf, json, length + 1);
    }
    cJSON_free(json);
    cJSON_Delete(root);
    return length;
}

size_t proto_build_input_audio_append(char *buf, size_t buf_size,
                                       const char *base64_audio,
                                       const char *event_id)
{
    if (!buf || !base64_audio) return 0;

    char auto_id[32];
    const char *eid = event_id;
    if (!eid || eid[0] == '\0') {
        proto_make_event_id(auto_id, sizeof(auto_id));
        eid = auto_id;
    }
    int n = snprintf(buf, buf_size,
                     "{\"event_id\":\"%s\","
                     "\"type\":\"input_audio_buffer.append\","
                     "\"audio\":\"%s\","
                     "\"encoding\":\"opus\"}",
                     eid, base64_audio);
    return (n > 0 && (size_t)n < buf_size) ? (size_t)n : 0;
}

void proto_make_event_id(char *buf, size_t buf_size)
{
    if (!buf || buf_size < 24) return;
    uint64_t ms = (uint64_t)(esp_timer_get_time() / 1000);
    uint32_t rnd = esp_random();
    snprintf(buf, buf_size, "event_%llu_%06lx",
             (unsigned long long)ms, (unsigned long)(rnd & 0xFFFFFFu));
}

const char *proto_event_name(proto_event_t evt)
{
    switch (evt) {
        case PROTO_EVT_PROXY_CONNECTED: return "PROXY_CONNECTED";
        case PROTO_EVT_PRECONNECT_READY: return "PRECONNECT_READY";
        case PROTO_EVT_ERROR:           return "ERROR";
        case PROTO_EVT_SPEECH_STARTED:  return "SPEECH_STARTED";
        case PROTO_EVT_SPEECH_STOPPED:  return "SPEECH_STOPPED";
        case PROTO_EVT_RESPONSE_DONE:   return "RESPONSE_DONE";
        case PROTO_EVT_RESPONSE_TERMINAL:return "RESPONSE_TERMINAL";
        case PROTO_EVT_RESPONSE_CREATED: return "RESPONSE_CREATED";
        case PROTO_EVT_RESPONSE_TOOL:    return "RESPONSE_TOOL";
        case PROTO_EVT_RESPONSE_MESSAGE: return "RESPONSE_MESSAGE";
        default:                        return "UNKNOWN";
    }
}
