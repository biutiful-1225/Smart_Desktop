/**
 * 语音处理 - 完全对齐 ESP-Friends smart_home_panel
 */
#include "voice_handler.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s_std.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "model_path.h"
#include "esp_task_wdt.h"
#include <string.h>
// ==========================================
// 替代原有的头文件，直接向 main.c 借用函数
// ==========================================
typedef enum {
    CMD_LIGHT_ON = 0, CMD_LIGHT_OFF,
    CMD_COLOR_RED, CMD_COLOR_GREEN, CMD_COLOR_BLUE, CMD_COLOR_WHITE,
    CMD_COLOR_YELLOW, CMD_COLOR_PURPLE, CMD_COLOR_CYAN,
    CMD_BRIGHTNESS_UP, CMD_BRIGHTNESS_DOWN
} light_command_t;

extern void light_execute_command(int cmd);
extern void weather_query(void);
extern void safe_update_light_color(uint8_t r, uint8_t g, uint8_t b, int brightness);
extern int current_brightness;
volatile int speaker_busy = 0;  /* TTS播放中, 语音识别暂歇防自激 */
// ==========================================
// 补充专注模式的档位枚举定义
// ==========================================
typedef enum {
    FOCUS_LEVEL_CLASSIC = 0,  // 经典专注 (25分钟)
    FOCUS_LEVEL_DEEP,         // 深度专注 (45分钟)
    FOCUS_LEVEL_FLOW          // 心流专注 (90分钟)
} focus_level_t;

static const char *TAG = "voice";
static const esp_afe_sr_iface_t *afe_handle = NULL;
static esp_afe_sr_data_t *afe_data = NULL;
static i2s_chan_handle_t i2s_rx = NULL;
static esp_mn_iface_t *multinet = NULL;
static model_iface_data_t *mn_data = NULL;
// ==========================================
// 引用 main.c 中的全局状态变量
// ==========================================
extern volatile int weather_flag;
extern volatile int hello_flag;

extern volatile int focus_mode;
extern volatile int focus_seconds;
extern volatile int focus_end_req;
extern int focus_len; // 注意：你在 main.c 里定义的是 int，这里也要对齐

/* 切换档位, 设置 focus_len */
void focus_set_level(focus_level_t lv)
{
    switch (lv) {
        case FOCUS_LEVEL_DEEP: focus_len = 45*60; break;
        case FOCUS_LEVEL_FLOW: focus_len = 90*60; break;
        default:               focus_len = 25*60; break;  /* 经典 */
    }
}

/* 命令词 - 无调拼音, 参考ESP-Friends */
static const char *cmd_list[] = {
    "da kai deng guang","guan bi deng guang",
    "hong se deng guang","lv se deng guang",
    "lan se deng guang","bai se deng guang",
    "huang se deng guang","zi se deng guang",
    "qing se deng guang","zeng jia liang du",
    "jian shao liang du","hu xi mo shi",
    "cai hong mo shi","pu tong mo shi",                /* 0-13: 灯光 */
    "tian qi yu bao",                                  /* 14: 天气 */
    "kai shi zhuan zhu","zan ting","ji xu","jie shu",  /* 15-18: 经典专注/暂停/继续/结束 */
    "shen du zhuan zhu","xin liu zhuan zhu",           /* 19-20: 深度/心流专注 */
    "ce shi mo shi",                                     /* 21: 演示模式 60秒 */
};
#define CMD_COUNT (sizeof(cmd_list)/sizeof(cmd_list[0]))
/* 绝对命令ID (按 cmd_list 顺序). 灯光命令为 0 .. CMD_WEATHER-1 */
#define CMD_WEATHER        14
#define CMD_FOCUS_CLASSIC  15  /* 开始专注 25min */
#define CMD_FOCUS_PAUSE    16
#define CMD_FOCUS_RESUME   17
#define CMD_FOCUS_END      18
#define CMD_FOCUS_DEEP     19  /* 深度专注 45min */
#define CMD_FOCUS_FLOW     20  /* 心流专注 90min */
#define CMD_FOCUS_DEMO     21  /* 演示模式 60秒 */

