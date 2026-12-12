#include "screen_status.h"

#include "app_config.h"
#include "app_state.h"

#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>

static uint32_t s_lastSpectrumFrame = 0;
static uint32_t s_lastStatusCheck = 0;
static bool s_lastWifiConnected = false;
static String s_lastSsid;
static SysState s_lastState = SysState::BOOT;
static bool s_displayReady = false;

static String currentSsid()
{
    String ssid = g_wifiConnected ? WiFi.SSID() : String(g_cfg.ssid);
    if (ssid.isEmpty()) ssid = "(SSID not set)";
    if (ssid.length() > 19) ssid = ssid.substring(0, 19);
    return ssid;
}

static void drawStatus(const String& ssid)
{
    M5.Display.fillRect(0, 0, 128, 62, TFT_BLACK);
    M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
    M5.Display.setTextSize(1);
    M5.Display.drawString("AtomS3R", 4, 4);

    uint16_t statusColor = g_wifiConnected ? TFT_GREEN : TFT_RED;
    M5.Display.fillCircle(7, 25, 3, statusColor);
    M5.Display.drawString(g_wifiConnected ? "Wi-Fi connected" : "Wi-Fi disconnected", 14, 20);

    M5.Display.drawString("SSID:", 4, 38);
    M5.Display.drawString(ssid, 4, 48);
}

void screenStatusInit()
{
    auto config = M5.config();
    config.fallback_board = m5::board_t::board_M5AtomS3R;
    config.internal_mic = false;
    config.internal_spk = false;
    config.internal_imu = false;
    config.internal_rtc = false;
    M5.begin(config);
    s_displayReady = M5.Display.width() > 0 && M5.Display.height() > 0;
    Serial.printf("[SCREEN] board=%d displays=%u size=%dx%d\n",
                  static_cast<int>(M5.getBoard()),
                  static_cast<unsigned>(M5.getDisplayCount()),
                  M5.Display.width(), M5.Display.height());
    if (!s_displayReady) {
        Serial.println("[SCREEN] display unavailable");
        return;
    }

    M5.Display.setRotation(0);
    M5.Display.fillScreen(TFT_BLACK);
    s_lastWifiConnected = !g_wifiConnected;
    s_lastState = SysState::BOOT;
    s_lastSsid = "";
    s_lastStatusCheck = millis();
    drawStatus(currentSsid());
}

void screenStatusTick()
{
    if (!s_displayReady) return;

    uint32_t now = millis();
    bool stateChanged = g_wifiConnected != s_lastWifiConnected || g_state != s_lastState;
    if (stateChanged || now - s_lastStatusCheck >= 250) {
        s_lastStatusCheck = now;
        String ssid = currentSsid();
        if (stateChanged || ssid != s_lastSsid) {
            s_lastWifiConnected = g_wifiConnected;
            s_lastSsid = ssid;
            s_lastState = g_state;
            drawStatus(ssid);
            M5.Display.fillRect(0, 62, 128, 66, TFT_BLACK);
            if (g_state == SysState::LISTENING) {
                M5.Display.setTextColor(TFT_CYAN, TFT_BLACK);
                M5.Display.drawString("MIC SPECTRUM", 4, 66);
                M5.Display.setTextColor(TFT_DARKGREY, TFT_BLACK);
                M5.Display.drawString("125Hz", 4, 119);
                M5.Display.drawString("6kHz", 96, 119);
            } else {
                M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
                M5.Display.drawString(stateName(g_state), 4, 72);
            }
        }
    }

    if (g_state != SysState::LISTENING || now - s_lastSpectrumFrame < 80) return;
    s_lastSpectrumFrame = now;

    M5.Display.fillRect(4, 82, 120, 34, TFT_BLACK);
    for (uint8_t band = 0; band < 8; band++) {
        uint8_t level = g_micSpectrum[band];
        int height = (level * 32) / 255;
        int x = 5 + band * 15;
        M5.Display.fillRect(x, 115 - height, 9, height, TFT_CYAN);
    }
}
