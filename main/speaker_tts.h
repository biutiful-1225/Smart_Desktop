#ifndef SPEAKER_TTS_H
#define SPEAKER_TTS_H
#include "esp_err.h"

esp_err_t speaker_init(void);
void speaker_say_chinese(const char *text);
void speaker_say_pinyin(const char *pinyin);
void speaker_play_tone(int freq_hz, int duration_ms);

#endif