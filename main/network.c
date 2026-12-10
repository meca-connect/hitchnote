#include "standalone.h"
#include "hitch.h"
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_wifi.h"
#include "mdns.h"
#include "esp_timer.h"
#include "climate.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_event.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

cJSON *hitch_config;
static atomic_bool online, restarting, nvs_ready;
static esp_netif_t *station;
static int64_t scan_started;
static atomic_bool scan_complete;
extern void web_start(void);
extern const char *web_status(void);
bool network_online(void){return atomic_load(&online);}
bool config_restarting(void){return atomic_load(&restarting);}
const char *config_text(const char *key)
{
    const char *v=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hitch_config,key));
    return v?v:"";
}
static bool valid_string(cJSON *j,const char *name,size_t min,size_t max)
{
    const char *v=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j,name));
    return v && strlen(v)>=min && strlen(v)<=max;
}
static void reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
}
bool provision_device(const char *json,size_t length)
{
    if(!atomic_load(&nvs_ready) || take_busy() || length>4095 || atomic_exchange(&restarting,true))return false;
    cJSON *j=cJSON_ParseWithLength(json,length);
    bool valid=j && valid_string(j,"wifi",0,32) && valid_string(j,"psk",0,64) &&
               valid_string(j,"access",12,63) && valid_string(j,"key",0,512) &&
               valid_string(j,"cert",1,1800) && valid_string(j,"tlskey",1,500) &&
               valid_string(j,"model",1,100);
    cJSON_Delete(j);
    nvs_handle_t h;
    if(valid && nvs_open("hitch",NVS_READWRITE,&h)==ESP_OK){
        valid=nvs_set_str(h,"config",json)==ESP_OK && nvs_commit(h)==ESP_OK;
        nvs_close(h);
        if(valid && xTaskCreate(reboot_task,"setup_restart",2560,NULL,3,NULL)==pdPASS)return true;
    }
    atomic_store(&restarting,false);return false;
}
void device_status_json(cJSON *j)
{
    cJSON_AddBoolToObject(j,"card",storage_ready());
    cJSON_AddBoolToObject(j,"recording",take_busy());
    cJSON_AddNumberToObject(j,"seconds",take_seconds());
    cJSON_AddNumberToObject(j,"peak",take_busy()?mic_displayed_level():0);
    cJSON_AddBoolToObject(j,"online",network_online());
    float temperature,humidity;
    if(climate_read(&temperature,&humidity)){
        cJSON_AddNumberToObject(j,"celsius",temperature);
        cJSON_AddNumberToObject(j,"humidity",humidity);
    }
    cJSON_AddBoolToObject(j,"configured",hitch_config!=NULL);
    cJSON_AddStringToObject(j,"storage",take_error());
    cJSON_AddStringToObject(j,"transcription",cloud_status());
    cJSON_AddStringToObject(j,"web",web_status());
    esp_netif_ip_info_t ip;
    if(network_online() && station && esp_netif_get_ip_info(station,&ip)==ESP_OK){
        char addr[16];snprintf(addr,sizeof(addr),IPSTR,IP2STR(&ip.ip));cJSON_AddStringToObject(j,"ip",addr);
    }
}
static void wifi_event(void *arg,esp_event_base_t base,int32_t event,void *data)
{
    if(base==WIFI_EVENT && event==WIFI_EVENT_SCAN_DONE)atomic_store(&scan_complete,true);
    if(base==IP_EVENT && event==IP_EVENT_STA_GOT_IP)atomic_store(&online,true);
    if(base==WIFI_EVENT && event==WIFI_EVENT_STA_DISCONNECTED)atomic_store(&online,false);
}
// Trigger the radio asynchronously so a scan never stalls a recording or the web server.
cJSON *wifi_choices(void)
{
    static wifi_ap_record_t records[12];static uint16_t count;
    int64_t now=esp_timer_get_time();
    if(atomic_exchange(&scan_complete,false)){
        count=12;if(esp_wifi_scan_get_ap_records(&count,records)!=ESP_OK)count=0;
    }
    bool searching=false;
    if(!scan_started || now-scan_started>30000000){
        if(esp_wifi_scan_start(NULL,false)==ESP_OK){scan_started=now;searching=true;}
    }else searching=(now-scan_started<4000000 && !count);
    cJSON *result=cJSON_CreateObject(),*names=cJSON_AddArrayToObject(result,"networks");
    for(unsigned i=0;i<count;i++){
        if(!records[i].ssid[0])continue;
        bool duplicate=false;
        for(unsigned k=0;k<i;k++)if(!strcmp((char*)records[i].ssid,(char*)records[k].ssid))duplicate=true;
        if(!duplicate)cJSON_AddItemToArray(names,cJSON_CreateString((char*)records[i].ssid));
    }
    cJSON_AddBoolToObject(result,"searching",searching);return result;
}
static void reconnect_task(void *arg)
{
    for(;;){
        if(!network_online() && *config_text("wifi"))esp_wifi_connect();
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
void network_init(void)
{
    if(nvs_flash_init()!=ESP_OK)return;
    atomic_store(&nvs_ready,true);
    nvs_handle_t h;
    if(nvs_open("hitch",NVS_READONLY,&h)==ESP_OK){
        size_t size=0;
        if(nvs_get_str(h,"config",NULL,&size)==ESP_OK && size<=4096){
            char *value=malloc(size);
            if(value && nvs_get_str(h,"config",value,&size)==ESP_OK)hitch_config=cJSON_Parse(value);
            if(value){memset(value,0,size);free(value);}
        }
        nvs_close(h);
    }
    if(!hitch_config)return;
    if(esp_netif_init()!=ESP_OK || esp_event_loop_create_default()!=ESP_OK)return;
    esp_netif_create_default_wifi_ap();station=esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(station,"hitchnote");
    wifi_init_config_t w=WIFI_INIT_CONFIG_DEFAULT();
    if(esp_wifi_init(&w)!=ESP_OK)return;
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,wifi_event,NULL);
    esp_event_handler_register(IP_EVENT,IP_EVENT_STA_GOT_IP,wifi_event,NULL);
    wifi_config_t ap={.ap={.ssid="HitchNote",.ssid_len=8,.channel=1,.max_connection=3,.authmode=WIFI_AUTH_WPA2_PSK}};
    strlcpy((char*)ap.ap.password,config_text("access"),sizeof(ap.ap.password));
    wifi_config_t sta={0};
    memcpy(sta.sta.ssid,config_text("wifi"),strlen(config_text("wifi")));
    memcpy(sta.sta.password,config_text("psk"),strlen(config_text("psk")));
    if(esp_wifi_set_mode(WIFI_MODE_APSTA)!=ESP_OK || esp_wifi_set_config(WIFI_IF_AP,&ap)!=ESP_OK ||
       esp_wifi_set_config(WIFI_IF_STA,&sta)!=ESP_OK || esp_wifi_start()!=ESP_OK)return;
    esp_sntp_config_t ntp=ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&ntp);
    if(mdns_init()==ESP_OK && mdns_hostname_set("hitchnote")==ESP_OK)
        mdns_service_add("Hitchnote","_https","_tcp",443,NULL,0);
    web_start();cloud_init();
    xTaskCreate(reconnect_task,"wifi_retry",3072,NULL,2,NULL);
}
