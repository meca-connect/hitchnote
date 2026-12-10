#pragma once
#include "standalone.h"
bool notes_process(const take_info_t *take);
bool notes_retry_needed(const char *id);
void notes_retry(const char *id);
FILE *notes_open(const char *id);
