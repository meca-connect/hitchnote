#include <string.h>
#include <stdatomic.h>
#include "esp_system.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/usb_serial_jtag_reg.h"
#include "tusb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hitch.h"
#include "standalone.h"

// This recorder uses a fixed ADC gain. Expose no hardware mute or volume controls.
#undef MIC_CTRL
#define MIC_CTRL U32_TO_U8S_LE(0), U32_TO_U8S_LE(0)

static const tusb_desc_device_t device = {
    .bLength = sizeof(tusb_desc_device_t), .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200, .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON, .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = 64, .idVendor = 0x303a, .idProduct = 0x8000,
    .bcdDevice = 0x0302, .iManufacturer = 1, .iProduct = 2, .bNumConfigurations = 1,
};
// One button event to the host; one feature byte from the recorder.
static const uint8_t report[] = {
    0x06,0x00,0xff, 0x09,0x01, 0xa1,0x01, 0x15,0, 0x25,0x7f,
    0x75,8, 0x95,1, 0x09,2, 0x81,2, 0x09,3, 0xb1,2, 0xc0
};
static const uint8_t config[] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0, TUD_CONFIG_DESC_LEN + TUD_AUDIO_DEVICE_DESC_LEN + TUD_HID_DESC_LEN, 0, 200),
    TUD_AUDIO_DESCRIPTOR(0, 4, 0x01, 0x82, 0x81),
    TUD_HID_DESCRIPTOR(2, 0, HID_ITF_PROTOCOL_NONE, sizeof(report), 0x83, 8, 10),
};
uint8_t const *tud_descriptor_device_cb(void) { return (const uint8_t *)&device; }
uint8_t const *tud_descriptor_configuration_cb(uint8_t index) { return config; }
uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance) { return report; }

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t lang)
{
    static const char *strings[] = {"", "Hitch", "Hitch USB Mic", "", "Hitch USB Mic", "Hitch USB Mic", "Hitch USB Mic"};
    static uint16_t out[32];
    if (index >= sizeof(strings)/sizeof(strings[0])) return NULL;
    size_t n = index ? strlen(strings[index]) : 1;
    out[0] = (TUSB_DESC_STRING << 8) | (2 + 2*n);
    if (!index) out[1] = 0x0409;
    else for (size_t i = 0; i < n; i++) out[i+1] = strings[index][i];
    return out;
}

static atomic_uint host_state;
static atomic_uint last_update;
static atomic_uint detector_state = STARTING;
static atomic_uint last_wake;
static atomic_bool has_woken;
static atomic_bool download_pending;
enum { ENTER_USB_DOWNLOADER = 0x42 };
static enum hitch_state recorder_state(void)
{
    if (!tud_mounted() || xTaskGetTickCount() - atomic_load(&last_update) > pdMS_TO_TICKS(3500))
        return USB_MIC;
    return atomic_load(&host_state);
}
void wake_ready(void) { atomic_store(&detector_state, LISTENING); }
void wake_failed(void) { atomic_store(&detector_state, WAKE_ERROR); }
static bool recently_woke(void)
{
    return atomic_load(&has_woken) && xTaskGetTickCount() - atomic_load(&last_wake) < pdMS_TO_TICKS(2000);
}
enum hitch_state screen_state(void)
{
    if (take_busy()) return RECORDING;
    if (atomic_load(&detector_state) != LISTENING) return atomic_load(&detector_state);
    if (recorder_state() == RECORDING) return RECORDING;
    return recently_woke() ? HEARD : LISTENING;
}
void wake_detected(void)
{
    if (take_busy() || atomic_load(&download_pending) || recorder_state() == RECORDING || recently_woke()) return;
    atomic_store(&last_wake, xTaskGetTickCount());
    atomic_store(&has_woken, true);
    if (storage_ready()) { take_start(); return; }
    if (recorder_state() == LISTENING && tud_hid_ready()) {
        const uint8_t wake = 2;
        tud_hid_report(0, &wake, sizeof(wake));
    }
}
static void enter_downloader(void *unused)
{
    // Let the HID control transfer complete before disconnecting the microphone.
    vTaskDelay(pdMS_TO_TICKS(120));
    if (!take_busy() && recorder_state() == LISTENING) {
        tud_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
        // The RTC USB mux survives a CPU reset. Return the internal PHY to Serial/JTAG.
        REG_CLR_BIT(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_HW_USB_PHY_SEL |
                    RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_PAD_ENABLE);
        REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL);
        REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);
        REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
        esp_restart();
    }
    atomic_store(&download_pending, false);
    vTaskDelete(NULL);
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type,
                           uint8_t const *buf, uint16_t len)
{
    if (type != HID_REPORT_TYPE_FEATURE || id != 0 || len != 1) return;
    if (buf[0] <= RECORDING) {
        atomic_store(&host_state, buf[0]);
        atomic_store(&last_update, xTaskGetTickCount());
    } else if (buf[0] == ENTER_USB_DOWNLOADER && !take_busy() && recorder_state() == LISTENING &&
               !atomic_exchange(&download_pending, true)) {
        if (xTaskCreate(enter_downloader, "usb_download", 3072, NULL, 4, NULL) != pdPASS)
            atomic_store(&download_pending, false);
    }
}
uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, uint8_t *buf, uint16_t len)
{
    if (!len) return 0;
    // Polled input exposes display diagnostics; interrupt input still carries KEY and wake events.
    buf[0] = type == HID_REPORT_TYPE_FEATURE ? screen_state() : screen_transfer_status();
    return 1;
}
void request_recording_save(void)
{
    if (take_busy()) { take_stop(); return; }
    const uint8_t save = 1;
    if (recorder_state() == RECORDING && tud_hid_ready())
        tud_hid_report(0, &save, sizeof(save));
}

// Physical USB setup transfers. Only the public status can be read back.
bool tud_vendor_control_xfer_cb(uint8_t port, uint8_t stage, tusb_control_request_t const *req)
{
    static char setup[4096];
    static char status[768];
    if (req->wIndex || req->wValue) return false;
    if (req->bmRequestType == 0xc0 && req->bRequest == 0x51) {
        if (stage != CONTROL_STAGE_SETUP) return true;
        cJSON *object = cJSON_CreateObject();
        if (!object) return false;
        device_status_json(object);
        bool ok = cJSON_PrintPreallocated(object,status,sizeof(status),false);
        cJSON_Delete(object);
        return ok && tud_control_xfer(port,req,status,strlen(status));
    }
    if (req->bmRequestType != 0x40 || req->bRequest != 0x50 || !req->wLength ||
        req->wLength >= sizeof(setup) || take_busy() || recorder_state() == RECORDING) return false;
    if (stage == CONTROL_STAGE_SETUP) return tud_control_xfer(port,req,setup,req->wLength);
    if (stage == CONTROL_STAGE_DATA) {
        setup[req->wLength] = 0;
        bool ok=provision_device(setup,req->wLength);
        memset(setup,0,sizeof(setup));
        return ok;
    }
    return true;
}
