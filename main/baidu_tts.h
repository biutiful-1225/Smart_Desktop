#ifndef BAIDU_TTS_H
#define BAIDU_TTS_H
#include <stdbool.h>

/* 百度在线语音合成 (PCM 16K 16bit mono).
 * 返回原始PCM直接I2S播放, 音质远优于离线xiaoxin.
 * 失败返回false, 调用方应降级离线TTS. */

bool baidu_tts_init(void);          /* 开机调用: 获取access_token */
bool baidu_tts_say(const char *text); /* 在线合成+播放; 失败返回false */

#endif
