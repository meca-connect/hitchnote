#include "pairing.h"
#include "standalone.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"
#include "mbedtls/sha256.h"
#include "freertos/FreeRTOS.h"
#include <string.h>
#include <stdlib.h>

static portMUX_TYPE lock=portMUX_INITIALIZER_UNLOCKED;
static unsigned pin, misses;
static int64_t expires, blocked_until, paired_until;
static unsigned password_misses;
void pairing_toggle(void)
{
    unsigned fresh=100000+esp_random()%900000;
    int64_t now=esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    if(pin && expires>now)pin=0;
    else {pin=fresh;expires=now+120000000;misses=0;}
    portEXIT_CRITICAL(&lock);
}
unsigned pairing_code(void)
{
    int64_t now=esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    unsigned result=now<expires?pin:0;
    portEXIT_CRITICAL(&lock);
    return result;
}
bool pairing_just_completed(void)
{
    int64_t now=esp_timer_get_time();
    portENTER_CRITICAL(&lock);bool visible=now<paired_until;portEXIT_CRITICAL(&lock);
    return visible;
}
static bool consume_pin(const char *value)
{
    if(strlen(value)!=6 || strspn(value,"0123456789")!=6)return false;
    int64_t now=esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    bool active=pin && now<expires;
    bool ok=active && (unsigned)atoi(value)==pin;
    if(ok || (active && ++misses>=5))pin=0;
    portEXIT_CRITICAL(&lock);
    return ok;
}
typedef struct {uint8_t hash[4][32];uint8_t next;} browsers_t;
static bool browsers(browsers_t *list,bool write)
{
    nvs_handle_t h;
    if(nvs_open("hitch",write?NVS_READWRITE:NVS_READONLY,&h)!=ESP_OK)return false;
    size_t size=sizeof(*list);
    esp_err_t e=write?nvs_set_blob(h,"browsers",list,size):nvs_get_blob(h,"browsers",list,&size);
    if(write && e==ESP_OK)e=nvs_commit(h);
    nvs_close(h);
    if(!write && e==ESP_ERR_NVS_NOT_FOUND){memset(list,0,sizeof(*list));return true;}
    return e==ESP_OK && size==sizeof(*list);
}
static int cookie_slot(httpd_req_t *r,browsers_t *list)
{
    char cookies[512];
    if(httpd_req_get_hdr_value_str(r,"Cookie",cookies,sizeof(cookies))!=ESP_OK || !browsers(list,false))return -1;
    char *rest=NULL;
    for(char *c=strtok_r(cookies,";",&rest);c;c=strtok_r(NULL,";",&rest)){
        while(*c==' ')c++;
        if(strncmp(c,"hitch_pair=",11) || strlen(c+11)!=32)continue;
        uint8_t digest[32];mbedtls_sha256((const uint8_t*)c+11,32,digest,0);
        for(unsigned i=0;i<4;i++)if(!memcmp(list->hash[i],digest,32))return (int)i;
    }
    return -1;
}
bool paired_browser(httpd_req_t *r){browsers_t list;return cookie_slot(r,&list)>=0;}
static bool app_request(httpd_req_t *r)
{
    char header[8];
    return httpd_req_get_hdr_value_str(r,"X-Hitchnote",header,sizeof(header))==ESP_OK && !strcmp(header,"1");
}
esp_err_t pair_browser(httpd_req_t *r)
{
    char value[65]={0};
    if(!app_request(r)||!r->content_len||r->content_len>=sizeof(value))
        return httpd_resp_send_err(r,HTTPD_400_BAD_REQUEST,"Invalid sign-in request.");
    for(size_t n=0;n<r->content_len;){
        int got=httpd_req_recv(r,value+n,r->content_len-n);
        if(got<=0)return ESP_FAIL;
        n+=got;
    }
    bool with_pin=consume_pin(value),ok=with_pin;
    if(!ok && strlen(value)>=12 && esp_timer_get_time()>=blocked_until){
        ok=*config_text("access") && !strcmp(value,config_text("access"));
        if(ok)password_misses=0;
        else if(++password_misses>=5){password_misses=0;blocked_until=esp_timer_get_time()+60000000;}
    }
    memset(value,0,sizeof(value));
    if(!ok)return httpd_resp_send_err(r,HTTPD_403_FORBIDDEN,"Check the password or press KEY for a fresh pairing code.");
    browsers_t list;if(!browsers(&list,false))return ESP_FAIL;
    uint8_t random[16];char token[33],cookie[128];esp_fill_random(random,sizeof(random));
    for(unsigned i=0;i<sizeof(random);i++)snprintf(token+2*i,3,"%02x",random[i]);
    mbedtls_sha256((const uint8_t*)token,32,list.hash[list.next%4],0);
    list.next=(list.next+1)%4;
    if(!browsers(&list,true))return httpd_resp_send_err(r,HTTPD_500_INTERNAL_SERVER_ERROR,"Could not remember browser.");
    if(with_pin){
        int64_t until=esp_timer_get_time()+3000000;
        portENTER_CRITICAL(&lock);paired_until=until;portEXIT_CRITICAL(&lock);
    }
    snprintf(cookie,sizeof(cookie),"hitch_pair=%s; Secure; HttpOnly; SameSite=Strict; Path=/; Max-Age=2592000",token);
    httpd_resp_set_hdr(r,"Set-Cookie",cookie);httpd_resp_set_hdr(r,"Cache-Control","no-store");
    return httpd_resp_sendstr(r,"Paired");
}
esp_err_t unpair_browser(httpd_req_t *r)
{
    if(!app_request(r))return httpd_resp_send_err(r,HTTPD_403_FORBIDDEN,"Open the recorder to sign out.");
    browsers_t list;int slot=cookie_slot(r,&list);
    if(slot>=0){memset(list.hash[slot],0,32);if(!browsers(&list,true))return ESP_FAIL;}
    httpd_resp_set_hdr(r,"Set-Cookie","hitch_pair=; Secure; HttpOnly; SameSite=Strict; Path=/; Max-Age=0");
    return httpd_resp_sendstr(r,"Signed out");
}
