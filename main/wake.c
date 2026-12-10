#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "model_path.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "hitch.h"

enum voice_command { START_TAKE = 1, SAVE_TAKE = 2 };

void wake_task(void *stream)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    char *name = models ? esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_ENGLISH) : NULL;
    const esp_mn_iface_t *mn = name ? esp_mn_handle_from_name(name) : NULL;
    model_iface_data_t *data = mn ? mn->create(name, 6000) : NULL;
    if (!data || esp_mn_commands_alloc(mn, data) != ESP_OK ||
        esp_mn_commands_add(START_TAKE, "HEY HITCH") != ESP_OK ||
        // Map Spanish /oje/ to OW Y EH in MultiNet7's English phoneme alphabet.
        esp_mn_commands_phoneme_add(START_TAKE, "OYE HITCH", "bYf hgp") != ESP_OK ||
        esp_mn_commands_add(START_TAKE, "HITCH START") != ESP_OK ||
        esp_mn_commands_add(SAVE_TAKE, "HITCH STOP") != ESP_OK ||
        esp_mn_commands_update() != NULL) {
        ESP_LOGE("wake", "Could not load the recorder voice commands");
        wake_failed();
        vTaskDelete(NULL);
        return;
    }
    int samples = mn->get_samp_chunksize(data);
    size_t size = samples * sizeof(int16_t);
    int16_t *pcm = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!pcm) {
        wake_failed();
        vTaskDelete(NULL);
        return;
    }
    wake_ready();
    for (;;) {
        size_t filled = 0;
        while (filled < size) {
            filled += xStreamBufferReceive(stream, (uint8_t *)pcm+filled, size-filled, portMAX_DELAY);
        }
        esp_mn_state_t result = mn->detect(data, pcm);
        if (result == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *found = mn->get_results(data);
            if (found && found->num > 0) {
                switch (found->command_id[0]) {
                case START_TAKE: wake_detected(); break;
                case SAVE_TAKE: request_recording_save(); break;
                }
            }
        }
        if (result != ESP_MN_STATE_DETECTING) mn->clean(data);
    }
}
