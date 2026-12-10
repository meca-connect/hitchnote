#pragma once
#include "esp_http_server.h"
void pairing_toggle(void);
unsigned pairing_code(void);
bool pairing_just_completed(void);
bool paired_browser(httpd_req_t *r);
esp_err_t pair_browser(httpd_req_t *r);
esp_err_t unpair_browser(httpd_req_t *r);
