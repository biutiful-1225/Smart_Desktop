#include "focus_stats.h"
#include "esp_log.h"
#include "nvs.h"
#include "esp_sntp.h"
#include <time.h>
#include <stdlib.h>

static const char *TAG = "stats";
#define NVS_NS   "focus_stats"
#define K_COUNT  "total_cnt"
#define K_MIN    "total_min"

/* 历史累计(NVS镜像, 内存缓存) */
static int s_total_count   = 0;
static int s_total_minutes = 0;
/* 今日/本周累计(内存, 依赖SNTP) */
static int s_today_min = 0;
static int s_week_min  = 0;
static int s_day_id    = -1;   /* (年*1000+yday), 用于跨天清零 */
static int s_week_id   = -1;   /* ISO 年+周, 用于跨周清零 */
/* 本次开机次数 */
static int s_session_count = 0;

/* SNTP 是否已对上: 年份>=2020 即认为有效 */
bool focus_stats_time_valid(void)
{
    time_t now = time(NULL);
    struct tm ti;
    localtime_r(&now, &ti);
    return (ti.tm_year + 1900) >= 2020;
}

/* 算当前 day_id / week_id; 返回 false 表示时间无效 */
static bool current_date_ids(int *day_id, int *week_id)
{
    time_t now = time(NULL);
    struct tm ti;
    localtime_r(&now, &ti);
    if ((ti.tm_year + 1900) < 2020) return false;
    *day_id = (ti.tm_year + 1900) * 1000 + ti.tm_yday;
    char wk[8];
    strftime(wk, sizeof(wk), "%G%V", &ti);  /* ISO 周, 如 202625 */
    *week_id = atoi(wk);
    return true;
}

void focus_stats_init(void)
{
    /* 1. 载入 NVS 历史累计 */
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(h, K_COUNT, &v) == ESP_OK) s_total_count = v;
        if (nvs_get_i32(h, K_MIN, &v) == ESP_OK)   s_total_minutes = v;
        nvs_close(h);
    }
    ESP_LOGI(TAG, "历史累计: %d次 %d分钟", s_total_count, s_total_minutes);

    /* 注意：时区设置和 SNTP 启动已经统一交由 main_2.c 处理，此处省略以防冲突 */
}
void focus_stats_record(int focused_sec)
{
    if (focused_sec < 60) {            /* 不足1分钟: 视为误触, 不计 */
        ESP_LOGI(TAG, "本次仅%d秒, 不计入统计", focused_sec);
        return;
    }
    int min = (focused_sec + 30) / 60; /* 四舍五入到分钟 */
    s_session_count++;

    /* 历史累计: 写 NVS (每次完整结束只写一次) */
    s_total_count++;
    s_total_minutes += min;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, K_COUNT, s_total_count);
        nvs_set_i32(h, K_MIN, s_total_minutes);
        nvs_commit(h);
        nvs_close(h);
    } else {
        ESP_LOGW(TAG, "NVS 写入失败");
    }

    /* 今日/本周: 仅在时间有效时维护, 跨天/跨周自动清零 */
    int day_id, week_id;
    if (current_date_ids(&day_id, &week_id)) {
        if (day_id != s_day_id)  { s_today_min = 0; s_day_id = day_id; }
        if (week_id != s_week_id){ s_week_min = 0;  s_week_id = week_id; }
        s_today_min += min;
        s_week_min  += min;
    }
    ESP_LOGI(TAG, "记录: 本次%d分 累计%d分 今日%d 本周%d",
             min, s_total_minutes, s_today_min, s_week_min);
}

int focus_stats_total_count(void)   { return s_total_count; }
int focus_stats_total_minutes(void) { return s_total_minutes; }
int focus_stats_session_count(void) { return s_session_count; }
int focus_stats_today_minutes(void) { return focus_stats_time_valid() ? s_today_min : -1; }
int focus_stats_week_minutes(void)  { return focus_stats_time_valid() ? s_week_min  : -1; }
