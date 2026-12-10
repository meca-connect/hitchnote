#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "cJSON.h"

#define TAKE_ROOT "/sd/HITCH"
#define CHUNK_BYTES (30u * 16000u * 2u)
typedef struct {
    char id[9];
    unsigned chunks, transcripts;
    uint32_t bytes;
    bool finished, uncertain;
} take_info_t;

void storage_init(void);
bool storage_ready(void);
bool take_busy(void);
bool take_start(void);
void take_stop(void);
void take_samples(const int16_t *samples, size_t bytes);
bool take_info(const char *id, take_info_t *out);
const char *take_error(void);
void wav_header(uint8_t header[44], uint32_t bytes);
void part_path(char *out, size_t size, const char *id, unsigned part, const char *ext);
bool valid_take(const char *id);
void network_init(void);
cJSON *wifi_choices(void);
bool network_online(void);
bool config_restarting(void);
uint32_t take_seconds(void);
void cloud_init(void);
const char *cloud_status(void);
bool cloud_retry(const char *id);
extern cJSON *hitch_config;
const char *config_text(const char *key);
bool provision_device(const char *json, size_t length);
void device_status_json(cJSON *out);
