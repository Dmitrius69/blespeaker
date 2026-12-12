#include "touch_input.h"
#include "ai_assistant.h"
#include "app_config.h"
#include "app_state.h"
#include "audio_system.h"
#include "config.h"

#include <Arduino.h>
#include "M5EchoPyramid.h"

// Touch mask: bit0 = TP1, bit1 = TP2 (left side),
//             bit2 = TP3, bit3 = TP4 (right side).
// This matches the M5Stack Voice Pyramid reference implementation:
//   TP1 -> TP2  = swipe up   (volume +)
//   TP2 -> TP1  = swipe down (volume -)
//   TP4 -> TP3  = swipe up   (brightness +)
//   TP3 -> TP4  = swipe down (brightness -)
static uint8_t s_lastMask = 0;
static bool s_touchValid = false;
static uint8_t s_leftFirst = 0;
static uint8_t s_rightFirst = 0;
static uint32_t s_leftFirstMs = 0;
static uint32_t s_rightFirstMs = 0;
static uint32_t s_touchStart = 0;
static bool s_hadSwipe = false;
static uint32_t s_lastTapMs = 0;

static bool s_btnPrev = false;
static uint32_t s_btnDownMs = 0;

static void applyVolumeDelta(int delta)
{
    int v = (int)g_cfg.volume + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    g_cfg.volume = (uint8_t)v;
    audioSetVolume(g_cfg.volume);
    configMarkDirty();
    Serial.printf("[TOUCH] volume=%u\n", g_cfg.volume);
}

static void applyBrightnessDelta(int delta)
{
    int v = (int)g_cfg.brightness + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    g_cfg.brightness = (uint8_t)v;
    configMarkDirty();
    Serial.printf("[TOUCH] brightness=%u\n", g_cfg.brightness);
}

static void swipePress(uint32_t now, bool left, uint8_t touch)
{
    uint8_t& first = left ? s_leftFirst : s_rightFirst;
    uint32_t& firstMs = left ? s_leftFirstMs : s_rightFirstMs;

    if (first == 0 || now - firstMs > SWIPE_WINDOW_MS) {
        first = touch;
        firstMs = now;
        return;
    }

    int delta = 0;
    if (left) {
        if (first == 1 && touch == 2) delta = VOLUME_STEP;
        else if (first == 2 && touch == 1) delta = -VOLUME_STEP;
#if SWIPE_INVERT_LEFT
        delta = -delta;
#endif
        if (delta) {
            applyVolumeDelta(delta);
            first = 0;
            s_hadSwipe = true;
        }
    } else {
        if (first == 3 && touch == 4) delta = -BRIGHTNESS_STEP;
        else if (first == 4 && touch == 3) delta = BRIGHTNESS_STEP;
#if SWIPE_INVERT_RIGHT
        delta = -delta;
#endif
        if (delta) {
            applyBrightnessDelta(delta);
            first = 0;
            s_hadSwipe = true;
        }
    }
}

static void handleTap()
{
    uint32_t now = millis();
    if (now - s_lastTapMs < 400) return;
    s_lastTapMs = now;

    if (g_aiBusy) {
        Serial.println("[TOUCH] tap -> stop AI");
        aiCancel();
    } else {
        Serial.println("[TOUCH] tap -> AI");
        aiRequest("tap");
    }
}

void touchInit()
{
    pinMode(PIN_BUTTON, INPUT_PULLUP);
    s_btnPrev = (digitalRead(PIN_BUTTON) == LOW);
}

void touchTick()
{
    static uint32_t lastPoll = 0;
    uint32_t now = millis();
    if (now - lastPoll < TOUCH_POLL_MS) return;
    lastPoll = now;

    uint8_t mask = audioDevice().ctrl().getTouchRaw();

    if (!s_touchValid) {
        s_touchValid = true;
        s_lastMask = mask;
        if (mask) {
            s_touchStart = now;
            s_hadSwipe = false;
        }
    } else if (mask != s_lastMask) {
        uint8_t pressed = (uint8_t)(mask & ~s_lastMask);

        if (!s_lastMask && mask) {
            s_touchStart = now;
            s_hadSwipe = false;
        }

        for (uint8_t pad = 1; pad <= 4; pad++) {
            if (pressed & (1U << (pad - 1))) {
                audioTriggerTouchSound(pad);
            }
        }

        if (pressed & 0x01) swipePress(now, true, 1);
        if (pressed & 0x02) swipePress(now, true, 2);
        if (pressed & 0x04) swipePress(now, false, 3);
        if (pressed & 0x08) swipePress(now, false, 4);

        // A finger lifted from a whole side resets that side's swipe pairing.
        if ((mask & 0x03) == 0) s_leftFirst = 0;
        if ((mask & 0x0C) == 0) s_rightFirst = 0;

        // Drop stale pairing.
        if (s_leftFirst && now - s_leftFirstMs > SWIPE_WINDOW_MS) s_leftFirst = 0;
        if (s_rightFirst && now - s_rightFirstMs > SWIPE_WINDOW_MS) s_rightFirst = 0;

        if (!mask && s_lastMask) {
            uint32_t dur = now - s_touchStart;
            if (!s_hadSwipe && dur <= TAP_MAX_MS) {
                handleTap();
            }
        }

        s_lastMask = mask;
    }

    // Onboard AtomS3R button (GPIO41, active low)
    bool btn = (digitalRead(PIN_BUTTON) == LOW);
    if (btn && !s_btnPrev) {
        s_btnDownMs = now;
    } else if (!btn && s_btnPrev) {
        uint32_t dur = now - s_btnDownMs;
        if (dur > 50 && dur < 1200) {
            handleTap();
        }
    }
    s_btnPrev = btn;
}