/* I2S: 仅初始化, 不做通道转换(在feed中做) */
static esp_err_t i2s_mic_init(void)
{
    i2s_chan_config_t c = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&c, NULL, &i2s_rx), TAG, "i2s_new");
    i2s_std_config_t s = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AFE_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = { .mclk=I2S_GPIO_UNUSED, .bclk=I2S_MIC_BCK, .ws=I2S_MIC_WS, .din=I2S_MIC_SD, .dout=I2S_GPIO_UNUSED },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(i2s_rx, &s), TAG, "i2s_init");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(i2s_rx), TAG, "i2s_enable");
    return ESP_OK;
}

/* AFE + MultiNet - 对齐ESP-Friends */
static esp_err_t afe_init(void)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    if (!models) { ESP_LOGE(TAG,"models failed"); return ESP_FAIL; }

    /* V1 API - 完全默认配置 */
    afe_handle = (esp_afe_sr_iface_t*)&ESP_AFE_SR_HANDLE;
    afe_config_t afe_config = AFE_CONFIG_DEFAULT();
    afe_config.wakenet_model_name = esp_srmodel_filter(models, ESP_WN_PREFIX, NULL);
    afe_config.aec_init = false;
    ESP_LOGI(TAG,"AFE wakenet: %s", afe_config.wakenet_model_name);
    afe_data = afe_handle->create_from_config(&afe_config);

    /* MultiNet - 对齐ESP-Friends */
    char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_CHINESE);
    multinet = esp_mn_handle_from_name(mn_name);
    if (multinet) {
        mn_data = multinet->create(mn_name, 6000);   /* 6秒超时, VAD控制退出 */
        esp_mn_commands_clear();
        for (int i = 0; i < CMD_COUNT; i++)
            esp_mn_commands_add(i, (char*)cmd_list[i]);  /* ID从0开始, 对齐! */
        esp_mn_commands_update();
        esp_mn_commands_print();
        ESP_LOGI(TAG,"MN: %s +%d", mn_name, CMD_COUNT);
    }
    ESP_LOGI(TAG,"AFE ready");
    return ESP_OK;
}

