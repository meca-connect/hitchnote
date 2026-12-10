#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "esp_timer.h"
#include <stdatomic.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_io_spi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hitch.h"
#include "lcd_type.h"
#include "pairing.h"
#include "climate.h"
#include "standalone.h"

// Panel timings and packed landscape layout from Waveshare's 07_Audio_Test.
static esp_lcd_panel_io_handle_t panel;
static uint8_t pixels[400 * 300 / 8] __attribute__((aligned(4)));
static atomic_uint refresh_edges;
static atomic_uint display_status;
uint8_t screen_transfer_status(void)
{
    return atomic_load(&display_status);
}
static void refresh_edge(void *arg)
{
    atomic_fetch_add(&refresh_edges, 1);
}
static bool frame_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *event, void *task)
{
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR((TaskHandle_t)task, &woken);
    return woken == pdTRUE;
}
static void cmd(int op, const uint8_t *data, size_t size)
{
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel, op, NULL, 0));
    for (size_t i = 0; i < size; i++)
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel, -1, data+i, 1));
}
static void panel_init(void)
{
    spi_bus_config_t bus = {.mosi_io_num=12, .miso_io_num=-1, .sclk_io_num=11,
        .quadwp_io_num=-1, .quadhd_io_num=-1, .max_transfer_sz=sizeof(pixels)};
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_spi_config_t io = {.dc_gpio_num=5, .cs_gpio_num=40, .pclk_hz=10000000,
        .lcd_cmd_bits=8, .lcd_param_bits=8, .trans_queue_depth=1,
        .on_color_trans_done=frame_done, .user_ctx=xTaskGetCurrentTaskHandle()};
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io, &panel));
    gpio_config_t reset = {.pin_bit_mask=1ULL<<41, .mode=GPIO_MODE_OUTPUT, .pull_up_en=GPIO_PULLUP_ENABLE};
    ESP_ERROR_CHECK(gpio_config(&reset));
    gpio_config_t te = {.pin_bit_mask=1ULL<<6, .mode=GPIO_MODE_INPUT, .pull_down_en=GPIO_PULLDOWN_ENABLE};
    ESP_ERROR_CHECK(gpio_config(&te));
    esp_err_t isr = gpio_install_isr_service(0);
    if (isr != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(isr);
    ESP_ERROR_CHECK(gpio_set_intr_type(6, GPIO_INTR_POSEDGE));
    ESP_ERROR_CHECK(gpio_isr_handler_add(6, refresh_edge, NULL));
    gpio_set_level(41, 1); vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(41, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(41, 1); vTaskDelay(pdMS_TO_TICKS(50));
    static const struct {uint8_t op, n, data[10];} init[] = {
        {0xd6,2,{0x17,2}}, {0xd1,1,{1}}, {0xc0,2,{0x11,4}},
        {0xc1,4,{0x69,0x69,0x69,0x69}}, {0xc2,4,{0x19,0x19,0x19,0x19}},
        {0xc4,4,{0x4b,0x4b,0x4b,0x4b}}, {0xc5,4,{0x19,0x19,0x19,0x19}},
        {0xd8,2,{0x80,0xe9}}, {0xb2,1,{2}},
        {0xb3,10,{0xe5,0xf6,5,0x46,0x77,0x77,0x77,0x77,0x76,0x45}},
        {0xb4,8,{5,0x46,0x77,0x77,0x77,0x77,0x76,0x45}}, {0x62,3,{0x32,3,0x1f}},
        {0xb7,1,{0x13}}, {0xb0,1,{0x64}}, {0x11,0}, {0xc9,1,{0}}, {0x36,1,{0x48}},
        {0x3a,1,{0x11}}, {0xb9,1,{0x20}}, {0xb8,1,{0x29}}, {0x21,0},
        {0x2a,2,{0x12,0x2a}}, {0x2b,2,{0,0xc7}}, {0x35,1,{0}},
        {0xd0,1,{0xff}}, {0x38,0}, {0x29,0},
    };
    for (size_t i=0; i<sizeof(init)/sizeof(init[0]); i++) {
        cmd(init[i].op, init[i].data, init[i].n);
        if (init[i].op == 0x11) vTaskDelay(pdMS_TO_TICKS(200));
    }
}

static void fill(int x, int y, int w, int h, bool ink)
{
    for (int col=x; col<x+w; col++) for (int row=y; row<y+h; row++) {
        int yy=299-row;
        uint8_t *byte = &pixels[(col/2)*75+yy/4];
        uint8_t mask = 0x80 >> (2*(yy%4) + col%2);
        if (ink) *byte &= ~mask;
        else *byte |= mask;
    }
}
// Coordinates are native panel pixels. Font baselines and reel centres share one grid.
static bool show_hotspot;
static unsigned saved_frames;
static void dot(int x,int y,bool ink)
{
    if((unsigned)x>=400 || (unsigned)y>=300)return;
    int yy=299-y;uint8_t *b=&pixels[(x/2)*75+yy/4];
    uint8_t mask=0x80>>(2*(yy%4)+x%2);
    if(ink)*b &= ~mask;else *b |= mask;
}
static int typeset(const lcd_face_t *face,int x,int baseline,const char *s,bool ink,bool paint)
{
    int start=x;
    for(;*s;s++){
        const char *ch=strchr(face->characters,*s);
        if(!ch)continue;
        const lcd_glyph_t *g=&face->glyphs[ch-face->characters];
        const uint8_t *bits=face->bits+g->start;
        if(paint)for(int y=0;y<g->height;y++)for(int col=0;col<g->width;col++)
            if(bits[y*((g->width+7)/8)+col/8] & (0x80>>(col%8)))dot(x+g->left+col,baseline+g->top+y,ink);
        x+=g->advance;
    }
    return x-start;
}
static void label(const lcd_face_t *face,int x,int baseline,const char *s,bool ink)
{
    typeset(face,x,baseline,s,ink,true);
}
static void right_label(const lcd_face_t *face,int edge,int baseline,const char *s,bool ink)
{
    int width=typeset(face,0,0,s,ink,false);
    label(face,edge-width,baseline,s,ink);
}
static void disc(int x,int y,int r,bool ink)
{
    for(int row=-r;row<=r;row++){
        int span=(int)sqrtf(r*r-row*row);
        fill(x-span,y+row,2*span+1,1,ink);
    }
}
static void line(int x,int y,int x1,int y1,bool ink)
{
    int dx=abs(x1-x),dy=-abs(y1-y),sx=x<x1?1:-1,sy=y<y1?1:-1,error=dx+dy;
    for(;;){
        dot(x,y,ink);if(x==x1 && y==y1)break;
        int twice=2*error;if(twice>=dy){error+=dy;x+=sx;}if(twice<=dx){error+=dx;y+=sy;}
    }
}
enum { REEL_Y=107, REEL_R=48, TAPE_Y=157, TRACE_POINTS=45 };
// Three swept metal spokes over the tape pack. Quantized angles keep edges stable at 1 bit.
static void reel(int cx,int angle,int pack)
{
    int ux[3],uy[3];
    for(int i=0;i<3;i++){
        float a=(angle+40*i)*(6.2831853f/120);
        ux[i]=lroundf(128*cosf(a));uy[i]=lroundf(128*sinf(a));
    }
    for(int y=-REEL_R;y<=REEL_R;y++)for(int x=-REEL_R;x<=REEL_R;x++){
        int r=x*x+y*y;
        if(r>REEL_R*REEL_R)continue;
        bool metal=r>=46*46 || (r<=43*43 && r>=40*40) || r<=13*13;
        if(!metal && r<40*40){
            for(int i=0;i<3;i++){
                int along=x*ux[i]+y*uy[i],cross=x*uy[i]-y*ux[i];
                if(along>0 && abs(cross-along/5)<620+along/10){metal=true;break;}
            }
        }
        bool winding=r<=pack*pack && r>(pack-1)*(pack-1);
        if(metal||winding)dot(cx+x,REEL_Y+y,false);
    }
    disc(cx,REEL_Y,6,true);disc(cx,REEL_Y,3,false);
}
static void tape_transport(bool recording,unsigned frame,unsigned elapsed_ms)
{
    static int8_t history[TRACE_POINTS];static bool previous;
    const unsigned peak=mic_level();
    if(recording){
        if(!previous)memset(history,0,sizeof(history));
        float db=20*log10f(fmaxf(1,(float)peak)/32768);
        float level=fminf(1,fmaxf(0,(db+57)/45));
        memmove(history,history+1,sizeof(history)-1);
        history[TRACE_POINTS-1]=(frame&1?1:-1)*lroundf(12*level);
    }
    previous=recording;
    unsigned transfer=elapsed_ms/45000;if(transfer>14)transfer=14;
    int left=37-transfer,right=23+transfer;
    int phase=(elapsed_ms/33)%120;
    reel(99,phase,left);reel(301,(elapsed_ms/27)%120,right);
    line(99-left,REEL_Y,76,TAPE_Y-3,false);
    line(301+right,REEL_Y,324,TAPE_Y-3,false);
    for(int i=0;i<2;i++){int x=i?322:78;disc(x,TAPE_Y-3,4,false);disc(x,TAPE_Y-3,2,true);}
    int x0=78,y0=TAPE_Y;
    for(int i=0;i<=TRACE_POINTS;i++){
        int x=80+(242*(i+1))/(TRACE_POINTS+1);
        int taper=i<TRACE_POINTS-i?i:TRACE_POINTS-i;
        int y=TAPE_Y+(recording&&i<TRACE_POINTS?history[i]*(taper<4?taper:4)/4:0);
        line(x0,y0,x,y,false);x0=x;y0=y;
    }
}
static void clock_digits(unsigned seconds)
{
    char value[12];snprintf(value,sizeof(value),"%02u:%02u:%02u",seconds/3600%100,seconds/60%60,seconds%60);
    int x=(400-(6*37+2*17))/2;
    for(const char *p=value;*p;p++){
        char ch[2]={*p,0};int cell=*p==':'?17:37;
        int width=typeset(&face_time,0,0,ch,true,false);
        label(&face_time,x+(cell-width)/2,234,ch,false);x+=cell;
    }
}
static void draw_face(enum hitch_state state,unsigned frame,unsigned elapsed_ms)
{
    memset(pixels,0xff,sizeof(pixels));
    bool recording=state==RECORDING;
    unsigned pin=recording?0:pairing_code();
    bool paired=!recording && pairing_just_completed();
    bool setup=!recording && (show_hotspot || pin || paired);
    if(setup){
        label(&face_mark,17,32,"hitchnote",true);
        right_label(&face_small,382,29,"Setup",true);
        fill(18,43,364,1,true);
        if(show_hotspot){
            label(&face_small,18,78,"Join this Wi-Fi network",true);
            label(&face_medium,18,113,"HitchNote",true);
            label(&face_small,18,145,"Hotspot password",true);
            const char *password=config_text("access");
            for(int row=0;row<3 && *password;row++){
                char chunk[24];size_t n=strnlen(password,23);memcpy(chunk,password,n);chunk[n]=0;
                label(&face_small,18,170+20*row,chunk,true);password+=n;
            }
            label(&face_small,18,244,"Open https://192.168.4.1",true);
        }else if(pin){
            label(&face_small,18,82,"Open in your browser",true);
            label(&face_medium,18,119,"https://hitchnote.local",true);
            label(&face_small,18,166,"One-time pairing code",true);
            char code[12];snprintf(code,sizeof(code),"%06u",pin);
            for(int i=0;i<6;i++){char ch[2]={code[i],0};label(&face_time,16+i*40+(i>=3?9:0),232,ch,true);}
        }else{
            label(&face_medium,18,139,"Browser paired",true);
            label(&face_small,18,170,"The recorder is ready on your device.",true);
        }
        fill(18,261,364,1,true);
        label(&face_small,18,286,show_hotspot?"Release KEY to hide password":"Tap KEY to close",true);
        if(!show_hotspot)right_label(&face_small,382,286,"Hold for hotspot",true);
        return;
    }
    memset(pixels,0,sizeof(pixels));
    const char *status=recording?"Recording":saved_frames?"Saved":state==WAKE_ERROR?"Voice offline":storage_ready()?"Ready":"USB mic";
    int width=typeset(&face_small,0,0,status,false,false);
    disc(193-width/2,28,3,false);if(!recording)disc(193-width/2,28,1,true);
    label(&face_small,202-width/2,33,status,false);
    tape_transport(recording,frame,elapsed_ms);
    clock_digits(elapsed_ms/1000);
    float temp,humidity;char climate[40];
    if(climate_read(&temp,&humidity)){
        snprintf(climate,sizeof(climate),"%d",(int)lroundf(temp));
        int end=18+typeset(&face_small,18,283,climate,false,true);
        disc(end+3,273,2,false);disc(end+3,273,1,true);
        snprintf(climate,sizeof(climate),"C   %d%% RH",(int)lroundf(humidity));
        label(&face_small,end+7,283,climate,false);
    }
    right_label(&face_small,382,283,recording?"KEY   Save":"KEY   Setup",false);
}

static void draw(enum hitch_state state,unsigned frame,unsigned elapsed_ms)
{
    draw_face(state,frame,elapsed_ms);
    // Send the frame through Waveshare's pixel-data path. Reuse the buffer only after DMA completes.
    cmd(0x2a,(const uint8_t[]){0x12,0x2a},2);
    cmd(0x2b,(const uint8_t[]){0,0xc7},2);
    cmd(0x2c,NULL,0);
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_color(panel,-1,pixels,sizeof(pixels)));
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    static unsigned last_edges;
    static TickType_t last_edge_time;
    unsigned edges = atomic_load(&refresh_edges);
    TickType_t now = xTaskGetTickCount();
    if (edges != last_edges) last_edge_time = now;
    last_edges = edges;
    bool panel_refreshing = edges && (now-last_edge_time < pdMS_TO_TICKS(1500));
    atomic_store(&display_status, 0x40 | (panel_refreshing ? 0x20 : 0) | (frame & 0x1f));
}
void screen_task(void *arg)
{
    panel_init();
    gpio_config_t key = {.pin_bit_mask=1ULL<<18, .mode=GPIO_MODE_INPUT, .pull_up_en=1};
    ESP_ERROR_CHECK(gpio_config(&key));
    unsigned frame=0, elapsed_ms=0, down=0;
    int64_t started_us=0;
    enum hitch_state previous=USB_MIC;
    for (unsigned tick=0;;tick++) {
        static bool saved_on_press;
        if (!gpio_get_level(18)) {
            if(down<60)down++;
            if(down==3 && (screen_state()==RECORDING || take_busy())){
                saved_on_press=true;request_recording_save();
            }
            if(down>=60 && !saved_on_press)show_hotspot=true;
        } else {
            if(down>=3 && !show_hotspot && !saved_on_press)pairing_toggle();
            down=0;show_hotspot=false;saved_on_press=false;
        }
        if (tick%4==0) {
            enum hitch_state state=screen_state();
            int64_t now_us=esp_timer_get_time();
            if (state==RECORDING && previous!=RECORDING) started_us=now_us;
            if (state==RECORDING || previous==RECORDING)
                elapsed_ms=(unsigned)((now_us-started_us)/1000);
            if(previous==RECORDING && state!=RECORDING && !*take_error())saved_frames=22;
            if(state==RECORDING)saved_frames=0;
            draw(state, frame++, elapsed_ms);
            if(saved_frames)saved_frames--;
            previous=state;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
