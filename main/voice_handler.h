#ifndef VOICE_HANDLER_H
#define VOICE_HANDLER_H
#include "esp_err.h"
#define I2S_MIC_BCK GPIO_NUM_42
#define I2S_MIC_WS  GPIO_NUM_40
#define I2S_MIC_SD  GPIO_NUM_41
#define AFE_SAMPLE_RATE 16000
#define AFE_FRAME_LENGTH 512
esp_err_t voice_handler_init(void);
#endif
