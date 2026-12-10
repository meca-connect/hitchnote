#include "standalone.h"
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static sdmmc_card_t *card;
static atomic_bool mounted;
static atomic_uint elapsed_bytes;
uint32_t take_seconds(void){return atomic_load(&elapsed_bytes)/32000;}
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
enum { IDLE, START, CAPTURE, DRAIN };
static int phase;
static uint8_t *ring;
enum { RING_SIZE = 192 * 1024 };
static size_t head, tail, queued;
static unsigned next_id;
static _Atomic(const char *) last_error = "";
const char *take_error(void) { return atomic_load(&last_error); }
bool storage_ready(void) { return atomic_load(&mounted); }

bool valid_take(const char *id)
{
    if (!id || strlen(id)!=8 || id[0]!='T') return false;
    for (int i=1;i<8;i++) if (id[i]<'0' || id[i]>'9') return false;
    return true;
}
void part_path(char *out,size_t size,const char *id,unsigned part,const char *ext)
{
    snprintf(out,size,TAKE_ROOT "/%s/%07u.%s",id,part,ext);
}
static void aux_path(char *out,size_t size,const char *id,const char *name)
{
    snprintf(out,size,TAKE_ROOT "/%s/%s",id,name);
}
void wav_header(uint8_t h[44],uint32_t bytes)
{
    static const uint8_t base[44] = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,1,0,0x80,0x3e,0,0,0,0x7d,0,0,2,0,16,0,'d','a','t','a'};
    memcpy(h,base,44);
    uint32_t riff=bytes+36;
    memcpy(h+4,&riff,4);memcpy(h+40,&bytes,4);
}
bool take_info(const char *id,take_info_t *out)
{
    if (!valid_take(id)) return false;
    char path[96]; aux_path(path,sizeof(path),id,"");
    DIR *d=opendir(path); if (!d) return false;
    memset(out,0,sizeof(*out));strcpy(out->id,id);
    struct dirent *e;
    while ((e=readdir(d))) {
        if (!strcasecmp(e->d_name,"DONE")) {out->finished=true;continue;}
        if (strlen(e->d_name)!=11 || e->d_name[7]!='.') continue;
        const char *ext=e->d_name+8;
        if (!strcasecmp(ext,"WAV")) out->chunks++;
        if (!strcasecmp(ext,"TXT")) out->transcripts++;
        if (!strcasecmp(ext,"BUS")) out->uncertain=true;
    }
    closedir(d);
    if (out->chunks) {
        struct stat st;
        part_path(path,sizeof(path),id,out->chunks-1,"WAV");
        if (stat(path,&st)!=0 || st.st_size<44) return false;
        out->bytes=(out->chunks-1)*CHUNK_BYTES + (uint32_t)st.st_size-44;
    }
    return true;
}
bool take_busy(void)
{
    portENTER_CRITICAL(&lock); bool busy=phase!=IDLE; portEXIT_CRITICAL(&lock);return busy;
}
bool take_start(void)
{
    if (!storage_ready() || config_restarting()) return false;
    portENTER_CRITICAL(&lock);
    bool ok=phase==IDLE;
    if (ok) {phase=START;atomic_store(&elapsed_bytes,0);atomic_store(&last_error,"");}
    portEXIT_CRITICAL(&lock);return ok;
}
void take_stop(void)
{
    portENTER_CRITICAL(&lock);
    if (phase==CAPTURE) phase=DRAIN;
    else if (phase==START) phase=DRAIN;
    portEXIT_CRITICAL(&lock);
}
void take_samples(const int16_t *samples,size_t bytes)
{
    portENTER_CRITICAL(&lock);
    if (phase==CAPTURE || phase==START) {
        if (bytes>RING_SIZE-queued) {phase=DRAIN;atomic_store(&last_error,"SD writer fell behind. Take stopped.");}
        else {
            size_t first=bytes<RING_SIZE-head?bytes:RING_SIZE-head;
            memcpy(ring+head,samples,first);
            memcpy(ring,(const uint8_t *)samples+first,bytes-first);
            head=(head+bytes)%RING_SIZE;queued+=bytes;
            atomic_fetch_add(&elapsed_bytes,bytes);
        }
    }
    portEXIT_CRITICAL(&lock);
}
static size_t pull(uint8_t *dst,size_t capacity)
{
    portENTER_CRITICAL(&lock);
    size_t n=queued<capacity?queued:capacity;
    size_t first=n<RING_SIZE-tail?n:RING_SIZE-tail;
    memcpy(dst,ring+tail,first);memcpy(dst+first,ring,n-first);
    tail=(tail+n)%RING_SIZE;queued-=n;
    portEXIT_CRITICAL(&lock);return n;
}
static bool close_part(const char *id,unsigned index,FILE *f,uint32_t bytes)
{
    char temp[96],final[96];aux_path(temp,sizeof(temp),id,"LIVE.TMP");
    part_path(final,sizeof(final),id,index,"WAV");
    uint8_t h[44];wav_header(h,bytes);
    bool ok=fseek(f,0,SEEK_SET)==0 && fwrite(h,1,44,f)==44 && fflush(f)==0 && fsync(fileno(f))==0;
    if (fclose(f)) ok=false;
    if (!ok) return false;
    if (!bytes) return unlink(temp)==0;
    return rename(temp,final)==0;
}
static bool mark_done(const char *id)
{
    char path[96];aux_path(path,sizeof(path),id,"DONE");
    FILE *f=fopen(path,"wb");return f && fclose(f)==0;
}
static bool mount_card(void)
{
    sdmmc_host_t host=SDMMC_HOST_DEFAULT();host.max_freq_khz=SDMMC_FREQ_DEFAULT;
    sdmmc_slot_config_t slot=SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width=1;slot.clk=38;slot.cmd=21;slot.d0=39;slot.flags|=SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_vfs_fat_sdmmc_mount_config_t cfg={.max_files=12,.format_if_mount_failed=false,.allocation_unit_size=32768};
    if (esp_vfs_fat_sdmmc_mount("/sd",&host,&slot,&cfg,&card)!=ESP_OK) return false;
    if (mkdir(TAKE_ROOT,0770) && errno!=EEXIST) goto failed;
    DIR *d=opendir(TAKE_ROOT);if (!d) goto failed;
    struct dirent *e;
    while ((e=readdir(d))) {
        take_info_t info;
        if (!take_info(e->d_name,&info)) continue;
        unsigned n=strtoul(info.id+1,NULL,10);if(n>next_id)next_id=n;
        if (info.finished) continue;
        char tmp[96];aux_path(tmp,sizeof(tmp),info.id,"LIVE.TMP");
        struct stat st;
        if (stat(tmp,&st)==0) {
            if(st.st_size<=44){if(unlink(tmp)!=0)continue;}
            else {
                FILE *f=fopen(tmp,"r+b");
                if(!f || !close_part(info.id,info.chunks,f,((uint32_t)st.st_size-44)&~1U))continue;
            }
        }
        mark_done(info.id);
    }
    closedir(d);atomic_store(&mounted,true);atomic_store(&last_error,"");return true;
failed:
    esp_vfs_fat_sdcard_unmount("/sd",card);card=NULL;return false;
}
static void save_take(uint8_t *buf)
{
    char id[9],path[96];
    if (++next_id>9999999) {atomic_store(&last_error,"Session directory full.");return;}
    snprintf(id,sizeof(id),"T%07u",next_id);
    snprintf(path,sizeof(path),TAKE_ROOT "/%s",id);
    if (mkdir(path,0770)) {atomic_store(&last_error,"Cannot create a take on the card.");return;}
    unsigned part=0;uint32_t bytes=0;FILE *f=NULL;
    portENTER_CRITICAL(&lock);if(phase==START)phase=CAPTURE;portEXIT_CRITICAL(&lock);
    for (;;) {
        size_t n=pull(buf,CHUNK_BYTES-bytes<4096?CHUNK_BYTES-bytes:4096);
        if (!n) {
            portENTER_CRITICAL(&lock);bool done=phase==DRAIN && !queued;portEXIT_CRITICAL(&lock);
            if(done)break;
            vTaskDelay(pdMS_TO_TICKS(10));continue;
        }
        if (!f) {
            aux_path(path,sizeof(path),id,"LIVE.TMP");f=fopen(path,"wb+");
            uint8_t h[44];wav_header(h,0);
            if (!f || fwrite(h,1,44,f)!=44) goto error;
        }
        size_t written=fwrite(buf,1,n,f);bytes+=written;
        if(written!=n)goto error;
        if(bytes==CHUNK_BYTES){
            bool ok=close_part(id,part++,f,bytes);f=NULL;bytes=0;
            if(!ok)goto error;
            if(part>=1440)take_stop();
        }
    }
    if(f){bool ok=close_part(id,part,f,bytes);f=NULL;if(!ok)goto error;}
    if(!mark_done(id))goto error;
    return;
error:
    if(f)fclose(f);
    atomic_store(&last_error,"Card write failed. Keep the card inserted and check free space.");
}
static void writer(void *arg)
{
    uint8_t *buf=heap_caps_malloc(4096,MALLOC_CAP_SPIRAM);
    if(!buf){atomic_store(&last_error,"No SD buffer memory.");vTaskDelete(NULL);return;}
    for(;;){
        if(!storage_ready()){
            if(!mount_card()){atomic_store(&last_error,"Insert a FAT32 microSD card.");vTaskDelay(pdMS_TO_TICKS(4000));continue;}
        }
        if(take_busy()){
            save_take(buf);
            portENTER_CRITICAL(&lock);head=tail=queued=0;phase=IDLE;portEXIT_CRITICAL(&lock);
        }else vTaskDelay(pdMS_TO_TICKS(20));
    }
}
void storage_init(void)
{
    ring=heap_caps_malloc(RING_SIZE,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!ring || xTaskCreate(writer,"sd_writer",4608,NULL,5,NULL)!=pdPASS)
        atomic_store(&last_error,"Cannot start SD writer.");
}
