#include "app_config.h"
#include "config.h"

#include <Arduino.h>
#include <Preferences.h>
#include <string.h>

AppConfig g_cfg;

static Preferences s_prefs;
static bool s_dirty = false;
static uint32_t s_dirtyAt = 0;

void configCopyStr(char* dst, size_t dstSize, const char* src, size_t srcLen)
{
    if (dstSize == 0) return;
    if (src == nullptr) srcLen = 0;
    if (srcLen > dstSize - 1) srcLen = dstSize - 1;
    if (srcLen) memcpy(dst, src, srcLen);
    dst[srcLen] = 0;
}

static void loadString(const char* key, char* dst, size_t dstSize, const char* def)
{
    String v = s_prefs.getString(key, def ? def : "");
    if (v.length() > dstSize - 1) v.remove(dstSize - 1);
    strncpy(dst, v.c_str(), dstSize - 1);
    dst[dstSize - 1] = 0;
}

void configLoad()
{
    memset(&g_cfg, 0, sizeof(g_cfg));

    s_prefs.begin("pyramid", false);
    loadString("ssid", g_cfg.ssid, sizeof(g_cfg.ssid), DEFAULT_WIFI_SSID);
    loadString("pass", g_cfg.password, sizeof(g_cfg.password), DEFAULT_WIFI_PASS);
    loadString("key", g_cfg.apiKey, sizeof(g_cfg.apiKey), DEFAULT_OPENAI_KEY);
    loadString("stt_url", g_cfg.sttUrl, sizeof(g_cfg.sttUrl), DEFAULT_STT_URL);
    loadString("chat_url", g_cfg.chatUrl, sizeof(g_cfg.chatUrl), DEFAULT_CHAT_URL);
    loadString("tts_url", g_cfg.ttsUrl, sizeof(g_cfg.ttsUrl), DEFAULT_TTS_URL);
    loadString("stt_model", g_cfg.sttModel, sizeof(g_cfg.sttModel), DEFAULT_STT_MODEL);
    loadString("chat_model", g_cfg.chatModel, sizeof(g_cfg.chatModel), DEFAULT_CHAT_MODEL);
    loadString("tts_model", g_cfg.ttsModel, sizeof(g_cfg.ttsModel), DEFAULT_TTS_MODEL);
    loadString("tts_voice", g_cfg.ttsVoice, sizeof(g_cfg.ttsVoice), DEFAULT_TTS_VOICE);

    g_cfg.volume = s_prefs.getUChar("vol", DEFAULT_VOLUME);
    g_cfg.brightness = s_prefs.getUChar("bright", DEFAULT_BRIGHTNESS);
    s_prefs.end();

    if (g_cfg.volume > 100) g_cfg.volume = 100;
    if (g_cfg.brightness > 100) g_cfg.brightness = 100;

    Serial.printf("[CFG] ssid='%s' key=%s vol=%u bright=%u\n",
                  g_cfg.ssid[0] ? g_cfg.ssid : "<none>",
                  g_cfg.apiKey[0] ? "set" : "none",
                  g_cfg.volume, g_cfg.brightness);
}

void configSaveNow()
{
    s_prefs.begin("pyramid", false);
    s_prefs.putString("ssid", g_cfg.ssid);
    s_prefs.putString("pass", g_cfg.password);
    s_prefs.putString("key", g_cfg.apiKey);
    s_prefs.putString("stt_url", g_cfg.sttUrl);
    s_prefs.putString("chat_url", g_cfg.chatUrl);
    s_prefs.putString("tts_url", g_cfg.ttsUrl);
    s_prefs.putString("stt_model", g_cfg.sttModel);
    s_prefs.putString("chat_model", g_cfg.chatModel);
    s_prefs.putString("tts_model", g_cfg.ttsModel);
    s_prefs.putString("tts_voice", g_cfg.ttsVoice);
    s_prefs.putUChar("vol", g_cfg.volume);
    s_prefs.putUChar("bright", g_cfg.brightness);
    s_prefs.end();
    s_dirty = false;
    Serial.println("[CFG] saved");
}

void configMarkDirty()
{
    s_dirty = true;
    s_dirtyAt = millis();
}

void configTick()
{
    // Debounce NVS writes so volume/brightness swipes do not wear the flash.
    if (s_dirty && millis() - s_dirtyAt > 1500) {
        configSaveNow();
    }
}
