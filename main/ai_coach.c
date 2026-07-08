#include "ai_coach.h"
#include "speaker_tts.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

extern bool weather_ready;
static const char *TAG = "ai";

#define ZHIPU_KEY ""
#define ZHIPU_URL "https://open.bigmodel.cn/api/paas/v4/chat/completions"

static char s_rx[2048];
static int  s_rx_off;

static esp_err_t ai_event(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA && s_rx_off + e->data_len < (int)sizeof(s_rx)) {
        memcpy(s_rx + s_rx_off, e->data, e->data_len);
        s_rx_off += e->data_len;
        s_rx[s_rx_off] = 0;
    }
    return ESP_OK;
}

/* 去掉 LLM 返回里首尾的引号/空白/换行 */
static void clean_reply(char *s)
{
    int n = strlen(s);
    /* 去尾部空白/换行/引号 */
    while (n > 0 && (s[n-1]=='\n'||s[n-1]=='\r'||s[n-1]==' '||s[n-1]=='"'||s[n-1]=='\'')) s[--n]=0;
    /* 去首部 */
    int i = 0;
    while (s[i]=='\n'||s[i]=='\r'||s[i]==' '||s[i]=='"'||s[i]=='\'') i++;
    if (i) memmove(s, s+i, strlen(s+i)+1);
}

/* 调用 glm-4-flash. prompt->out. 成功返回true. */
static bool ai_chat(const char *prompt, char *out, size_t out_sz)
{
    if (!weather_ready) { ESP_LOGW(TAG,"未联网, AI降级"); return false; }

    /* 构造请求体 (cJSON 自动处理中文/引号转义) */
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", "glm-4-flash");
    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "user");
    cJSON_AddStringToObject(m, "content", prompt);
    cJSON_AddItemToArray(msgs, m);
    cJSON_AddNumberToObject(root, "max_tokens", 100);
    cJSON_AddNumberToObject(root, "temperature", 0.8);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return false;

    s_rx_off = 0; s_rx[0] = 0;
    esp_http_client_config_t cfg = {
        .url = ZHIPU_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 12000,
        .event_handler = ai_event,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) { free(body); return false; }
    esp_http_client_set_header(cli, "Content-Type", "application/json");
    esp_http_client_set_header(cli, "Authorization", "Bearer " ZHIPU_KEY);
    esp_http_client_set_post_field(cli, body, strlen(body));

    esp_err_t err = esp_http_client_perform(cli);
    int st = (err==ESP_OK) ? esp_http_client_get_status_code(cli) : 0;
    esp_http_client_cleanup(cli);
    free(body);

    if (st != 200) { ESP_LOGW(TAG,"HTTP %d: %.200s", st, s_rx); return false; }

    /* 解析 choices[0].message.content */
    bool ok = false;
    cJSON *r = cJSON_Parse(s_rx);
    if (r) {
        cJSON *ch = cJSON_GetObjectItem(r, "choices");
        cJSON *c0 = ch ? cJSON_GetArrayItem(ch, 0) : NULL;
        cJSON *msg = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
        cJSON *content = msg ? cJSON_GetObjectItem(msg, "content") : NULL;
        if (content && content->valuestring) {
            snprintf(out, out_sz, "%s", content->valuestring);
            clean_reply(out);
            ok = (out[0] != 0);
        }
        cJSON_Delete(r);
    }
    if (ok) ESP_LOGI(TAG,"AI: %s", out);
    return ok;
}

/* 从系统时钟取中文时间上下文(清晨/上午/下午/夜晚) */
static const char* time_context(void)
{
    time_t now = time(NULL);
    struct tm ti;
    localtime_r(&now, &ti);
    int h = ti.tm_hour;
    if (h < 6)  return "夜深人静";
    if (h < 9)  return "清晨";
    if (h < 12) return "上午";
    if (h < 14) return "午后";
    if (h < 18) return "下午";
    if (h < 21) return "傍晚";
    return "夜晚";
}

bool ai_coach_start(int focus_min, int session_no)
{
    char prompt[512], reply[192];
    snprintf(prompt, sizeof(prompt),
        "你是专注力教练，风格温暖多变、不模板化。"
        "现在是%s。用户即将开始%d分钟专注，今天第%d次。"
        "请给一句个性化鼓励，30字以内，自然口语化。"
        "可以引用名言、打比喻、结合时间氛围。"
        "每次回答要不同风格（这次哲理、下次幽默、再下次温暖），不要传统四字成语。"
        "只输出鼓励本身，不要引号、表情、解释。",
        time_context(), focus_min, session_no);
    if (!ai_chat(prompt, reply, sizeof(reply))) return false;
    speaker_say_chinese(reply);
    return true;
}

bool ai_coach_end(int focus_min, int today_min)
{
    char prompt[512], reply[192];
    if (today_min >= 0)
        snprintf(prompt, sizeof(prompt),
            "你是专注力教练。用户刚完成%d分钟专注，今天累计%d分钟。"
            "请给一句肯定或复盘，30字以内，自然口语。"
            "风格轻松不严肃，可引用名言或给个小结。"
            "每次要不同（有时赞美坚持、有时肯定自律、有时鼓励放松）。"
            "只输出本身，不要引号、表情、解释。",
            focus_min, today_min);
    else
        snprintf(prompt, sizeof(prompt),
            "你是专注力教练。用户刚完成%d分钟专注。"
            "请给一句肯定，30字以内。"
            "只输出本身，不要引号、表情、解释。",
            focus_min);
    if (!ai_chat(prompt, reply, sizeof(reply))) return false;
    speaker_say_chinese(reply);
    return true;
}
