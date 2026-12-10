#include "standalone.h"
#include "pairing.h"
#include "notes.h"
#include <dirent.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <ctype.h>
#include "esp_https_server.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

extern const char console_html[] asm("_binary_console_html_start");
static char authorization[128];
static const char *server_status="Offline";
const char *web_status(void){return server_status;}
static bool authorized(httpd_req_t *r)
{
    char value[sizeof(authorization)];
    if(httpd_req_get_hdr_value_str(r,"Authorization",value,sizeof(value))==ESP_OK &&
       strcmp(value,authorization)==0)return true;
    if(paired_browser(r))return true;
    httpd_resp_set_status(r,"401 Unauthorized");
    httpd_resp_sendstr(r,"Pair this browser with Hitchnote.");return false;
}
static esp_err_t json_reply(httpd_req_t *r,cJSON *j)
{
    char *body=cJSON_PrintUnformatted(j);cJSON_Delete(j);
    if(!body)return httpd_resp_send_err(r,HTTPD_500_INTERNAL_SERVER_ERROR,"Out of memory");
    httpd_resp_set_type(r,"application/json");httpd_resp_set_hdr(r,"Cache-Control","no-store");
    esp_err_t result=httpd_resp_sendstr(r,body);free(body);return result;
}
static esp_err_t home(httpd_req_t *r)
{
    httpd_resp_set_hdr(r,"Cache-Control","no-store");
    httpd_resp_set_type(r,"text/html; charset=utf-8");
    httpd_resp_set_hdr(r,"Referrer-Policy","no-referrer");
    httpd_resp_set_hdr(r,"X-Frame-Options","DENY");
    return httpd_resp_sendstr(r,console_html);
}
static esp_err_t status(httpd_req_t *r)
{
    if(!authorized(r))return ESP_OK;
    cJSON *j=cJSON_CreateObject();device_status_json(j);return json_reply(r,j);
}
static esp_err_t sessions(httpd_req_t *r)
{
    if(!authorized(r))return ESP_OK;
    char query[32],v[12];unsigned before=10000000;
    if(httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK &&
       httpd_query_key_value(query,"before",v,sizeof(v))==ESP_OK)before=strtoul(v,NULL,10);
    unsigned newest[20]={0},count=0;
    DIR *d=storage_ready()?opendir(TAKE_ROOT):NULL;
    if(d){
        struct dirent *e;
        while((e=readdir(d))){
            if(!valid_take(e->d_name))continue;
            unsigned n=strtoul(e->d_name+1,NULL,10);
            if(n>=before)continue;
            unsigned at=0;while(at<count && newest[at]>n)at++;
            if(at==20)continue;
            if(count<20)count++;
            memmove(newest+at+1,newest+at,(count-at-1)*sizeof(unsigned));newest[at]=n;
        }closedir(d);
    }
    cJSON *a=cJSON_CreateArray();
    for(unsigned i=0;i<count;i++){
        char id[12];snprintf(id,sizeof(id),"T%07u",newest[i]);
        take_info_t t;if(!take_info(id,&t))continue;
        cJSON *j=cJSON_CreateObject();cJSON_AddItemToArray(a,j);
        cJSON_AddStringToObject(j,"id",id);cJSON_AddNumberToObject(j,"seconds",t.bytes/32000.0);
        cJSON_AddBoolToObject(j,"saved",t.finished);cJSON_AddNumberToObject(j,"parts",t.chunks);
        cJSON_AddNumberToObject(j,"transcribed",t.transcripts);cJSON_AddBoolToObject(j,"retry",t.uncertain||notes_retry_needed(id));
        FILE *notes=notes_open(id);
        if(notes){
            char summary[4096];size_t n=fread(summary,1,sizeof(summary)-1,notes);fclose(notes);summary[n]=0;
            char *line=strchr(summary,'\n');if(line)*line=0;
            cJSON_AddStringToObject(j,"theme",summary);
        }
    }
    return json_reply(r,a);
}
static esp_err_t networks(httpd_req_t *r)
{
    if(!authorized(r))return ESP_OK;
    return json_reply(r,wifi_choices());
}
static bool id_arg(httpd_req_t *r,char id[9])
{
    char q[48];
    return httpd_req_get_url_query_str(r,q,sizeof(q))==ESP_OK &&
           httpd_query_key_value(q,"id",id,9)==ESP_OK && valid_take(id);
}
static esp_err_t text(httpd_req_t *r)
{
    if(!authorized(r))return ESP_OK;
    char id[9],path[80],buf[1024];take_info_t t;
    if(!id_arg(r,id)||!take_info(id,&t))return httpd_resp_send_err(r,HTTPD_404_NOT_FOUND,"Session missing");
    httpd_resp_set_type(r,"text/plain; charset=utf-8");httpd_resp_set_hdr(r,"Cache-Control","no-store");
    if(!strncmp(r->uri,"/notes?",7)){
        FILE *notes=notes_open(id);
        if(!notes)return httpd_resp_sendstr(r,"");
        size_t n;esp_err_t result=ESP_OK;
        while((n=fread(buf,1,sizeof(buf),notes)) && (result=httpd_resp_send_chunk(r,buf,n))==ESP_OK){}
        fclose(notes);if(result!=ESP_OK)return result;
        return httpd_resp_send_chunk(r,NULL,0);
    }
    for(unsigned i=0;i<t.chunks;i++){
        part_path(path,sizeof(path),id,i,"TXT");FILE *f=fopen(path,"rb");if(!f)break;
        size_t n;esp_err_t err=ESP_OK;
        while((n=fread(buf,1,sizeof(buf),f)) && (err=httpd_resp_send_chunk(r,buf,n))==ESP_OK){}
        fclose(f);if(err!=ESP_OK)return err;
        if(httpd_resp_sendstr_chunk(r,"\n")!=ESP_OK)return ESP_FAIL;
    }
    return httpd_resp_send_chunk(r,NULL,0);
}
static bool byte_range(const char *s,uint32_t full,uint32_t *from,uint32_t *end)
{
    if(strncmp(s,"bytes=",6))return false;
    s+=6;char *next;unsigned long start=0,last=full-1;
    if(*s=='-'){
        if(!isdigit((unsigned char)s[1]))return false;
        unsigned long suffix=strtoul(s+1,&next,10);
        if(*next||!suffix)return false;
        start=suffix<full?full-suffix:0;
    }else{
        if(!isdigit((unsigned char)*s))return false;
        start=strtoul(s,&next,10);if(*next!='-')return false;
        if(*++next){if(!isdigit((unsigned char)*next))return false;last=strtoul(next,&next,10);if(*next)return false;}
    }
    if(start>=full || last<start)return false;
    *from=start;*end=last<full?last:full-1;return true;
}
static esp_err_t send_all(httpd_req_t *r,const char *p,size_t n)
{
    while(n){
        int sent=httpd_send(r,p,n);
        if(sent<=0)return ESP_FAIL;
        p+=sent;n-=sent;
    }return ESP_OK;
}
static esp_err_t stream_audio(httpd_req_t *r)
{
    take_info_t t;char id[9];
    if(!id_arg(r,id)||!take_info(id,&t)||!t.finished||!t.bytes)return httpd_resp_send_err(r,HTTPD_404_NOT_FOUND,"Saved audio unavailable");
    uint32_t total=t.bytes+44,from=0,end=total-1;char range[80],headers[384],content_range[96]="";
    bool partial=httpd_req_get_hdr_value_len(r,"Range")>0;
    if(partial){
        if(httpd_req_get_hdr_value_str(r,"Range",range,sizeof(range))!=ESP_OK || !byte_range(range,total,&from,&end)){
            httpd_resp_set_status(r,"416 Range Not Satisfiable");
            snprintf(content_range,sizeof(content_range),"bytes */%lu",(unsigned long)total);
            httpd_resp_set_hdr(r,"Content-Range",content_range);return httpd_resp_send(r,NULL,0);
        }
        snprintf(content_range,sizeof(content_range),"Content-Range: bytes %lu-%lu/%lu\r\n",(unsigned long)from,(unsigned long)end,(unsigned long)total);
    }
    int n=snprintf(headers,sizeof(headers),"HTTP/1.1 %s\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n%sContent-Length: %lu\r\nCache-Control: private, no-store\r\n\r\n",partial?"206 Partial Content":"200 OK",content_range,(unsigned long)(end-from+1));
    if(send_all(r,headers,n)!=ESP_OK)return ESP_FAIL;
    if(from<44){
        uint8_t h[44];wav_header(h,t.bytes);uint32_t bytes=(end<43?end:43)-from+1;
        if(send_all(r,(char*)h+from,bytes)!=ESP_OK)return ESP_FAIL;
        from+=bytes;
    }
    char *buf=malloc(4096);if(!buf)return ESP_FAIL;
    esp_err_t rc=ESP_OK;
    while(from<=end && rc==ESP_OK){
        uint32_t pos=from-44,off=pos%CHUNK_BYTES;char path[80];
        part_path(path,sizeof(path),id,pos/CHUNK_BYTES,"WAV");FILE *f=fopen(path,"rb");
        if(!f){rc=ESP_FAIL;break;}
        if(fseek(f,44+off,SEEK_SET))rc=ESP_FAIL;
        uint32_t left=CHUNK_BYTES-off;if(left>end-from+1)left=end-from+1;
        while(left && rc==ESP_OK){
            size_t wanted=left>4096?4096:left,nread=fread(buf,1,wanted,f);
            if(nread!=wanted || send_all(r,buf,nread)!=ESP_OK)rc=ESP_FAIL;
            else{left-=nread;from+=nread;}
        }fclose(f);
    }
    free(buf);return rc;
}
static atomic_uint streams;
static esp_err_t unavailable(httpd_req_t *r,const char *message)
{
    httpd_resp_set_status(r,"503 Service Unavailable");
    return httpd_resp_sendstr(r,message);
}
static void playback_task(void *arg)
{
    httpd_req_t *r=arg;
    if(stream_audio(r)!=ESP_OK)httpd_sess_trigger_close(r->handle,httpd_req_to_sockfd(r));
    httpd_req_async_handler_complete(r);atomic_fetch_sub(&streams,1);vTaskDelete(NULL);
}
static esp_err_t audio(httpd_req_t *r)
{
    if(!authorized(r))return ESP_OK;
    if(atomic_fetch_add(&streams,1)>=2){
        atomic_fetch_sub(&streams,1);return unavailable(r,"Both playback connections are in use.");
    }
    httpd_req_t *copy=NULL;
    if(httpd_req_async_handler_begin(r,&copy)==ESP_OK && xTaskCreate(playback_task,"playback",4096,copy,2,NULL)==pdPASS)return ESP_OK;
    if(copy)httpd_req_async_handler_complete(copy);
    atomic_fetch_sub(&streams,1);return unavailable(r,"Playback unavailable");
}
static esp_err_t action(httpd_req_t *r)
{
    if(!authorized(r))return ESP_OK;
    char token[8];
    if(httpd_req_get_hdr_value_str(r,"X-Hitchnote",token,sizeof(token))!=ESP_OK || strcmp(token,"1"))
        return httpd_resp_send_err(r,HTTPD_403_FORBIDDEN,"Open the recorder to make changes");
    bool ok=true;
    if(!strcmp(r->uri,"/start"))ok=!config_restarting() && take_start();
    else if(!strcmp(r->uri,"/stop"))take_stop();
    else if(!strcmp(r->uri,"/settings")){
        if(!r->content_len || r->content_len>1024 || take_busy())
            return httpd_resp_send_err(r,HTTPD_400_BAD_REQUEST,"Save the current take and check the settings.");
        char buf[1025];size_t used=0;
        while(used<r->content_len){
            int n=httpd_req_recv(r,buf+used,r->content_len-used);if(n<=0)return ESP_FAIL;used+=n;
        }
        buf[used]=0;cJSON *input=cJSON_Parse(buf),*next=cJSON_Duplicate(hitch_config,true);
        const char *ssid=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(input,"wifi"));
        const char *psk=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(input,"psk"));
        const char *key=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(input,"key"));
        ok=next && ssid && psk && key && (*ssid || *key) && (!*psk || *ssid)
            && (!*key || strncmp(key,"sk-or-",6)==0);
        if(ok && *ssid){cJSON_ReplaceItemInObject(next,"wifi",cJSON_CreateString(ssid));cJSON_ReplaceItemInObject(next,"psk",cJSON_CreateString(psk));}
        if(ok && *key)cJSON_ReplaceItemInObject(next,"key",cJSON_CreateString(key));
        char *json=ok?cJSON_PrintUnformatted(next):NULL;
        ok=json && provision_device(json,strlen(json));
        if(json){memset(json,0,strlen(json));free(json);}
        cJSON_Delete(input);cJSON_Delete(next);memset(buf,0,sizeof(buf));
    }
    else{char id[9];ok=id_arg(r,id)&&cloud_retry(id);}
    if(!ok)return httpd_resp_send_err(r,HTTPD_400_BAD_REQUEST,"Action unavailable");
    return httpd_resp_sendstr(r,"OK");
}
void web_start(void)
{
    const char *cert=config_text("cert"),*key=config_text("tlskey");
    if(!*cert||!*key)return;
    char password[80];snprintf(password,sizeof(password),"hitch:%s",config_text("access"));
    memcpy(authorization,"Basic ",6);size_t used;
    mbedtls_base64_encode((uint8_t*)authorization+6,sizeof(authorization)-7,&used,(uint8_t*)password,strlen(password));
    authorization[6+used]=0;memset(password,0,sizeof(password));
    httpd_ssl_config_t cfg=HTTPD_SSL_CONFIG_DEFAULT();
    cfg.servercert=(const uint8_t*)cert;cfg.servercert_len=strlen(cert)+1;
    cfg.prvtkey_pem=(const uint8_t*)key;cfg.prvtkey_len=strlen(key)+1;
    cfg.httpd.max_uri_handlers=16;cfg.httpd.max_open_sockets=4;cfg.httpd.stack_size=8192;
    cfg.httpd.lru_purge_enable=true;cfg.httpd.recv_wait_timeout=5;cfg.httpd.send_wait_timeout=5;
    httpd_handle_t srv=NULL;
    if(httpd_ssl_start(&srv,&cfg)!=ESP_OK){server_status="HTTPS startup failed";return;}
    httpd_uri_t routes[]={
        {.uri="/networks",.method=HTTP_GET,.handler=networks},
        {.uri="/notes",.method=HTTP_GET,.handler=text},
        {.uri="/pair",.method=HTTP_POST,.handler=pair_browser},{.uri="/unpair",.method=HTTP_POST,.handler=unpair_browser},
        {.uri="/",.method=HTTP_GET,.handler=home},{.uri="/status",.method=HTTP_GET,.handler=status},
        {.uri="/sessions",.method=HTTP_GET,.handler=sessions},{.uri="/audio",.method=HTTP_GET,.handler=audio},
        {.uri="/text",.method=HTTP_GET,.handler=text},{.uri="/start",.method=HTTP_POST,.handler=action},
        {.uri="/stop",.method=HTTP_POST,.handler=action},{.uri="/retry",.method=HTTP_POST,.handler=action},
        {.uri="/settings",.method=HTTP_POST,.handler=action}};
    for(unsigned i=0;i<sizeof(routes)/sizeof(routes[0]);i++)httpd_register_uri_handler(srv,&routes[i]);
    server_status="Ready";
}
