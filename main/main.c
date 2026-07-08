#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_ili9341.h"
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "driver/spi_master.h"
#include "lvgl.h"
#include "ui.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include <time.h>
#include <sys/time.h>
#include "esp_http_client.h"
#include "cJSON.h"
#include "esp_now.h"
#include "esp_mac.h"
#include <math.h> // 引入 fabs() 所需的数学库
#include "led_strip.h" 
#include "speaker_tts.h"
#include "focus_stats.h"
#include "ai_coach.h"

// === 屏幕 SPI 配置 (保持不动) ===
#define LCD_HOST        SPI2_HOST
#define LCD_PIN_NUM_MOSI 11
#define LCD_PIN_NUM_CLK  12
#define LCD_PIN_NUM_CS   10  // 独占 10！
#define LCD_PIN_NUM_DC   8
#define LCD_PIN_NUM_RST  9

#define LCD_H_RES 320
#define LCD_V_RES 240

// === I2C 触摸与传感器配置 (修改为避开喇叭的 16,17) ===
#define I2C_MASTER_SCL_IO   5  
#define I2C_MASTER_SDA_IO   4   
#define TOUCH_RST_IO        21 
#define FT6336_ADDR         0x38  
#define SHT3X_ADDR          0x44  

// === WS2812 物理配置 (修改为避开屏幕的 10) ===
#define LED_PIN 6     
#define NUM_LEDS 30

// 使用第三方库的配置结构体
led_strip_t led_strip = {
    .type = LED_STRIP_WS2812, // 对应报错里提示的 LED_STRIP_WS2812
    .length = NUM_LEDS,
    .gpio = LED_PIN,
    .buf = NULL,
    .brightness = 255,
};

// --- 全局颜色状态 (供手势切色使用) ---
uint8_t current_r = 255;
uint8_t current_g = 255;
uint8_t current_b = 255;

//检测用
/*void delayed_voice_start_task(void *pvParameter) {
    printf("[Test] 倒计时 10 秒后启动语音模块...\n");
    vTaskDelay(pdMS_TO_TICKS(10000)); // 强行延时 10 秒
    
    printf("[Test] 💥 语音模块正式点火！\n");
    extern esp_err_t voice_handler_init(void);
    voice_handler_init();
    
    vTaskDelete(NULL);
}*/

// 提前声明灯带函数，防止编译器找不到
void ws2812_set_color(uint8_t r, uint8_t g, uint8_t b, int brightness);
// --- 与 C3 严丝合缝的数据契约 ---
typedef enum {
    GESTURE_NONE = 0,
    GESTURE_SHAKE,          // 甩动 → 恢复默认
    GESTURE_ROTATE_LEFT,    // 左翻转 → 冷光
    GESTURE_ROTATE_RIGHT,   // 右翻转 → 暖光
    GESTURE_INVERTED,       // 倒扣 → 关灯
    GESTURE_TAP_SINGLE,     // 单击 → 开灯
    GESTURE_TAP_DOUBLE,     // 双击(预留)
    GESTURE_TAP_TRIPLE,
    GESTURE_CIRCLE_CW,
    GESTURE_CIRCLE_CCW,
    GESTURE_PUSH_UP,
    GESTURE_PUSH_DOWN,
    GESTURE_PUSH_FORWARD,
    GESTURE_PUSH_BACKWARD,
    GESTURE_ROLL_X_UP,
    GESTURE_ROLL_X_DOWN,
    GESTURE_ROLL_Y_UP,      // 前仰 → 亮度+
    GESTURE_ROLL_Y_DOWN,    // 后仰 → 亮度-
    GESTURE_ROLL_Z_UP,
    GESTURE_ROLL_Z_DOWN,
} gesture_type_t;

typedef struct {
    gesture_type_t type;
    float gX;
    float gY;
    float gZ;
} gesture_msg_t;

// 1. 初始化灯带底层硬件 (第三方库写法)
void init_ws2812(void) {
    led_strip_install(); // 安装 RMT 底层驱动
    led_strip_init(&led_strip); // 初始化灯带结构体
    
    // 清空灯带 (修复这里的初始化语法)
    rgb_t black = { .r = 0, .g = 0, .b = 0 }; 
    
    for (int i = 0; i < NUM_LEDS; i++) {
        led_strip_set_pixel(&led_strip, i, black);
    }
    led_strip_flush(&led_strip); // 将数据推送到物理灯带
}
// 2. 核心点灯函数 (第三方库写法)
void ws2812_set_color(uint8_t r, uint8_t g, uint8_t b, int brightness) {
    // 保护亮度范围
    if (brightness > 100) brightness = 100;
    if (brightness < 0) brightness = 0;

    // 按百分比缩放 RGB 亮度
    uint8_t r_scaled = (r * brightness) / 100;
    uint8_t g_scaled = (g * brightness) / 100;
    uint8_t b_scaled = (b * brightness) / 100;

    // 打包成第三方库要求的 rgb_t 格式
    rgb_t color = { .r = r_scaled, .g = g_scaled, .b = b_scaled };

    // 循环点亮每一颗灯珠
    for (int i = 0; i < NUM_LEDS; i++) {
        led_strip_set_pixel(&led_strip, i, color);
    }
    led_strip_flush(&led_strip); // 对应报错里提示的 led_strip_flush
}

