#include "ai_assistant.h"
#include "app_config.h"
#include "app_state.h"
#include "audio_system.h"
#include "ble_audio.h"
#include "config.h"
#include "screen_status.h"
#include "led_effects.h"
#include "touch_input.h"
#include "wifi_manager.h"

#include <Arduino.h>
#include <WiFi.h>
#include <string.h>

static uint32_t s_lastStatusMs = 0;

static void setAiConfigString(const ControlMessage& message, char* dst,
                              size_t dstSize, const char* name)
{
    if (!message.len) {
        Serial.printf("[CFG] %s cannot be empty\n", name);
        return;
    }
    if (message.len >= dstSize) {
        Serial.printf("[CFG] %s is too long (max %u bytes)\n",
                      name, (unsigned)(dstSize - 1));
        return;
    }

    configCopyStr(dst, dstSize, (const char*)message.data, message.len);
    configMarkDirty();
    Serial.printf("[CFG] %s updated\n", name);
}

static void handleBleControl()
{
    ControlMessage m;
    while (blePopControl(m)) {
        switch (m.cmd) {
            case CTRL_VOLUME:
                if (m.len >= 1) {
                    g_cfg.volume = m.data[0] > 100 ? 100 : m.data[0];
                    audioSetVolume(g_cfg.volume);
                    configMarkDirty();
                    Serial.printf("[CTRL] volume=%u\n", g_cfg.volume);
                }
                break;

            case CTRL_BRIGHTNESS:
                if (m.len >= 1) {
                    g_cfg.brightness = m.data[0] > 100 ? 100 : m.data[0];
                    configMarkDirty();
                    Serial.printf("[CTRL] brightness=%u\n", g_cfg.brightness);
                }
                break;

            case CTRL_AI_START:
                aiRequest("ble");
                break;

            case CTRL_AUDIO_STOP:
                audioFlush();
                audioStopPlayback();
                break;

            case CTRL_SET_SSID:
                configCopyStr(g_cfg.ssid, sizeof(g_cfg.ssid),
                              (const char*)m.data, m.len);
                configMarkDirty();
                Serial.printf("[CTRL] ssid='%s'\n", g_cfg.ssid);
                break;

            case CTRL_SET_PASS:
                configCopyStr(g_cfg.password, sizeof(g_cfg.password),
                              (const char*)m.data, m.len);
                configMarkDirty();
                Serial.println("[CTRL] password updated");
                break;

            case CTRL_SET_KEY:
                configCopyStr(g_cfg.apiKey, sizeof(g_cfg.apiKey),
                              (const char*)m.data, m.len);
                configSaveNow();
                Serial.println("[CTRL] API key updated");
                break;

            case CTRL_SET_STT_URL:
                setAiConfigString(m, g_cfg.sttUrl, sizeof(g_cfg.sttUrl), "STT URL");
                break;

            case CTRL_SET_CHAT_URL:
                setAiConfigString(m, g_cfg.chatUrl, sizeof(g_cfg.chatUrl), "chat URL");
                break;

            case CTRL_SET_TTS_URL:
                setAiConfigString(m, g_cfg.ttsUrl, sizeof(g_cfg.ttsUrl), "TTS URL");
                break;

            case CTRL_SET_STT_MODEL:
                setAiConfigString(m, g_cfg.sttModel, sizeof(g_cfg.sttModel), "STT model");
                break;

            case CTRL_SET_CHAT_MODEL:
                setAiConfigString(m, g_cfg.chatModel, sizeof(g_cfg.chatModel), "chat model");
                break;

            case CTRL_SET_TTS_MODEL:
                setAiConfigString(m, g_cfg.ttsModel, sizeof(g_cfg.ttsModel), "TTS model");
                break;

            case CTRL_SET_TTS_VOICE:
                setAiConfigString(m, g_cfg.ttsVoice, sizeof(g_cfg.ttsVoice), "TTS voice");
                break;

            case CTRL_WIFI_SAVE:
                configSaveNow();
                wifiReconnect();
                break;

            case CTRL_WIFI_CLEAR:
                memset(g_cfg.ssid, 0, sizeof(g_cfg.ssid));
                memset(g_cfg.password, 0, sizeof(g_cfg.password));
                configSaveNow();
                WiFi.disconnect(true, false);
                g_wifiConnected = false;
                g_state = SysState::IDLE;
                Serial.println("[CTRL] Wi-Fi credentials cleared");
                break;

            case CTRL_STATUS:
                bleSendStatus();
                break;

            default:
                Serial.printf("[CTRL] unknown cmd 0x%02X\n", m.cmd);
                break;
        }
    }
}

static void printStatus()
{
    Serial.printf("[STATUS] state=%s wifi=%d ble=%d ai=%d vol=%u bright=%u heap=%u psram=%u\n",
                  stateName(g_state),
                  g_wifiConnected ? 1 : 0,
                  g_bleConnected ? 1 : 0,
                  g_aiBusy ? 1 : 0,
                  g_cfg.volume,
                  g_cfg.brightness,
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getFreePsram());
}

void setup()
{
    Serial.begin(115200);
    delay(400);

    Serial.println();
    Serial.println("==============================================");
    Serial.printf(" %s %s\n", FW_NAME, FW_VERSION);
    Serial.println(" AtomS3R + Voice Pyramid");
    Serial.println("==============================================");

    configLoad();

    screenStatusInit();

    if (!audioInit()) {
        Serial.println("[MAIN] audio init failed, continuing in degraded mode");
    }

    ledsInit();
    bleInit();
    wifiInit();
    aiInit();
    touchInit();
    audioStartTask();

    Serial.printf("[MAIN] heap=%u psram=%u\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
    Serial.println("[MAIN] tap left/right or button -> AI; swipe left -> volume; swipe right -> brightness");
    Serial.println("[MAIN] BLE name: " BLE_DEVICE_NAME);
}

void loop()
{
    touchTick();
    handleBleControl();
    bleTick();
    wifiTick();
    screenStatusTick();
    configTick();
    ledsTick();

    uint32_t now = millis();
    if (now - s_lastStatusMs > 2000) {
        s_lastStatusMs = now;
        bleSendStatus();
    }

    static uint32_t lastPrintMs = 0;
    if (now - lastPrintMs > 5000) {
        lastPrintMs = now;
        printStatus();
    }

    delay(5);
}
