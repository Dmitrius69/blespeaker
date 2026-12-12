#include "wifi_manager.h"
#include "app_config.h"
#include "app_state.h"
#include "config.h"

#include <Arduino.h>
#include <WiFi.h>

static bool s_started = false;
static uint32_t s_startedAt = 0;
static uint32_t s_lastRetry = 0;
static bool s_announced = false;

static void startConnect()
{
    if (!g_cfg.ssid[0]) {
        Serial.println("[WiFi] SSID is empty; provision over BLE");
        g_wifiConnected = false;
        return;
    }

    Serial.printf("[WiFi] connecting to '%s'...\n", g_cfg.ssid);
    WiFi.disconnect(true, false);
    delay(50);
    WiFi.begin(g_cfg.ssid, g_cfg.password);
    s_started = true;
    s_startedAt = millis();
    s_announced = false;
    g_wifiConnected = false;
    g_state = SysState::WIFI_CONNECTING;
}

void wifiInit()
{
    WiFi.persistent(false);

    // Keep Wi-Fi modem sleep enabled. ESP-IDF aborts at boot with
    // "Should enable WiFi modem sleep when both WiFi and Bluetooth are
    // enabled" if power save is turned off while the BT controller runs,
    // which caused a permanent reboot loop. MIN_MODEM is also required for
    // Wi-Fi/BLE coexistence on the shared 2.4 GHz antenna.
    // Set it before wifi_start so the driver never starts with PS disabled.
    WiFi.setSleep(true);

    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);

    s_lastRetry = millis();
    if (g_cfg.ssid[0]) {
        startConnect();
    } else {
        g_state = SysState::IDLE;
    }
}

void wifiTick()
{
    wl_status_t st = WiFi.status();

    if (st == WL_CONNECTED) {
        if (!g_wifiConnected) {
            g_wifiConnected = true;
            Serial.printf("[WiFi] connected: %s RSSI=%d\n",
                          WiFi.localIP().toString().c_str(), WiFi.RSSI());
            if (!g_aiBusy && g_state == SysState::WIFI_CONNECTING) {
                g_state = SysState::IDLE;
            }
        }
        return;
    }

    if (g_wifiConnected) {
        g_wifiConnected = false;
        Serial.println("[WiFi] lost connection");
    }

    if (!g_cfg.ssid[0]) return;

    if (!s_started) {
        if (millis() - s_lastRetry > 5000) {
            s_lastRetry = millis();
            startConnect();
        }
        return;
    }

    if (millis() - s_startedAt > 20000) {
        Serial.println("[WiFi] connect timeout, retrying in 10 s");
        WiFi.disconnect(true, false);
        s_started = false;
        s_lastRetry = millis();
        if (!g_aiBusy) g_state = SysState::IDLE;
    }
}

void wifiReconnect()
{
    Serial.println("[WiFi] reconnect requested");
    WiFi.disconnect(true, false);
    s_started = false;
    s_lastRetry = 0;
    g_wifiConnected = false;
    s_announced = false;
    startConnect();
}

bool wifiIsConnected()
{
    return g_wifiConnected;
}

int wifiRssi()
{
    return g_wifiConnected ? WiFi.RSSI() : 0;
}