// ESP-NOW 专属消息信箱
QueueHandle_t gesture_queue = NULL;

// 全局灯光状态 (供 UI 和 手势共同使用)
extern uint8_t current_r, current_g, current_b; // 之前写 WS2812 时定义的
int current_brightness  = 50; // 初始亮度为 50% (可以根据需要调整)
bool is_light_on = false;
int light_color_mode = 0;

// 互斥锁，保护全局状态在 UI 和手势任务中的访问
SemaphoreHandle_t lvgl_mux = NULL;
SemaphoreHandle_t light_state_mux = NULL;

// === 全局气象数据（供触摸屏随时调取） ===
char current_weather_text[32] = "同步中...";
int current_weather_temp = 0;
bool weather_ready = false;

// ==========================================
// 专注钟与语音状态标志位 
// ==========================================
volatile int weather_flag = 0;
volatile int hello_flag = 0;
volatile int focus_mode = 0;      // 0:空闲, 1:专注, 2:暂停
volatile int focus_seconds = 0;   // 已经专注的秒数
volatile int focus_end_req = 0;   // 提前结束标志
int focus_len = 25 * 60;          // 默认一局 25 分钟 (1500秒)

// ==========================================
// 胶水层：手势模式 -> 物理灯光颜色 的映射引擎
// ==========================================
void apply_gesture_color_mode(int mode) {
    // 1. 定义调色板
    const uint8_t palette[7][3] = {
        {255, 255, 255}, {255, 0, 0}, {0, 255, 0}, 
        {0, 0, 255}, {255, 255, 0}, {255, 0, 255}, {0, 255, 255}
    };
    const int MAX_COLORS = 7;

    // 2. 确保模式不越界
    while (mode < 0) mode += MAX_COLORS;
    mode = mode % MAX_COLORS;

    // ==========================================
    // 🛡️ 终极装甲：获取灯带锁，保护状态和底层通信
    // ==========================================
    if (light_state_mux && xSemaphoreTake(light_state_mux, portMAX_DELAY)) {
        
        // 3. 安全更新全局颜色
        current_r = palette[mode][0];
        current_g = palette[mode][1];
        current_b = palette[mode][2];

        // 4. 安全执行物理亮灯
        if (is_light_on) {
            ws2812_set_color(current_r, current_g, current_b, current_brightness);
        }
        
        xSemaphoreGive(light_state_mux); // 极度重要：操作完必须释放锁！
    }
}

void safe_update_light_color(uint8_t r, uint8_t g, uint8_t b, int brightness) {
    if (light_state_mux && xSemaphoreTake(light_state_mux, portMAX_DELAY)) {
        current_r = r;
        current_g = g;
        current_b = b;
        current_brightness = brightness;
        
        // 调用原本的灯带驱动函数
        ws2812_set_color(r, g, b, brightness); 
        
        xSemaphoreGive(light_state_mux); // 释放锁
    }
}
// ==========================================
// 语音模块对接层 (翻译官)
// ==========================================
#include "speaker_tts.h"

// 补齐队友代码中需要的枚举定义 (替代被我们抛弃的 light_control.h)
typedef enum {
    CMD_LIGHT_ON = 0, CMD_LIGHT_OFF,
    CMD_COLOR_RED, CMD_COLOR_GREEN, CMD_COLOR_BLUE, CMD_COLOR_WHITE,
    CMD_COLOR_YELLOW, CMD_COLOR_PURPLE, CMD_COLOR_CYAN,
    CMD_BRIGHTNESS_UP, CMD_BRIGHTNESS_DOWN
} light_command_t;

// 1. 拦截语音的灯光指令，转化为你的全局变量并亮灯
void light_execute_command(int cmd) {
    bool color_changed = false;
    bool ui_brightness_needs_update = false; // 新增：标记是否需要更新屏幕滑块

    // ==========================================
    // 🛡️ 第一重装甲：锁住灯带状态和底层硬件
    // ==========================================
    if (light_state_mux && xSemaphoreTake(light_state_mux, portMAX_DELAY)) {
        
        switch((light_command_t)cmd) {
            case CMD_LIGHT_ON: is_light_on = true; color_changed = true; break;
            case CMD_LIGHT_OFF: is_light_on = false; ws2812_set_color(0, 0, 0, 0); break;
            
            case CMD_COLOR_RED:    current_r=255; current_g=0;   current_b=0;   color_changed=true; break;
            case CMD_COLOR_GREEN:  current_r=0;   current_g=255; current_b=0;   color_changed=true; break;
            case CMD_COLOR_BLUE:   current_r=0;   current_g=0;   current_b=255; color_changed=true; break;
            case CMD_COLOR_WHITE:  current_r=255; current_g=255; current_b=255; color_changed=true; break;
            case CMD_COLOR_YELLOW: current_r=255; current_g=255; current_b=0;   color_changed=true; break;
            case CMD_COLOR_PURPLE: current_r=255; current_g=0;   current_b=255; color_changed=true; break;
            case CMD_COLOR_CYAN:   current_r=0;   current_g=255; current_b=255; color_changed=true; break;
            
            case CMD_BRIGHTNESS_UP:   
                current_brightness += 20; 
                if(current_brightness > 100) current_brightness = 100;
                color_changed = true;
                ui_brightness_needs_update = true; // 语音调了亮度，UI 得跟上
                break;
            case CMD_BRIGHTNESS_DOWN: 
                current_brightness -= 20; 
                if(current_brightness < 10) current_brightness = 10; // 语音调暗最低给个 10，别全黑了
                color_changed = true;
                ui_brightness_needs_update = true; // 语音调了亮度，UI 得跟上
                break;
            default: break;
        }

        // 如果状态改变且灯是开着的，安全执行底层点灯
        if (color_changed && is_light_on) {
            ws2812_set_color(current_r, current_g, current_b, current_brightness);
        }
        
        xSemaphoreGive(light_state_mux); // 极度重要：操作完必须释放灯带锁！
    }

    // ==========================================
    // 🛡️ 第二重装甲：跨任务安全刷新 LVGL 屏幕 UI
    // ==========================================
    if (ui_brightness_needs_update && ui_SliderBrightness != NULL) {
        // 注意：更新屏幕必须用屏幕专用的锁 lvgl_mux！
        if (lvgl_mux && xSemaphoreTake(lvgl_mux, portMAX_DELAY)) {
            lv_slider_set_value(ui_SliderBrightness, current_brightness, LV_ANIM_ON);
            xSemaphoreGive(lvgl_mux);
        }
    }
}

