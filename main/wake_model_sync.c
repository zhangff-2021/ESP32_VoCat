#include "wake_model_sync.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"

static const char *TAG = "wake_model_sync";

extern const unsigned char _binary_wake_model_bin_start[];
extern const unsigned char _binary_wake_model_bin_end[];

#define WAKE_MODEL_WRITE_CHUNK 4096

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
        ESP_LOGE(TAG, "model partition not found; wake word will stay on old firmware model");
        return ESP_ERR_NOT_FOUND;
    }
    if (image_len > part->size) {
        ESP_LOGE(TAG, "embedded wake model %u > model partition %u",
                 (unsigned)image_len, (unsigned)part->size);
        return ESP_ERR_INVALID_SIZE;
    }

    unsigned char current[WAKE_MODEL_WRITE_CHUNK];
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

    size_t erase_len = (image_len + 4095) & ~((size_t)4095);
    if (erase_len > part->size) erase_len = part->size;
    ESP_LOGI(TAG, "syncing wake model into partition %s (%u bytes)",
             part->label, (unsigned)image_len);
    esp_err_t err = esp_partition_erase_range(part, 0, erase_len);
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
    return ESP_OK;
}
