#include "audio_system.h"
#include "app_config.h"
#include "app_state.h"
#include "config.h"
#include "pcm_ring.h"

#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <string.h>

#include "M5EchoPyramid.h"

static M5EchoPyramid s_ep;
static PcmRing s_bleRing;

static volatile const int16_t* s_aiBuf = nullptr;
static volatile size_t s_aiLen = 0;
static volatile size_t s_aiPos = 0;
static volatile bool s_aiActive = false;
static volatile bool s_aiDone = true;

static bool s_btPlaying = false;
static uint32_t s_lastBleMs = 0;

static TaskHandle_t s_audioTask = nullptr;

M5EchoPyramid& audioDevice()
{
    return s_ep;
}

static uint8_t pcmLevel(const int16_t* pcm, size_t n)
{
    if (!n) return 0;
    uint64_t acc = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t v = pcm[i];
        acc += (uint64_t)(v * v);
    }
    float rms = sqrtf((float)(acc / n));
    int level = (int)(rms / 48.0f);
    if (level > 255) level = 255;
    return (uint8_t)level;
}

bool audioInit()
{
    Serial.println("[AUDIO] init Voice Pyramid...");

    // The library calls Wire1.begin() itself, but doing it here first lets us
    // override the bus speed and makes failures easier to diagnose.
    Wire1.begin(PIN_EXT_SDA, PIN_EXT_SCL, 400000);
    delay(30);

    bool ok = s_ep.begin(&Wire1, PIN_EXT_SDA, PIN_EXT_SCL,
                         PIN_I2S_BCLK, PIN_I2S_LRCK, PIN_I2S_DOUT, PIN_I2S_DIN,
                         I2S_SAMPLE_RATE);
    if (!ok) {
        Serial.println("[AUDIO] Voice Pyramid init failed");
        return false;
    }

    s_ep.codec().setVolume(g_cfg.volume);
    s_ep.codec().mute(false);

    // M5EchoPyramid::begin() pulses the amplifier reset through the STM32.
    // The AW87559 does not always answer on I2C immediately after that pulse,
    // so retry a few times instead of silently running without a speaker.
    bool paOk = s_ep.pa().begin();
    for (uint8_t attempt = 1; !paOk && attempt <= 5; attempt++) {
        Serial.printf("[AUDIO] PA not ready, retry %u/5\n", attempt);
        delay(200);
        paOk = s_ep.pa().begin();
    }

    if (paOk) {
        // 22.5 dB matches the M5Stack reference tune (they use 24 dB), while
        // the AGC3 limiter keeps the small speaker from clipping at high volume.
        s_ep.pa().setPAGain(AW87559_GAIN_22_5DB);
        s_ep.pa().setAGC3Power(AW87559_AGC3_1_5W);
        s_ep.pa().enableAGC3(true);
    } else {
        Serial.println("[AUDIO] PA (AW87559) not detected; check the pyramid 5V supply");
    }

    s_ep.ctrl().setBrightness(1, g_cfg.brightness);
    s_ep.ctrl().setBrightness(2, g_cfg.brightness);

    Serial.printf("[AUDIO] STM32 fw=0x%02X\n", s_ep.ctrl().getFirmwareVersion());

    if (!s_bleRing.begin(BLE_RING_SAMPLES)) {
        return false;
    }

    Serial.println("[AUDIO] ready");
    return true;
}

void audioSetVolume(uint8_t volume)
{
    if (volume > 100) volume = 100;
    s_ep.codec().setVolume(volume);
}

void audioSetBrightness(uint8_t brightness)
{
    if (brightness > 100) brightness = 100;
    s_ep.ctrl().setBrightness(1, brightness);
    s_ep.ctrl().setBrightness(2, brightness);
}

void audioReadMic(int16_t* mic, int16_t* ref, size_t frames)
{
    if (frames > 256) frames = 256;
    s_ep.read(mic, ref, (int)frames);
}

void audioFlushInput()
{
    int16_t mic[256];
    int16_t ref[256];
    for (int i = 0; i < 40; i++) {
        s_ep.read(mic, ref, 256);
    }
}

void audioPushBle(const int16_t* pcm, size_t samples)
{
    s_bleRing.write(pcm, samples);
}

void audioFlush()
{
    s_bleRing.reset();
    s_btPlaying = false;
}

bool audioPlayPcm48(const int16_t* pcm, size_t samples)
{
    if (!pcm || !samples) return false;
    if (s_aiActive) return false;

    s_aiBuf = pcm;
    s_aiLen = samples;
    s_aiPos = 0;
    __sync_synchronize();
    s_aiDone = false;
    s_aiActive = true;
    return true;
}

bool audioPlaybackDone()
{
    return s_aiDone;
}

bool audioPlaybackActive()
{
    return s_aiActive;
}

void audioStopPlayback()
{
    s_aiActive = false;
    s_aiDone = true;
    s_aiPos = 0;
    s_aiLen = 0;
}

static void audioTask(void*)
{
    static int16_t out[256];
    static int16_t zeros[256] = {0};

    for (;;) {
        bool have = false;
        size_t n = 0;

        if (s_aiActive) {
            size_t len = s_aiLen;
            size_t pos = s_aiPos;
            if (pos < len) {
                n = (len - pos) < 256 ? (len - pos) : 256;
                memcpy(out, (const void*)(s_aiBuf + pos), n * sizeof(int16_t));
                s_aiPos = pos + n;
                have = true;
            }
            if (s_aiPos >= len) {
                s_aiActive = false;
                s_aiDone = true;
            }
        } else if (g_bleConnected) {
            if (!s_btPlaying && s_bleRing.available() >= BLE_RING_PREBUFFER) {
                s_btPlaying = true;
                s_lastBleMs = millis();
            }
            if (s_btPlaying) {
                n = s_bleRing.read(out, 256);
                if (n) {
                    s_lastBleMs = millis();
                    have = true;
                    if (!g_aiBusy) g_state = SysState::BT_AUDIO;
                } else if (millis() - s_lastBleMs > 500) {
                    s_btPlaying = false;
                    if (!g_aiBusy) g_state = SysState::IDLE;
                }
            }
        }

        if (have) {
            if (n < 256) {
                memset(out + n, 0, (256 - n) * sizeof(int16_t));
            }
            s_ep.write(out, 256);
            g_audioLevel = pcmLevel(out, 256);
        } else {
            s_ep.write(zeros, 256);
            g_audioLevel = 0;
        }
    }
}

void audioStartTask()
{
    if (s_audioTask) return;
    xTaskCreatePinnedToCore(audioTask, "audio", 4096, nullptr, 6, &s_audioTask, 1);
}
