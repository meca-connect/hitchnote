#pragma once
#include "driver/i2c_master.h"
void climate_init(i2c_master_bus_handle_t bus);
bool climate_read(float *temperature,float *humidity);