// 2. 拦截语音的天气指令，直接读取你后台任务抓好的现成数据，并用喇叭播报
void weather_query(void) {
    if (weather_ready) {
        printf("[Voice] 收到天气查询，当前：%s %d°C\n", current_weather_text, current_weather_temp);
        
        // 照搬队友的喇叭提示音逻辑[cite: 3]
        int tone = 1000, count = 1;
        if(strstr(current_weather_text, "晴")) { tone = 2000; count = 2; }
        else if(strstr(current_weather_text, "雨")) { tone = 500; count = 3; }
        else if(strstr(current_weather_text, "阴") || strstr(current_weather_text, "云")) { tone = 1500; count = 1; }
        
        for(int i = 0; i < count; i++) {
            speaker_play_tone(tone, 200);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    } else {
        printf("[Voice] 天气还没同步好！\n");
        // 发出低频错误音
        speaker_play_tone(300, 500); 
    }
}
// ==========================================
// 1. 标准版 SHT3x 读取函数 (单次高精度读取)
// ==========================================
bool sht3x_read_data(float *temperature, float *humidity) {
    // 发送测量指令: 0x24, 0x00 (无时钟拉伸，高精度)
    uint8_t cmd[2] = {0x24, 0x00};
    esp_err_t err = i2c_master_write_to_device(I2C_NUM_0, SHT3X_ADDR, cmd, 2, pdMS_TO_TICKS(100));
    if (err != ESP_OK) return false;

    // 等待传感器测量 (标准耗时 15ms，给 20ms 余量)
    vTaskDelay(pdMS_TO_TICKS(20)); 

    // 读取 6 字节数据
    uint8_t data[6] = {0};
    err = i2c_master_read_from_device(I2C_NUM_0, SHT3X_ADDR, data, 6, pdMS_TO_TICKS(100));
    if (err != ESP_OK) return false;

    // 数据安检
    if ((data[0] == 0 && data[1] == 0) || (data[0] == 0xFF && data[1] == 0xFF)) {
        return false; 
    }

    // 换算温度和湿度
    uint16_t raw_temp = (data[0] << 8) | data[1];
    uint16_t raw_hum = (data[3] << 8) | data[4];

    *temperature = -45.0 + (175.0 * raw_temp / 65535.0);
    *humidity = 100.0 * raw_hum / 65535.0;

    return true;
}
//WiFi 账号密码
#define WIFI_SSID "realme GT5 Pro"
#define WIFI_PASS "r6c3a6zk"

// WiFi 状态监听器（断网自动重连）
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        printf("[WiFi] 断开了，正在疯狂重连...\n");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        printf("[WiFi] 🟢 连接成功！我的 IP 是: " IPSTR "\n", IP2STR(&event->ip_info.ip));
    }
}


// 天气任务的句柄（寻呼机号码）
TaskHandle_t weather_task_handle = NULL;

// 暂时是chengdu
#define WEATHER_URL ""

