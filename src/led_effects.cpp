#include "led_effects.h"
#include "app_config.h"
#include "app_state.h"
#include "audio_system.h"
#include "config.h"

#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <string.h>

// STM32 register map: each channel holds 14 LEDs x 4 bytes {B,G,R,0}.
// Writing the whole 56-byte block is one I2C transaction instead of 14.
static constexpr uint8_t PYRAMID_I2C_ADDR = 0x1A;
static constexpr uint8_t RGB1_BASE = 0x20;
static constexpr uint8_t RGB2_BASE = 0x60;

static uint32_t s_lastFrame = 0;
static uint8_t s_lastBrightness = 255;

static void hsv2rgb(float h, float s, float v, uint8_t& r, uint8_t& g, uint8_t& b)
{
    h = fmodf(h, 1.0f);
    if (h < 0) h += 1.0f;

    float hh = h * 6.0f;
    int i = (int)hh;
    float f = hh - i;
    float p = v * (1.0f - s);
    float q = v * (1.0f - f * s);
    float t = v * (1.0f - (1.0f - f) * s);

    float rf, gf, bf;
    switch (i % 6) {
        case 0: rf = v; gf = t; bf = p; break;
        case 1: rf = q; gf = v; bf = p; break;
        case 2: rf = p; gf = v; bf = t; break;
        case 3: rf = p; gf = q; bf = v; break;
        case 4: rf = t; gf = p; bf = v; break;
        default: rf = v; gf = p; bf = q; break;
    }

    if (rf < 0) rf = 0;
    if (gf < 0) gf = 0;
    if (bf < 0) bf = 0;
    if (rf > 1) rf = 1;
    if (gf > 1) gf = 1;
    if (bf > 1) bf = 1;

    r = (uint8_t)(rf * 255.0f);
    g = (uint8_t)(gf * 255.0f);
    b = (uint8_t)(bf * 255.0f);
}

static void writeChannel(uint8_t baseReg, const uint8_t* data, size_t len)
{
    Wire1.beginTransmission(PYRAMID_I2C_ADDR);
    Wire1.write(baseReg);
    Wire1.write(data, (uint8_t)len);
    Wire1.endTransmission();
}

void ledsInit()
{
    s_lastBrightness = g_cfg.brightness;
    audioSetBrightness(s_lastBrightness);
}

void ledsTick()
{
    uint32_t now = millis();
    if (now - s_lastFrame < 40) return;
    s_lastFrame = now;

    if (g_cfg.brightness != s_lastBrightness) {
        s_lastBrightness = g_cfg.brightness;
        audioSetBrightness(s_lastBrightness);
    }

    float t = now / 1000.0f;
    float level = g_audioLevel / 255.0f;
    float mic = g_micLevel / 255.0f;

    uint8_t block[56];
    memset(block, 0, sizeof(block));

    for (int i = 0; i < 14; i++) {
        float hue = 0.55f;
        float sat = 1.0f;
        float val = 0.0f;

        switch (g_state) {
            case SysState::BOOT:
            case SysState::WIFI_CONNECTING:
                hue = 0.08f;
                val = 0.18f + 0.55f * (0.5f + 0.5f * sinf(t * 6.0f));
                break;

            case SysState::IDLE:
                hue = g_wifiConnected ? 0.52f : 0.60f;
                val = 0.05f + 0.10f * (0.5f + 0.5f * sinf(t * 1.4f - i * 0.25f));
                break;

            case SysState::BT_AUDIO:
                hue = fmodf(t * 0.035f + i * 0.018f, 1.0f);
                val = 0.12f + 0.88f * level;
                break;

            case SysState::LISTENING:
                hue = 0.36f;
                val = 0.12f + 0.88f * mic;
                val += 0.10f * (0.5f + 0.5f * sinf(t * 8.0f));
                break;

            case SysState::THINKING: {
                int pos = (int)(now / 60) % 14;
                int d = i - pos;
                if (d < 0) d = -d;
                if (d > 7) d = 14 - d;
                hue = 0.60f;
                val = 0.04f + 0.60f * expf(-(float)(d * d) / 4.0f);
                break;
            }

            case SysState::SPEAKING:
                hue = 0.78f;
                val = 0.12f + 0.88f * level;
                break;

            case SysState::ERROR:
                hue = 0.0f;
                sat = 1.0f;
                val = (sinf(t * 10.0f) > 0) ? 0.75f : 0.03f;
                break;
        }

        if (val < 0) val = 0;
        if (val > 1) val = 1;

        uint8_t r, g, b;
        hsv2rgb(hue, sat, val, r, g, b);

        block[i * 4 + 0] = b;
        block[i * 4 + 1] = g;
        block[i * 4 + 2] = r;
        block[i * 4 + 3] = 0;
    }

    writeChannel(RGB1_BASE, block, sizeof(block));
    writeChannel(RGB2_BASE, block, sizeof(block));
}
