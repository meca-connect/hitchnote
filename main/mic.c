#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_codec_dev_defaults.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "usb_device_uac.h"
#include "hitch.h"
#include "standalone.h"
#include "climate.h"

static i2s_chan_handle_t rx;
static atomic_uint peak_since_draw;
static atomic_uint displayed_peak;
enum { BLOCK = 160, RING = 2048 };
static int16_t usb_ring[RING];
static uint32_t produced, consumed;
static portMUX_TYPE audio_lock = portMUX_INITIALIZER_UNLOCKED;
static StreamBufferHandle_t wake_audio;

unsigned mic_level(void)
{
    unsigned peak = atomic_exchange(&peak_since_draw, 0);
    atomic_store(&displayed_peak, peak);
    return peak;
}

unsigned mic_displayed_level(void) { return atomic_load(&displayed_peak); }

static void microphones_init(void)
{
    i2c_master_bus_handle_t bus;
    i2c_master_bus_config_t i2c = {
        .i2c_port = I2C_NUM_0, .sda_io_num = 13, .scl_io_num = 14,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c, &bus));
    climate_init(bus);
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_frame_num = 160;
    ESP_ERROR_CHECK(i2s_new_channel(&channel, NULL, &rx));
    i2s_std_config_t audio = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(CONFIG_UAC_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = 16, .bclk = 9, .ws = 45, .din = 10, .dout = I2S_GPIO_UNUSED},
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &audio));
    ESP_ERROR_CHECK(i2s_channel_enable(rx));
    audio_codec_i2c_cfg_t control = {.bus_handle = bus, .addr = ES7210_CODEC_DEFAULT_ADDR};
    es7210_codec_cfg_t adc = {
        .ctrl_if = audio_codec_new_i2c_ctrl(&control),
        // Schematic U10: MIC1 and MIC2 are the capsules. MIC3 is the speaker reference.
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
    };
    ESP_ERROR_CHECK(adc.ctrl_if ? ESP_OK : ESP_FAIL);
    const audio_codec_if_t *codec = es7210_codec_new(&adc);
    ESP_ERROR_CHECK(codec ? ESP_OK : ESP_FAIL);
    esp_codec_dev_sample_info_t format = {.sample_rate = CONFIG_UAC_SAMPLE_RATE, .channel = 2, .bits_per_sample = 16};
    ESP_ERROR_CHECK(codec->set_fs(codec, &format));
    ESP_ERROR_CHECK(codec->enable(codec, true));
    ESP_ERROR_CHECK(codec->set_mic_gain(codec, 24.0f));
}

static void capture_task(void *arg)
{
    int16_t stereo[BLOCK*2], mono[BLOCK];
    for (;;) {
        size_t bytes = 0;
        ESP_ERROR_CHECK(i2s_channel_read(rx, stereo, sizeof(stereo), &bytes, portMAX_DELAY));
        size_t frames = bytes / sizeof(stereo[0]) / 2;
        unsigned peak = 0;
        for (size_t i = 0; i < frames; i++) {
            mono[i] = ((int32_t)stereo[2*i] + stereo[2*i+1]) / 2;
            unsigned amplitude = abs((int)mono[i]);
            if (amplitude > peak) peak = amplitude;
        }
        unsigned previous = atomic_load(&peak_since_draw);
        while (previous < peak && !atomic_compare_exchange_weak(&peak_since_draw, &previous, peak)) {}
        portENTER_CRITICAL(&audio_lock);
        for (size_t i=0; i<frames; i++) usb_ring[produced++ % RING] = mono[i];
        portEXIT_CRITICAL(&audio_lock);
        size_t size = frames * sizeof(mono[0]);
        take_samples(mono, size);
        if (xStreamBufferSpacesAvailable(wake_audio) >= size)
            xStreamBufferSend(wake_audio, mono, size, 0);
    }
}

static esp_err_t read_mono(uint8_t *dest, size_t len, size_t *written, void *ctx)
{
    int16_t *out = (int16_t *)dest;
    size_t frames = len / sizeof(*out);
    portENTER_CRITICAL(&audio_lock);
    uint32_t avail = produced - consumed;
    if (avail > RING) {
        avail = 2*BLOCK;
        consumed = produced - avail;
    }
    size_t count = frames < avail ? frames : avail;
    for (size_t i=0; i<count; i++) out[i] = usb_ring[consumed++ % RING];
    portEXIT_CRITICAL(&audio_lock);
    memset(out+count, 0, (frames-count)*sizeof(*out));
    *written = len;
    return ESP_OK;
}

void app_main(void)
{
    storage_init();
    microphones_init();
    wake_audio = xStreamBufferCreate(16384, BLOCK*sizeof(int16_t));
    ESP_ERROR_CHECK(wake_audio ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(capture_task, "capture", 4096, NULL, 7, NULL, 0) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    uac_device_config_t usb = {.input_cb = read_mono, .mic_itf_num = 1, .spk_itf_num = -1};
    ESP_ERROR_CHECK(uac_device_init(&usb));
    ESP_ERROR_CHECK(xTaskCreate(screen_task, "screen", 4096, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(wake_task, "hey_hitch", 12288, wake_audio, 4, NULL, 1) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    network_init();
}