void time_sync_notification_cb(struct timeval *tv) {
    printf("[NTP] ⏱️ 时间同步成功！瞬间强制刷新 UI！\n");
    time_t now; struct tm timeinfo;
    time(&now); localtime_r(&now, &timeinfo);
    static const char* weekdays[] = {"日", "一", "二", "三", "四", "五", "六"};

    // 拿锁 -> 修改屏幕 -> 还锁
    if (lvgl_mux && xSemaphoreTake(lvgl_mux, portMAX_DELAY)) {
        if (ui_Label3 != NULL) {
            lv_label_set_text_fmt(ui_Label3, "%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min);
        }
        if (ui_Label4 != NULL) {
            lv_label_set_text_fmt(ui_Label4, "%d月%d日  星期%s", 
                                  timeinfo.tm_mon + 1, timeinfo.tm_mday, weekdays[timeinfo.tm_wday]);
        }
        xSemaphoreGive(lvgl_mux); // 务必还锁！
    }
}
// 启动 WiFi 并向阿里云请求北京时间
void wifi_and_time_init(void) {
    // 1. 初始化 NVS 闪存（WiFi 芯片必须用它来存校准数据）
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    // 2. 启动网络底层
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();

    // 3. 配置并启动 WiFi
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_start();
    // --- 新增：强制降低 WiFi 发射功率，拯救供电不足 ---
    // 默认是最大功率(约20dBm)，我们限制到 10dBm (数值为40，即 10 * 4)
    esp_wifi_set_max_tx_power(40); 
    printf("WiFi TX Power limited to avoid screen glitch!\n");

    // 4. 启动 SNTP 时间同步 (已修复 V5 版本警告，全部加上了 esp_ 前缀)
    printf("[SNTP] 正在呼叫原子钟...\n");
        esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "cn.pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(time_sync_notification_cb);
    esp_sntp_init();

    // 5.将主板时区强制设置为北京时间（东八区）
    setenv("TZ", "CST-8", 1);
    tzset();
}


// 气象卫星独立任务 (带智能断网重试大脑 + 寻呼机)
void weather_task(void *pvParameters) {
    while (1) {
        printf("[Weather] 正在呼叫心知天气服务器...\n");

        esp_http_client_config_t config = {
            .url = WEATHER_URL,
            .method = HTTP_METHOD_GET,
            .timeout_ms = 5000,
        };
        esp_http_client_handle_t client = esp_http_client_init(&config);
        esp_err_t err = esp_http_client_open(client, 0);

        bool fetch_success = false; 

        if (err == ESP_OK) {
            esp_http_client_fetch_headers(client);
            char local_response_buffer[1024] = {0};
            int read_len = esp_http_client_read(client, local_response_buffer, sizeof(local_response_buffer));

            if (read_len > 0) {
                // 拆解心知天气发回的 JSON 包裹
                cJSON *root = cJSON_Parse(local_response_buffer);
                if (root != NULL) {
                    cJSON *results = cJSON_GetObjectItem(root, "results");
                    if (cJSON_IsArray(results)) {
                        cJSON *result_item = cJSON_GetArrayItem(results, 0);
                        cJSON *now = cJSON_GetObjectItem(result_item, "now");

                        if (now != NULL) {
                            cJSON *text = cJSON_GetObjectItem(now, "text");
                            cJSON *temperature = cJSON_GetObjectItem(now, "temperature");

                            if (text && temperature) {
                                // 数据安检通过，更新到全局变量
                                snprintf(current_weather_text, sizeof(current_weather_text), "%s", text->valuestring);
                                current_weather_temp = atoi(temperature->valuestring);
                                weather_ready = true;
                                fetch_success = true; // 标记成功
                                printf("[Weather] 🟢 更新成功！室外天气：%s, 温度：%d°C\n", current_weather_text, current_weather_temp);
                            }
                        }
                    }
                    cJSON_Delete(root);
                }
            }
        } else {
            printf("[Weather] ❌ HTTP 连接失败 (可能 WiFi 还没连上)\n");
        }
        esp_http_client_cleanup(client);

        // 🧠 智能动态等待逻辑 + 寻呼机监听
        if (fetch_success) {
            // 拿到数据了，浅睡 15 分钟
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15 * 60 * 1000));
        } else {
            // 没拿到数据，只睡 5 秒钟就立刻重试
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5 * 1000));
        }
    }
}

// ==========================================
// 2. 触摸与 I2C 初始化
// ==========================================
void touch_i2c_init(void) {
    gpio_set_direction(TOUCH_RST_IO, GPIO_MODE_OUTPUT);
    gpio_set_level(TOUCH_RST_IO, 0);
    vTaskDelay(pdMS_TO_TICKS(20)); 
    gpio_set_level(TOUCH_RST_IO, 1);
    vTaskDelay(pdMS_TO_TICKS(50)); 

    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = I2C_MASTER_SDA_IO,
        .scl_io_num = I2C_MASTER_SCL_IO,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000, // 保持 100kHz，对面包板友好
    };
    i2c_param_config(I2C_NUM_0, &conf);
    i2c_driver_install(I2C_NUM_0, conf.mode, 0, 0, 0);
}

bool ft6336_read_pos(int16_t *x, int16_t *y) {
    uint8_t data[4];
    uint8_t points = 0;
    i2c_master_write_read_device(I2C_NUM_0, FT6336_ADDR, (uint8_t[]){0x02}, 1, &points, 1, pdMS_TO_TICKS(10));
    if ((points & 0x0F) == 0) return false; 

    i2c_master_write_read_device(I2C_NUM_0, FT6336_ADDR, (uint8_t[]){0x03}, 1, data, 4, pdMS_TO_TICKS(10));
    *x = ((data[0] & 0x0F) << 8) | data[1];
    *y = ((data[2] & 0x0F) << 8) | data[3];
    return true;
}

