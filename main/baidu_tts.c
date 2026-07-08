#include "baidu_tts.h"
#include "speaker_tts.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "baidu_tts";

#define BD_API_KEY    "6nDeIj8okYSO8jvEG3bdgF9x"
#define BD_SECRET_KEY "UZhjkb22wZh0bxfcylL3bdVvZs8taZpJ"
#define BD_CUID       "ESP32"

static char s_token[256] = {0};
static short *s_pcm = NULL;
static int    s_pcm_off = 0;
static int    s_pcm_cap = 0;

/* URL encode */
static void url_encode(const char *src, char *dst, size_t dst_sz)
{
    const char *hex = "0123456789ABCDEF";
    while (*src && dst_sz > 3) {
        unsigned char c = (unsigned char)*src;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            *dst++ = c; dst_sz--;
        } else {
            *dst++ = '%'; *dst++ = hex[c >> 4]; *dst++ = hex[c & 15];
            dst_sz -= 3;
        }
        src++;
    }
    *dst = 0;
}

/* HTTP data event: 积累响应 */
static esp_err_t http_data(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA) {
        int remain = s_pcm_cap - s_pcm_off;
        if (e->data_len > remain) {
            int new_cap = s_pcm_cap * 2;
            short *p = heap_caps_realloc(s_pcm, new_cap, MALLOC_CAP_SPIRAM);
            if (!p) { ESP_LOGE(TAG, "OOM"); return ESP_FAIL; }
            s_pcm = p; s_pcm_cap = new_cap;
        }
        memcpy((char*)s_pcm + s_pcm_off, e->data, e->data_len);
        s_pcm_off += e->data_len;
    }
    return ESP_OK;
}

/* HTTP事件回调: 累积响应数据 */
static char s_token_rx[1024];
static int  s_token_rx_off;
static esp_err_t token_event(esp_http_client_event_t *e) {
    if(e->event_id==HTTP_EVENT_ON_DATA && s_token_rx_off+e->data_len<(int)sizeof(s_token_rx)){
        memcpy(s_token_rx+s_token_rx_off, e->data, e->data_len);
        s_token_rx_off += e->data_len;
    }
    return ESP_OK;
}

/* 获取 access_token */
bool baidu_tts_init(void)
{
    char url[384];
    snprintf(url, sizeof(url),
        "https://aip.baidubce.com/oauth/2.0/token"
        "?grant_type=client_credentials"
        "&client_id=%s&client_secret=%s",
        BD_API_KEY, BD_SECRET_KEY);

    s_token_rx_off = 0; s_token_rx[0] = 0;
    esp_http_client_config_t cfg = {
        .url = url, .method = HTTP_METHOD_POST,
        .timeout_ms = 10000,
        .event_handler = token_event,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) { ESP_LOGE(TAG, "token init fail"); return false; }
    esp_http_client_set_header(cli, "Content-Type", "application/json");
    esp_err_t err = esp_http_client_perform(cli);
    int st = (err==ESP_OK) ? esp_http_client_get_status_code(cli) : 0;
    esp_http_client_cleanup(cli);
    if(st!=200){ ESP_LOGW(TAG, "token HTTP %d: %.200s", st, s_token_rx); return false; }

    cJSON *r = cJSON_Parse(s_token_rx);
    if(!r) return false;
    cJSON *at = cJSON_GetObjectItem(r, "access_token");
    if(at && at->valuestring){
        snprintf(s_token, sizeof(s_token), "%s", at->valuestring);
        ESP_LOGI(TAG, "token ok");
    }
    cJSON_Delete(r);
    return (s_token[0]!=0);
}

/* 在线合成+播放 */
bool baidu_tts_say(const char *text)
{
    if (!s_token[0] && !baidu_tts_init()) return false; /* 延迟取token */

    /* URL encode 文本 */
    char encoded[1024];
    url_encode(text, encoded, sizeof(encoded));

    char url[1536];
    snprintf(url, sizeof(url),
        "https://tsn.baidu.com/text2audio"
        "?tex=%s&tok=%s&cuid=%s&ctp=1&lan=zh"
        "&spd=5&pit=5&vol=5&per=0&aue=4",
        encoded, s_token, BD_CUID);

    /* 分配 PCM 缓冲 (PSRAM) */
    if (!s_pcm) {
        s_pcm_cap = 128 * 1024;
        s_pcm = heap_caps_malloc(s_pcm_cap, MALLOC_CAP_SPIRAM);
        if (!s_pcm) return false;
    }
    s_pcm_off = 0;

    esp_http_client_config_t cfg = {
        .url = url, .method = HTTP_METHOD_POST,
        .timeout_ms = 15000,
        .event_handler = http_data,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return false;

    esp_err_t err = esp_http_client_perform(cli);
    int st = (err == ESP_OK) ? esp_http_client_get_status_code(cli) : 0;
    esp_http_client_cleanup(cli);

    if (st != 200 || s_pcm_off <= 0) {
        ESP_LOGW(TAG, "TTS HTTP %d, %d bytes", st, s_pcm_off);
        return false;
    }

    /* PCM 数据: 16kHz 16bit mono, 直接 I2S 播放 */
    int samples = s_pcm_off / sizeof(short);
    ESP_LOGI(TAG, "在线TTS: %d采样 %.1f秒", samples, (float)samples/16000);
    speaker_play_pcm(s_pcm, samples);
    return true;
}
