#ifndef AI_COACH_H
#define AI_COACH_H
#include <stdbool.h>

/* AI 专注教练 (智谱 glm-4-flash, 免费).
 * 联网时生成个性化鼓励/复盘并 TTS 播报.
 * 失败(无网/超时/错误)返回 false, 调用方应降级为本地固定文案. */

bool ai_coach_start(int focus_min, int session_no); /* 开场鼓励; session_no=即将开始的今日第几次 */
bool ai_coach_end(int focus_min, int today_min);    /* 结束复盘; today_min<0 表示未联网时传累计 */

#endif