void my_touchpad_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data) {
    static int16_t last_x = 0;
    static int16_t last_y = 0;
    int16_t raw_x, raw_y;

    if (ft6336_read_pos(&raw_x, &raw_y)) {
        data->state = LV_INDEV_STATE_PR; 
        int16_t logical_x = raw_y; 
        int16_t logical_y = raw_x; 
        logical_y = 240 - logical_y; 
        last_x = logical_x;
        last_y = logical_y;
    } else {
        data->state = LV_INDEV_STATE_REL; 
    }
    data->point.x = last_x;
    data->point.y = last_y;
}

// ==========================================
// 3. LVGL 底层驱动函数
// ==========================================
static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map) {
    esp_lcd_panel_handle_t panel_handle = (esp_lcd_panel_handle_t) drv->user_data;
    esp_lcd_panel_draw_bitmap(panel_handle, area->x1, area->y1, area->x2 + 1, area->y2 + 1, color_map);
}

static bool notify_lvgl_flush_ready(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_io_event_data_t *edata, void *user_ctx) {
    lv_disp_drv_t *disp_driver = (lv_disp_drv_t *)user_ctx;
    lv_disp_flush_ready(disp_driver);
    return false;
}

static void increase_lvgl_tick(void *arg) {
    lv_tick_inc(2);
}


