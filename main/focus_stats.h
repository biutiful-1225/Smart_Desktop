#ifndef FOCUS_STATS_H
#define FOCUS_STATS_H
#include <stdbool.h>

/* 专注统计模块
 * - 历史累计(总次数/总分钟): 存 NVS, 断电不丢, 不依赖时间
 * - 今日/本周累计: 内存, 不断电保留; 依赖 SNTP 对时按日期归桶
 * - 不联网降级: 只更新历史累计, 今日/本周返回 -1
 * - NVS 仅在每次专注完整结束时写一次, 保护 Flash 寿命
 */

void focus_stats_init(void);   /* 开机调用: 载入NVS历史 + (若已联网)启动SNTP异步对时 */

/* 一次专注结束时调用. focused_sec=实际已专注秒数.
 * 不足 60 秒视为误触, 不计入任何统计也不增加次数. */
void focus_stats_record(int focused_sec);

bool focus_stats_time_valid(void);    /* SNTP 是否已对上有效时间 */
int  focus_stats_total_count(void);   /* 历史总次数 */
int  focus_stats_total_minutes(void); /* 历史总专注分钟 */
int  focus_stats_today_minutes(void); /* 今日分钟; 时间无效返回 -1 */
int  focus_stats_week_minutes(void);  /* 本周分钟; 时间无效返回 -1 */
int  focus_stats_session_count(void); /* 本次开机以来第几次(从1计) */

#endif