/* Feed: I2S 32bit立体声 → 16bit单声道 → AFE */
static void feed_task(void *arg)
{
    esp_afe_sr_data_t *d = arg;
    int fs = afe_handle->get_feed_chunksize(d);
    int nch = afe_handle->get_total_channel_num(d);
    ESP_LOGI(TAG,"Feed: chunk=%d ch=%d", fs, nch);

    int16_t *buf = heap_caps_malloc(fs * nch * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int32_t *i2s_raw = heap_caps_malloc(fs * 2 * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf || !i2s_raw) { ESP_LOGE(TAG,"No mem"); vTaskDelete(NULL); return; }

    size_t br; int tick = 0;
    while (1) {
        if (i2s_channel_read(i2s_rx, i2s_raw, fs * 2 * sizeof(int32_t), &br, portMAX_DELAY) != ESP_OK) continue;

        /* 32bit立体声 → 3通道: [左16bit, 0, 0] */
        for (int i = fs-1; i >= 0; i--) {
            buf[i*3+0] = (int16_t)(i2s_raw[i*2]>>16);
            buf[i*3+1] = 0;
            buf[i*3+2] = 0;
        }

        if (++tick % 30 == 0) {
            int32_t sum = 0;
            for (int i = 0; i < fs; i++) sum += abs(buf[i*3]);
            ESP_LOGI(TAG,"电平 avg=%d", (int)(sum/fs));
        }

        afe_handle->feed(d, buf);
    }
    vTaskDelete(NULL);
}

/* Detect - 对齐ESP-Friends */
static void fetch_task(void *arg)
{
    esp_afe_sr_data_t *d = arg;
    bool detect_flag = false;
    int silent_ticks = 0;   /* 连续静音计数 */
    int afe_ch = afe_handle->get_fetch_chunksize(d);
    int mu_ch = multinet->get_samp_chunksize(mn_data);
    assert(mu_ch == afe_ch);

    int tick = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1));     /* 每次循环让出CPU, 防MultiNet推理吃满Core0饿死IDLE触发WDT */
        afe_fetch_result_t *res = afe_handle->fetch(d);
        if (!res || res->ret_value == ESP_FAIL) { vTaskDelay(10); continue; }

        tick++;
        if (tick % 30 == 0)
            ESP_LOGI(TAG,"WN=%d VAD=%d det=%d", res->wakeup_state, res->vad_state, detect_flag);

        if (res->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG,"!!! 唤醒 !!!");
            safe_update_light_color(255,180,100, current_brightness);  /* 暖光 ~3000K */
            hello_flag = 1;
        } else if (!detect_flag && res->wakeup_state == WAKENET_CHANNEL_VERIFIED) {
            ESP_LOGI(TAG,"通道验证");
            detect_flag = true;
            afe_handle->disable_wakenet(afe_data);
            multinet->clean(mn_data);
        }

        if (detect_flag) {
            if (speaker_busy) continue;  /* TTS播报中, 跳过防自激误识别 */
            /* VAD静音检测: 有语音重置, 20秒静音退出 */
            if (res->vad_state != 0) silent_ticks = 0;
            else if (++silent_ticks > 600) { /* 20秒@30fps */
                ESP_LOGI(TAG,"静音超时");
                detect_flag = false; silent_ticks = 0;
                afe_handle->enable_wakenet(afe_data);
                continue;
            }

            esp_mn_state_t st = multinet->detect(mn_data, res->data);

            if (st == ESP_MN_STATE_DETECTING) continue;

            if (st == ESP_MN_STATE_TIMEOUT) {
                /* 短超时: 只重置multinet, 不退出命令模式 */
                multinet->clean(mn_data);
                continue;
            }

            if (st == ESP_MN_STATE_DETECTED) {
                esp_mn_results_t *r = multinet->get_results(mn_data);
                if (r->num > 0) {
                    int cid = r->command_id[0];
                    ESP_LOGI(TAG,"命令: %s (id=%d)", r->string, cid);
                    if (cid == CMD_FOCUS_DEMO)  { focus_len=60; focus_mode=1; focus_seconds=0; }  /* 演示: 60秒 */
                    else if (cid == CMD_FOCUS_CLASSIC) { focus_set_level(FOCUS_LEVEL_CLASSIC); focus_mode=1; focus_seconds=0; }
                    else if (cid == CMD_FOCUS_DEEP)  { focus_set_level(FOCUS_LEVEL_DEEP);  focus_mode=1; focus_seconds=0; }
                    else if (cid == CMD_FOCUS_FLOW)  { focus_set_level(FOCUS_LEVEL_FLOW);  focus_mode=1; focus_seconds=0; }
                    else if (cid == CMD_FOCUS_PAUSE && focus_mode==1) { focus_mode=2; }
                    else if (cid == CMD_FOCUS_RESUME && focus_mode==2) { focus_mode=1; }
                    else if (cid == CMD_FOCUS_END) { focus_end_req=1; }  /* main.c记录实际时长+播报+回空闲 */
                    else if (cid == CMD_WEATHER) {
                        weather_flag=1;
                    } else if (cid >= 0 && cid < CMD_WEATHER) {
                        light_execute_command(cid);  /* 走main.c互斥锁+状态同步+UI更新 */
                    }
                }
                silent_ticks = 0;  /* 有命令, 重置静音计时 */
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1));  /* 让出CPU: 防MultiNet推理+WiFi同核时Idle被饿死触发WDT */
    }
    vTaskDelete(NULL);
}

esp_err_t voice_handler_init(void)
{
    ESP_ERROR_CHECK(i2s_mic_init());
    ESP_ERROR_CHECK(afe_init());
    xTaskCreatePinnedToCore(feed_task, "feed", 10*1024, afe_data, 5, NULL, 1);
    xTaskCreatePinnedToCore(fetch_task, "fetch", 12*1024, afe_data, 5, NULL, 0);
    ESP_LOGI(TAG,"Voice ready");
    return ESP_OK;
}
