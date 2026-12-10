#include "climate.h"
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static atomic_uint sample;
static atomic_bool valid;
static bool crc_ok(const uint8_t *data)
{
    uint8_t crc=0xff;
    for(int i=0;i<2;i++){
        crc^=data[i];
        for(int bit=0;bit<8;bit++)crc=(crc<<1)^((crc&0x80)?0x31:0);
    }
    return crc==data[2];
}
static void measure(void *arg)
{
    i2c_master_dev_handle_t sensor=arg;
    const uint8_t wake[]={0x35,0x17},read_th[]={0x78,0x66},sleep[]={0xb0,0x98};
    for(;;){
        uint8_t data[6];bool ok=i2c_master_transmit(sensor,wake,2,50)==ESP_OK;
        vTaskDelay(pdMS_TO_TICKS(20));
        ok=ok && i2c_master_transmit(sensor,read_th,2,50)==ESP_OK;
        vTaskDelay(pdMS_TO_TICKS(30));
        ok=ok && i2c_master_receive(sensor,data,sizeof(data),50)==ESP_OK && crc_ok(data) && crc_ok(data+3);
        i2c_master_transmit(sensor,sleep,2,50);
        if(ok)atomic_store(&sample,((uint32_t)data[0]<<24)|((uint32_t)data[1]<<16)|(data[3]<<8)|data[4]);
        atomic_store(&valid,ok);
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
bool climate_read(float *temperature,float *humidity)
{
    if(!atomic_load(&valid))return false;
    unsigned s=atomic_load(&sample);
    *temperature=-45+175.0f*(s>>16)/65536;*humidity=100.0f*(s&65535)/65536;
    return true;
}
void climate_init(i2c_master_bus_handle_t bus)
{
    i2c_device_config_t cfg={.dev_addr_length=I2C_ADDR_BIT_LEN_7,.device_address=0x70,.scl_speed_hz=100000};
    i2c_master_dev_handle_t sensor;
    if(i2c_master_bus_add_device(bus,&cfg,&sensor)==ESP_OK)
        xTaskCreate(measure,"climate",3072,sensor,1,NULL);
}
