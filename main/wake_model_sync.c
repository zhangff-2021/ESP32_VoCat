#include "wake_model_sync.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"

#include "esp_flash.h"

static const char *TAG = "wake_model_sync";

extern const unsigned char _binary_wake_model_bin_start[];
extern const unsigned char _binary_wake_model_bin_end[];

/* 512 字节足够保持 flash 顺序读写吞吐，同时少占 3.5 KB 内部 RAM。 */
#define WAKE_MODEL_WRITE_CHUNK 512

esp_err_t wake_model_sync_from_app(void)
{
    const unsigned char *image = _binary_wake_model_bin_start;
    size_t image_len = (size_t)(_binary_wake_model_bin_end - image);
    if (image_len == 0) {
        ESP_LOGE(TAG, "embedded wake model image is empty");
        return ESP_ERR_INVALID_SIZE;
    }

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "model");
    if (part == NULL) {
        ESP_LOGE(TAG, "model partition not found; wake word will stay on old model");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "model partition %s offset=0x%x size=%u",
             part->label, (unsigned)part->address, (unsigned)part->size);
    if (image_len > part->size) {
        ESP_LOGE(TAG, "embedded wake model %u > model partition %u",
                 (unsigned)image_len, (unsigned)part->size);
        return ESP_ERR_INVALID_SIZE;
    }

    static unsigned char current[WAKE_MODEL_WRITE_CHUNK];
    size_t offset = 0;
    bool matches = true;
    while (offset < image_len) {
        size_t chunk = image_len - offset;
        if (chunk > sizeof(current)) chunk = sizeof(current);
        esp_err_t err = esp_partition_read(part, offset, current, chunk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "read model partition failed at %u: %s",
                     (unsigned)offset, esp_err_to_name(err));
            return err;
        }
        if (memcmp(current, image + offset, chunk) != 0) {
            matches = false;
            break;
        }
        offset += chunk;
    }
    if (matches) {
        ESP_LOGI(TAG, "model partition already matches embedded wake model (%u bytes)",
                 (unsigned)image_len);
        return ESP_OK;
    }

    uint32_t chip_size = 0;
    esp_err_t err = esp_flash_get_size(NULL, &chip_size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "get flash size failed: %s", esp_err_to_name(err));
        return err;
    }
    if ((uint64_t)part->address + image_len > chip_size) {
        ESP_LOGE(TAG, "model image exceeds detected flash size %u", (unsigned)chip_size);
        return ESP_ERR_INVALID_SIZE;
    }

    size_t erase_len = (image_len + 4095u) & ~((size_t)4095u);
    if (erase_len > part->size) erase_len = part->size;
    ESP_LOGI(TAG, "syncing wake model into partition %s (%u bytes)",
             part->label, (unsigned)image_len);
    err = esp_partition_erase_range(part, 0, erase_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "erase model partition failed: %s", esp_err_to_name(err));
        return err;
    }

    offset = 0;
    while (offset < image_len) {
        size_t chunk = image_len - offset;
        if (chunk > sizeof(current)) chunk = sizeof(current);
        memcpy(current, image + offset, chunk);
        err = esp_partition_write(part, offset, current, chunk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "write model partition failed at %u: %s",
                     (unsigned)offset, esp_err_to_name(err));
            return err;
        }
        offset += chunk;
    }

    ESP_LOGI(TAG, "wake model sync complete (%u bytes)", (unsigned)image_len);
    err = esp_partition_read(part, 0, current, 16);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "verify read model partition failed: %s", esp_err_to_name(err));
        return err;
    }
    if (memcmp(current, image, 16) != 0) {
        ESP_LOGE(TAG, "verify model partition mismatch after write");
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "model partition verified at offset 0");
    return ESP_OK;
}
