#pragma once
#include <stdint.h>
enum hitch_state { USB_MIC, LISTENING, RECORDING, HEARD, STARTING, WAKE_ERROR };
void wake_task(void *stream);
void wake_ready(void);
void wake_failed(void);
void wake_detected(void);
void screen_task(void *arg);
uint8_t screen_transfer_status(void);
enum hitch_state screen_state(void);
unsigned mic_level(void);
unsigned mic_displayed_level(void);
void request_recording_save(void);
