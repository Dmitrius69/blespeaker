#pragma once
#include <stddef.h>
#include <stdint.h>

struct AppConfig {
    char ssid[33];
    char password[65];
    char apiKey[257];
    char sttUrl[129];
    char chatUrl[129];
    char ttsUrl[129];
    char sttModel[65];
    char chatModel[65];
    char ttsModel[65];
    char ttsVoice[33];
    uint8_t volume;
    uint8_t brightness;
};

extern AppConfig g_cfg;

void configLoad();
void configSaveNow();
void configMarkDirty();
void configTick();
void configCopyStr(char* dst, size_t dstSize, const char* src, size_t srcLen);
