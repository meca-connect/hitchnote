#include "standalone.h"
#include "notes.h"
#include <dirent.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static _Atomic(const char *) status_text="Waiting for setup";
static SemaphoreHandle_t submission;
static time_t retry_at;
static bool was_waiting;
const char *cloud_status(void){return atomic_load(&status_text);}
static bool send_body(esp_http_client_handle_t h,const char *p,size_t n)
{
    while(n){int written=esp_http_client_write(h,p,n);if(written<=0)return false;p+=written;n-=written;}return true;
}
static bool transcribe(const char *id,unsigned index)
{
    char wav[80],marker[80],txt[80],tmp[80];
    part_path(wav,sizeof(wav),id,index,"WAV");part_path(marker,sizeof(marker),id,index,"BUS");
    part_path(txt,sizeof(txt),id,index,"TXT");part_path(tmp,sizeof(tmp),id,index,"NEW");
    if(access(txt,F_OK)==0){unlink(marker);return false;}
    if(access(marker,F_OK)==0){atomic_store(&status_text,"An interrupted upload needs a retry.");return false;}
    FILE *f=fopen(wav,"rb");if(!f)return false;
    fseek(f,0,SEEK_END);long size=ftell(f);rewind(f);
    if(size<44 || size>CHUNK_BYTES+44){fclose(f);return false;}
    esp_http_client_config_t cfg={.url="https://openrouter.ai/api/v1/audio/transcriptions",
        .method=HTTP_METHOD_POST,.crt_bundle_attach=esp_crt_bundle_attach,.timeout_ms=30000,.buffer_size=4096};
    esp_http_client_handle_t h=esp_http_client_init(&cfg);
    uint8_t *raw=malloc(3072),*encoded=malloc(4100);
    char *reply=heap_caps_malloc(32768,MALLOC_CAP_SPIRAM);bool sent=false;
    if(!h||!raw||!encoded||!reply)goto cleanup;
    char bearer[540];snprintf(bearer,sizeof(bearer),"Bearer %s",config_text("key"));
    esp_http_client_set_header(h,"Authorization",bearer);memset(bearer,0,sizeof(bearer));
    esp_http_client_set_header(h,"Content-Type","application/json");
    const char *model=config_text("model");
    if(strspn(model,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/-_.")!=strlen(model))goto cleanup;
    char prefix[220];
    snprintf(prefix,sizeof(prefix),"{\"model\":\"%s\",\"input_audio\":{\"format\":\"wav\",\"data\":\"",model);
    const char *suffix="\"}}";
    atomic_store(&status_text,"Uploading audio to OpenRouter");
    if(esp_http_client_open(h,strlen(prefix)+4*((size+2)/3)+strlen(suffix))!=ESP_OK){
        atomic_store(&status_text,"OpenRouter unreachable; audio saved.");retry_at=time(NULL)+30;goto cleanup;
    }
    FILE *mark=fopen(marker,"wb");if(!mark)goto cleanup;
    if(fclose(mark)!=0)goto cleanup;
    if(!send_body(h,prefix,strlen(prefix)))goto uncertain;
    long remaining=size;
    while(remaining){
        size_t wanted=remaining>3072?3072:remaining;
        if(fread(raw,1,wanted,f)!=wanted)goto uncertain;
        size_t out=0;
        if(mbedtls_base64_encode(encoded,4100,&out,raw,wanted)!=0 || !send_body(h,(char*)encoded,out))goto uncertain;
        remaining-=wanted;
    }
    if(!send_body(h,suffix,strlen(suffix)))goto uncertain;
    esp_http_client_fetch_headers(h);
    int code=esp_http_client_get_status_code(h);
    if(code!=200){
        if(code==401||code==402||code==403||code==429||code==503){
            unlink(marker);retry_at=time(NULL)+(code==429||code==503?60:300);
            atomic_store(&status_text,code==402?"OpenRouter credits exhausted; audio saved.":
                        code==401||code==403?"OpenRouter rejected the recorder key.":"OpenRouter busy; retry queued.");
            goto cleanup;
        }
        goto uncertain;
    }
    size_t n=0;
    while(n<32767){
        int got=esp_http_client_read(h,reply+n,32767-n);
        if(got<0)goto uncertain;
        if(!got)break;
        n+=got;
    }
    reply[n]=0;
    cJSON *j=cJSON_Parse(reply);
    const char *words=j?cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j,"text")):NULL;
    if(words){
        FILE *dest=fopen(tmp,"wb");
        if(dest){
            size_t len=strlen(words);
            bool ok=fwrite(words,1,len,dest)==len && fflush(dest)==0 && fsync(fileno(dest))==0;
            if(fclose(dest)!=0)ok=false;
            if(ok && rename(tmp,txt)==0){unlink(marker);sent=true;atomic_store(&status_text,"Up to date");}
        }
    }
    cJSON_Delete(j);
    if(sent)goto cleanup;
uncertain:
    atomic_store(&status_text,"Upload unconfirmed. Audio saved; retry from the session.");
cleanup:
    fclose(f);if(h){esp_http_client_close(h);esp_http_client_cleanup(h);}
    free(raw);free(encoded);free(reply);return sent;
}
bool cloud_retry(const char *id)
{
    if(!submission || !valid_take(id) || xSemaphoreTake(submission,0)!=pdTRUE)return false;
    take_info_t t;bool ok=take_info(id,&t);
    if(ok){
        char marker[80];for(unsigned i=0;i<t.chunks;i++){part_path(marker,sizeof(marker),id,i,"BUS");unlink(marker);}
        retry_at=0;
        notes_retry(id);
    }
    xSemaphoreGive(submission);return ok;
}
static void cloud_task(void *arg)
{
    for(;;){
        bool advanced=false;
        bool ready=*config_text("key") && network_online() && storage_ready() && time(NULL)>=1700000000;
        if(ready && was_waiting)atomic_store(&status_text,"Ready");
        was_waiting=!ready;
        if(!*config_text("key"))atomic_store(&status_text,"OpenRouter key required");
        else if(!network_online())atomic_store(&status_text,"Offline; audio stays on the card");
        else if(!storage_ready())atomic_store(&status_text,"Waiting for the recording card");
        else if(time(NULL)<1700000000)atomic_store(&status_text,"Waiting for network time");
        else if(storage_ready() && time(NULL)>=retry_at){
            DIR *d=opendir(TAKE_ROOT);struct dirent *e;
            if(d){
                while((e=readdir(d)) && time(NULL)>=retry_at){
                    take_info_t t;
                    if(!take_info(e->d_name,&t))continue;
                    if(xSemaphoreTake(submission,portMAX_DELAY)==pdTRUE){
                        if(t.transcripts<t.chunks){if(transcribe(t.id,t.transcripts))advanced=true;}
                        else if(!take_busy() && notes_process(&t)){
                            advanced=true;atomic_store(&status_text,"Session notes saved");
                        }
                        xSemaphoreGive(submission);
                    }
                }
                closedir(d);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(advanced?150:2500));
    }
}
void cloud_init(void)
{
    submission=xSemaphoreCreateMutex();
    atomic_store(&status_text,"Ready");
    if(!submission || xTaskCreate(cloud_task,"openrouter",8192,NULL,2,NULL)!=pdPASS)
        atomic_store(&status_text,"Could not start transcription");
}