// ==========================================
// 4. 定时器回调函数：刷新传感器与网络时间
// ==========================================
void sensor_timer_cb(lv_timer_t * timer) {
    // --- 1. 获取网络时间 ---
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);

    // 只有当年份大于 2020 年，才说明时间同步成功了
    if (timeinfo.tm_year > 120) { 
        printf("⌚ Time: %02d:%02d:%02d | ", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
        
        // 1. 更新时间框 (ui_Label3)
        if (ui_Label3 != NULL) {
            lv_label_set_text_fmt(ui_Label3, "%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min);
        }
        
        // 2. 更新日期和星期框 (ui_Label4)
        // 建立一个星期转换词典
        static const char* weekdays[] = {"日", "一", "二", "三", "四", "五", "六"};
        
        if (ui_Label4 != NULL) {
            lv_label_set_text_fmt(ui_Label4, "%d月%d日  星期%s", 
                                  timeinfo.tm_mon + 1,       // 月份要 +1
                                  timeinfo.tm_mday,          // 日期直接用
                                  weekdays[timeinfo.tm_wday] // 查字典换算星期
                                 );
        }
        
    } else {
        printf("⌚ Time: Syncing... | ");
        // 还没连上网的时候，屏幕上显示同步中
        if (ui_Label3 != NULL) lv_label_set_text(ui_Label3, "--:--");
        if (ui_Label4 != NULL) lv_label_set_text(ui_Label4, "同步网络中...");
    }

    // --- 2. 获取温湿度  ---
    float temp, hum;
    if (sht3x_read_data(&temp, &hum)) {
        printf("Temp: %.1f C, Hum: %.1f %%\n", temp, hum);

        if (ui_Arc1 != NULL) lv_arc_set_value(ui_Arc1, (int)temp);
        if (ui_Label1 != NULL) lv_label_set_text_fmt(ui_Label1, "%d°C", (int)temp);
        
        if (ui_Arc2 != NULL) lv_arc_set_value(ui_Arc2, (int)hum);
        if (ui_Label2 != NULL) lv_label_set_text_fmt(ui_Label2, "%d%%", (int)hum);
    } else {
        printf("Temp: Error\n");
    }
   // --- 3. 更新天气 UI ---
    if (weather_ready) {
        if (ui_LabelWeatherText != NULL) {
            lv_label_set_text(ui_LabelWeatherText, current_weather_text);
        }
        if (ui_LabelWeatherTemp != NULL) {
            lv_label_set_text_fmt(ui_LabelWeatherTemp, "%d°C", current_weather_temp);
        }

        if (ui_Image1 != NULL) {
            // 使用 strstr 抓取关键字
            if (strstr(current_weather_text, "雪") != NULL) {
                lv_img_set_src(ui_Image1, &ui_img_daxue_png); 
            } 
            else if (strstr(current_weather_text, "雨") != NULL ) {
                lv_img_set_src(ui_Image1, &ui_img_xiaoyu_png); 
            } 
            else if ( strstr(current_weather_text, "阴") != NULL){
                lv_img_set_src(ui_Image1, &ui_img_yun_png);
            }
            else if (strstr(current_weather_text, "云") != NULL) {
                lv_img_set_src(ui_Image1, &ui_img_duoyun_png); 
            } 
            else if (strstr(current_weather_text, "晴") != NULL) {
                lv_img_set_src(ui_Image1, &ui_img_lieri_png); 
            }
        }
    }
}

// ==========================================
// 界面回调：当手指滑动调色盘时触发
// ==========================================
void colorChangeCb(lv_event_t * e) {
    // 1. 从 LVGL 调色盘获取最新颜色值（这一步只是读取局部变量，不需要锁）
    lv_color_t color = lv_colorwheel_get_rgb(ui_ColorwheelRGB);
    
    // ==========================================
    // 🛡️ 拿好锁，再进行任何全局变量的修改！
    // ==========================================
    if (light_state_mux && xSemaphoreTake(light_state_mux, portMAX_DELAY)) {
        
        // 2. 将解析出来的颜色安全地覆写到全局变量中
        current_r = LV_COLOR_GET_R(color);
        current_g = LV_COLOR_GET_G(color);
        current_b = LV_COLOR_GET_B(color);

        printf("[Light] 🎨 颜色已改变! R:%d, G:%d, B:%d\n", current_r, current_g, current_b);

        // 3. 如果当前灯是开着的，立即推送到物理灯带
        if (is_light_on) {
            ws2812_set_color(current_r, current_g, current_b, current_brightness);
        }
        
        xSemaphoreGive(light_state_mux); // 极度重要：操作完立刻还锁！
    }
}

// ==========================================
// 界面回调：当手指滑动亮度推杆时触发
// ==========================================
void brightnessChangeCb(lv_event_t * e) {
    // 1. 先从 LVGL 读取滑块的最新值，存放在局部的临时变量里（此时还不涉及全局变量）
    int slider_value = lv_slider_get_value(ui_SliderBrightness);
    
    // ==========================================
    // 🛡️ 拿好灯带锁，再进行任何全局变量的修改！
    // ==========================================
    if (light_state_mux && xSemaphoreTake(light_state_mux, portMAX_DELAY)) {
        
        // 2. 安全地覆写全局亮度变量
        current_brightness = slider_value;
        printf("[Light] ☀️ 亮度已调整为: %d %%\n", current_brightness);
        
        // 3. 如果当前灯是开着的，立即推送到物理灯带
        if (is_light_on) {
            ws2812_set_color(current_r, current_g, current_b, current_brightness);
        }
        
        xSemaphoreGive(light_state_mux); // 极度重要：操作完立刻还锁！
    }
}

// --- 1. 底层中断回调函数：极速收快递 ---
// ⚠️ 注意：ESP-IDF v5.x 的 ESP-NOW 回调签名长这样
void espnow_recv_cb(const esp_now_recv_info_t *esp_now_info, const uint8_t *data, int data_len) {
    if (data_len == sizeof(gesture_msg_t)) {
        gesture_msg_t msg;
        memcpy(&msg, data, data_len);
        // 将收到的数据塞进信箱，立刻撤退，绝不占用底层中断时间！
        xQueueSendFromISR(gesture_queue, &msg, NULL);
    }
}

// --- 2. 手势解析独立大脑 (FreeRTOS Task) ---
void gesture_task(void *pvParameter) {
    gesture_msg_t msg;
    const uint32_t COOLDOWN_MS = 500;

    while (1) {
        // 死死盯住信箱，有数据来才往下走，没数据就一直挂起休眠
        if (xQueueReceive(gesture_queue, &msg, portMAX_DELAY) == pdTRUE) {
            
            static uint32_t last_time = 0;
            uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
            // 500ms 全局防抖冷却
            if (now - last_time < COOLDOWN_MS) continue; 

            bool brightness_changed_for_ui = false; // 标记是否需要跨任务刷新屏幕

            // 🛡️ 获取灯带全局锁，防止与语音、UI 任务冲突
            if (light_state_mux && xSemaphoreTake(light_state_mux, portMAX_DELAY)) {
                
                switch (msg.type) {
                    // ---- 单击：开灯 ----
                    case GESTURE_TAP_SINGLE:
                        if (!is_light_on) {
                            is_light_on = true;
                            ws2812_set_color(current_r, current_g, current_b, current_brightness);
                            printf("[Gesture] 单击 → 开灯\n");
                            last_time = now;
                        }
                        break;

                    // ---- 倒扣：关灯 ----
                    case GESTURE_INVERTED:
                        if (is_light_on) {
                            is_light_on = false;
                            ws2812_set_color(0, 0, 0, 0);
                            printf("[Gesture] 倒扣 → 关灯\n");
                            last_time = now;
                        }
                        break;

                    // ---- 甩动：恢复默认（亮度50%/冷光）----
                    case GESTURE_SHAKE:
                        if (is_light_on) {
                            current_brightness = 50;
                            current_r = 255; current_g = 255; current_b = 255; // 默认白光
                            brightness_changed_for_ui = true;
                            ws2812_set_color(current_r, current_g, current_b, current_brightness);
                            printf("[Gesture] 甩动 → 默认(50%%/冷光)\n");
                            last_time = now;
                        }
                        break;

                    // ---- 左翻：冷光 (纯白) ----
                    case GESTURE_ROTATE_LEFT:
                        if (is_light_on) {
                            current_r = 255; current_g = 255; current_b = 255;
                            ws2812_set_color(current_r, current_g, current_b, current_brightness);
                            printf("[Gesture] 左翻 → 冷光\n");
                            last_time = now;
                        }
                        break;

                    // ---- 右翻：暖光 (暖黄) ----
                    case GESTURE_ROTATE_RIGHT:
                        if (is_light_on) {
                            current_r = 255; current_g = 220; current_b = 180;
                            ws2812_set_color(current_r, current_g, current_b, current_brightness);
                            printf("[Gesture] 右翻 → 暖光\n");
                            last_time = now;
                        }
                        break;

                    // ---- 前仰：亮度 +10% ----
                    case GESTURE_ROLL_Y_UP:
                        if (is_light_on) {
                            current_brightness += 10;
                            if (current_brightness > 100) current_brightness = 100;
                            brightness_changed_for_ui = true;
                            ws2812_set_color(current_r, current_g, current_b, current_brightness);
                            printf("[Gesture] 前仰 → 亮度+10%% (%d%%)\n", current_brightness);
                            last_time = now;
                        }
                        break;

                    // ---- 后仰：亮度 -10% ----
                    case GESTURE_ROLL_Y_DOWN:
                        if (is_light_on) {
                            current_brightness -= 10;
                            if (current_brightness < 5) current_brightness = 5;
                            brightness_changed_for_ui = true;
                            ws2812_set_color(current_r, current_g, current_b, current_brightness);
                            printf("[Gesture] 后仰 → 亮度-10%% (%d%%)\n", current_brightness);
                            last_time = now;
                        }
                        break;

                    default:
                        break;
                }
                xSemaphoreGive(light_state_mux); // 操作完毕，释放灯带锁
            }

            // 🛡️ 如果亮度变了，获取 LVGL 锁，安全同步屏幕上的 UI 滑块
            if (brightness_changed_for_ui && ui_SliderBrightness != NULL) {
                if (lvgl_mux && xSemaphoreTake(lvgl_mux, portMAX_DELAY)) {
                    lv_slider_set_value(ui_SliderBrightness, current_brightness, LV_ANIM_ON);
                    xSemaphoreGive(lvgl_mux); 
                }
            }
        }
    }
}


/* 一次专注结束(自然到点 或 语音"结束"): 记录统计 + 暖橙灯提示 + AI复盘播报 */
static void focus_finish(int focused_sec)
{
    focus_stats_record(focused_sec);          
    safe_update_light_color(255, 200, 100, current_brightness); // 暖橙提示
    
    if(focused_sec < 60) { 
        speaker_say_chinese("已结束"); 
    } else {
        int min = (focused_sec + 30) / 60;
        int today = focus_stats_today_minutes();  
        char buf[128];
        if(today >= 0)
            snprintf(buf, sizeof(buf), "专注结束，本次%d分钟，今日已专注%d分钟，起来活动一下", min, today);
        else
            snprintf(buf, sizeof(buf), "专注结束，本次%d分钟，累计专注%d分钟，起来活动一下", min, focus_stats_total_minutes());
        
        speaker_say_chinese(buf);              
        ai_coach_end(min, today);              
    }

    // 🌟 核心优化：统一在这里做收尾清理！
    focus_mode = 0;
    focus_seconds = 0;
    safe_update_light_color(255, 255, 255, current_brightness); // 变回白灯
}

// ==========================================
// 专注钟后台运行大脑 (独立 Task)
// ==========================================
void focus_timer_task(void *pvParameters) {
    int sub_tick = 0;
    while(1) {
        /* 快速响应: hello/weather/end_req 每100ms检查一次 */
        if(hello_flag) { printf("[DBG] hello_flag=%d\n",hello_flag); hello_flag = 0; speaker_say_chinese("你好"); }
        if(weather_flag) { weather_flag = 0; weather_query(); }

        if(focus_end_req) {
            focus_end_req = 0;
            if(focus_mode == 1 || focus_mode == 2) {
                focus_finish(focus_seconds);
            }
        }
        /* 专注计时: 每10次(1秒) tick一次 */
        if(++sub_tick >= 10) {
            sub_tick = 0;
            if(focus_mode == 1) {
                focus_seconds++;
                int elapsed = focus_seconds;
                int len = focus_len;
                int r = 180 + (255-180) * elapsed / len;
                int g = 200 + (180-200) * elapsed / len;
                int b = 255 + (100-255) * elapsed / len;
                safe_update_light_color(r, g, b, current_brightness);
                if(elapsed == 1) {
                    if(!ai_coach_start(len/60, focus_stats_session_count()+1))
                        speaker_say_chinese("开始专注");
                }
                if(elapsed >= len) { focus_finish(len); }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// ==========================================
// 5. 主函数入口
// ==========================================
void app_main(void) {
    printf("System Booting...\n");
    /* 关掉板载 LED (常见 GPIO38/48) */
    gpio_set_direction(38, GPIO_MODE_OUTPUT); gpio_set_level(38, 0);
    gpio_set_direction(48, GPIO_MODE_OUTPUT); gpio_set_level(48, 0);
    //建立互斥锁
    lvgl_mux = xSemaphoreCreateMutex();
    light_state_mux = xSemaphoreCreateMutex(); // 灯带锁
    if (lvgl_mux == NULL || light_state_mux == NULL) {
        printf("致命错误：无法创建互斥锁！\n");
        return;
    }
    // 临时存放 MAC 地址的数组
    uint8_t my_mac[6];
    
    // 获取 Wi-Fi Station 模式下的 MAC 地址
    esp_read_mac(my_mac, ESP_MAC_WIFI_STA);
    
    printf("========================================\n");
    printf("[MAC] 本机(S3)的 MAC 地址是: %02X:%02X:%02X:%02X:%02X:%02X\n", 
           my_mac[0], my_mac[1], my_mac[2], my_mac[3], my_mac[4], my_mac[5]);
    printf("========================================\n");
    
    // 唤醒物理灯带硬件
    init_ws2812();
    
    // SPI 与屏幕初始化
    spi_bus_config_t buscfg = {
        .sclk_io_num = LCD_PIN_NUM_CLK,
        .mosi_io_num = LCD_PIN_NUM_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_H_RES * 80 * sizeof(uint16_t),
    };
    spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO);

    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = LCD_PIN_NUM_DC,
        .cs_gpio_num = LCD_PIN_NUM_CS,
        .pclk_hz = 40 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &io_handle);

    esp_lcd_panel_handle_t panel_handle = NULL;
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = LCD_PIN_NUM_RST,
        .rgb_endian = LCD_RGB_ENDIAN_BGR,
        .bits_per_pixel = 16,
    };
    esp_lcd_new_panel_ili9341(io_handle, &panel_config, &panel_handle);
    esp_lcd_panel_reset(panel_handle);
    esp_lcd_panel_init(panel_handle);
    esp_lcd_panel_invert_color(panel_handle, true);
    esp_lcd_panel_swap_xy(panel_handle, true);
    esp_lcd_panel_mirror(panel_handle, false, false);
    esp_lcd_panel_disp_on_off(panel_handle, true); 

    // LVGL 初始化
    lv_init();
    static lv_disp_draw_buf_t disp_buf;
    lv_color_t *buf1 = heap_caps_malloc(LCD_H_RES * 40 * sizeof(lv_color_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    
    if (buf1 == NULL) {
        printf("🚨 致命警告：内部 DMA 内存已彻底耗尽！屏幕无法启动！\n");
    } else {
        lv_disp_draw_buf_init(&disp_buf, buf1, NULL, LCD_H_RES * 40);
    }

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = LCD_H_RES;
    disp_drv.ver_res = LCD_V_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &disp_buf;
    disp_drv.user_data = panel_handle;
    lv_disp_drv_register(&disp_drv);

    esp_lcd_panel_io_callbacks_t cbs = { .on_color_trans_done = notify_lvgl_flush_ready };
    esp_lcd_panel_io_register_event_callbacks(io_handle, &cbs, &disp_drv);

    const esp_timer_create_args_t periodic_timer_args = { .callback = &increase_lvgl_tick, .name = "periodic_gui" };
    esp_timer_handle_t periodic_timer;
    esp_timer_create(&periodic_timer_args, &periodic_timer);
    esp_timer_start_periodic(periodic_timer, 2 * 1000);

    // 触摸与 UI 初始化
    touch_i2c_init();
    // 1. 优先绘制静态 UI，让屏幕立刻有画面
    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER; 
    indev_drv.read_cb = my_touchpad_read;   
    indev_drv.scroll_limit = 20;  
    indev_drv.gesture_limit = 40; 
    lv_indev_drv_register(&indev_drv);

    ui_init(); // 瞬间画出界面
    lv_obj_clear_flag(ui_Arc1, LV_OBJ_FLAG_CLICKABLE); 
    lv_obj_clear_flag(ui_Arc2, LV_OBJ_FLAG_CLICKABLE);
    lv_colorwheel_set_mode_fixed(ui_ColorwheelRGB, true);
    lv_obj_clear_flag(ui_Arc1, LV_OBJ_FLAG_GESTURE_BUBBLE); 
    lv_obj_add_flag(ui_Arc1, LV_OBJ_FLAG_ADV_HITTEST);

    // ==========================================
    // 🛑 核心错峰区：让系统缓口气，给电容回血 🛑
    // ==========================================
    printf("UI 绘制完毕！强制休眠 2 秒，准备承受 WiFi 启动电流冲击...\n");
    vTaskDelay(pdMS_TO_TICKS(2000)); 

    // 2. 启动吃电大户：WiFi 与网络同步
    printf("Starting WiFi...\n");
    wifi_and_time_init();

    // 3. 依赖 WiFi 的组件
    if (esp_now_init() == ESP_OK) {
        printf("[ESP-NOW] 初始化成功！\n");
        esp_now_register_recv_cb(espnow_recv_cb);
    } else {
        printf("[ESP-NOW] 致命错误：初始化失败！\n");
    }
    focus_stats_init();

    // 4. 启动后台任务
    gesture_queue = xQueueCreate(10, sizeof(gesture_msg_t));
    xTaskCreate(gesture_task, "gesture_task", 4096, NULL, 5, NULL);
    xTaskCreate(weather_task, "weather_task", 4096, NULL, 5, &weather_task_handle);

    // 5. 启动另一个吃电大户：喇叭与语音引擎
    printf("Initializing Speaker & Voice...\n");
    speaker_init(); 
    extern esp_err_t voice_handler_init(void);
    /*xTaskCreate(delayed_voice_start_task, "delay_voice", 4096, NULL, 5, NULL);*/voice_handler_init();

    printf("Engine Ready! Starting Sensor Pull...\n");
    lv_timer_create(sensor_timer_cb, 2000, NULL);  

    //  1. 启动专注钟后台任务
    xTaskCreate(focus_timer_task, "focus_timer", 12288, NULL, 4, NULL);

    //  2. 将 UI 刷屏主循环提升到最高优先级 6
    vTaskPrioritySet(NULL, 6);

    // 主循环
    while (1) {
        if (lvgl_mux && xSemaphoreTake(lvgl_mux, portMAX_DELAY)) {
            lv_timer_handler();
            xSemaphoreGive(lvgl_mux);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}