#include "speaker_tts.h"
#include "driver/i2s_std.h"
#include "hal/gpio_types.h"
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_tts.h"
#include "esp_tts_voice_template.h"
#include <string.h>
#include <math.h>

static const char *TAG="spk";
static i2s_chan_handle_t tx=NULL;
static esp_tts_handle_t tts=NULL;
static esp_partition_mmap_handle_t mmap;
extern volatile int speaker_busy;

#define SPK_BCLK GPIO_NUM_15
#define SPK_LRC  GPIO_NUM_16
#define SPK_DIN  GPIO_NUM_17

esp_err_t speaker_init(void)
{
    ESP_LOGI(TAG,"init I2S1 + xiaoxin TTS");
    i2s_chan_config_t c=I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1,I2S_ROLE_MASTER);
    ESP_ERROR_CHECK(i2s_new_channel(&c,&tx,NULL));
    i2s_std_config_t s={
        .clk_cfg=I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg=I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,I2S_SLOT_MODE_MONO),
        .gpio_cfg={.mclk=I2S_GPIO_UNUSED,.bclk=SPK_BCLK,.ws=SPK_LRC,.dout=SPK_DIN,.din=I2S_GPIO_UNUSED},
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx,&s));
    /* 保持关闭, 播报时才开 */

    const esp_partition_t *part=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_ANY,"voice_data");
    if(!part){ESP_LOGW(TAG,"无语音分区");return ESP_OK;}
    const void *data;
    ESP_ERROR_CHECK(esp_partition_mmap(part,0,part->size,ESP_PARTITION_MMAP_DATA,&data,&mmap));
    esp_tts_voice_t *voice=esp_tts_voice_set_init(&esp_tts_voice_template,(int16_t*)(uintptr_t)data);
    tts=esp_tts_create(voice);
    ESP_LOGI(TAG,"TTS xiaoxin ready");
    return ESP_OK;
}

void speaker_say_chinese(const char *text)
{
    if(!tts||!text) return;
    ESP_LOGI(TAG,"TTS: %s",text);
    speaker_busy = 1;
    i2s_channel_enable(tx);
    esp_tts_stream_reset(tts);
    if(!esp_tts_parse_chinese(tts,text)){ESP_LOGW(TAG,"parse fail"); goto out;}
    size_t wr; int total=0;
    while(1){
        int len=0;
        short *pcm=esp_tts_stream_play(tts,&len,1);
        if(!pcm||len<=0) break;
        total+=len;
        esp_err_t err=i2s_channel_write(tx,pcm,len*sizeof(short),&wr,portMAX_DELAY);
        if(err!=ESP_OK) ESP_LOGE(TAG,"i2s_write err:%d",err);
    }
    ESP_LOGI(TAG,"播放完成:%d采样",total);
out:
    i2s_channel_disable(tx);
    speaker_busy = 0;
}

void speaker_say_pinyin(const char *s){speaker_say_chinese(s);}
void speaker_play_tone(int f,int d){ if(tx){int n=16000*d/1000;int16_t*b=malloc(n*2);for(int i=0;i<n;i++)b[i]=sinf(2*3.14159f*f*i/16000)*4096;size_t w;i2s_channel_write(tx,b,n*2,&w,portMAX_DELAY);free(b);} }
