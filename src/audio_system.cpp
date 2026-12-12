#include "audio_system.h"
#include "app_config.h"
#include "app_state.h"
#include "config.h"
#include "pcm_ring.h"

#include <Arduino.h>
#include <M5Unified.h>
#include <Wire.h>
#include <math.h>
#include <string.h>

#include "M5EchoPyramid.h"

static M5EchoPyramid s_ep;
static PcmRing s_bleRing;

// Voice Pyramid device addresses (all on the external I2C bus).
static constexpr uint8_t ADDR_ES7210   = 0x40;  // microphone ADC
static constexpr uint8_t ADDR_AW87559  = 0x5B;  // speaker amplifier

static bool i2cProbe(uint8_t addr)
{
    Wire1.beginTransmission(addr);
    return Wire1.endTransmission() == 0;
}

static volatile const int16_t* s_aiBuf = nullptr;
static volatile size_t s_aiLen = 0;
static volatile size_t s_aiPos = 0;
static volatile bool s_aiActive = false;
static volatile bool s_aiDone = true;
static portMUX_TYPE s_aiMux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint8_t s_touchToneRequest = 0;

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
        int64_t v = pcm[i];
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

    // M5Unified uses I2C_NUM_1 for AtomS3R's internal bus. Release it so
    // Wire1 can claim that controller on the Voice Pyramid's GPIO38/39.
    if (!M5.In_I2C.release()) {
        Serial.println("[AUDIO] M5 internal I2C was not active");
    }
    if (!Wire1.begin(PIN_EXT_SDA, PIN_EXT_SCL, 400000)) {
        Serial.println("[AUDIO] failed to initialize I2C on GPIO38/39");
        return false;
    }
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

    // The bus is long, and the ES7210 microphone ADC is marginal at 400 kHz:
    // it NACKs and then the whole AI recording path is silent. Drop the bus to
    // 100 kHz and reconfigure the ADC so the writes really land. LED frames
    // still fit comfortably (56 bytes x 2 channels per frame).
    Wire1.setClock(100000);
    delay(5);

    if (i2cProbe(ADDR_ES7210)) {
        if (!s_ep.adc().begin(I2S_SAMPLE_RATE * 256, I2S_SAMPLE_RATE,
                              ES7210_INPUT_MIC1 | ES7210_INPUT_MIC3)) {
            Serial.println("[AUDIO] ADC (ES7210) init failed; AI recording may be silent");
        }
    } else {
        Serial.println("[AUDIO] ADC (ES7210) not detected; AI recording will be silent");
    }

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
        if (!i2cProbe(ADDR_AW87559)) {
            Serial.println("[AUDIO] amplifier does not ACK on I2C at 0x5B");
        }
    }

    // The STM32 measures the pyramid's own 5 V input. A real supply reads
    // around 5000; ~1 V is just leakage from the AtomS3R connector.
    uint16_t usb5v = 0;
    if (s_ep.ctrl().getUSB5V(usb5v)) {
        Serial.printf("[AUDIO] pyramid 5V rail = %u mV\n", (unsigned)usb5v);
        if (usb5v < 4000) {
            Serial.println("[AUDIO] pyramid 5V input is unpowered: connect its own USB-C");
        }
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

void audioTriggerTouchSound(uint8_t pad)
{
    if (pad < 1 || pad > 4) return;
    s_touchToneRequest = pad;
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
    portENTER_CRITICAL(&s_aiMux);
    if (s_aiActive) {
        portEXIT_CRITICAL(&s_aiMux);
        return false;
    }

    s_aiBuf = pcm;
    s_aiLen = samples;
    s_aiPos = 0;
    s_aiDone = false;
    s_aiActive = true;
    portEXIT_CRITICAL(&s_aiMux);
    return true;
}

bool audioPlaybackDone()
{
    portENTER_CRITICAL(&s_aiMux);
    bool done = s_aiDone;
    portEXIT_CRITICAL(&s_aiMux);
    return done;
}

bool audioPlaybackActive()
{
    portENTER_CRITICAL(&s_aiMux);
    bool active = s_aiActive;
    portEXIT_CRITICAL(&s_aiMux);
    return active;
}

void audioStopPlayback()
{
    portENTER_CRITICAL(&s_aiMux);
    s_aiActive = false;
    s_aiDone = true;
    s_aiPos = 0;
    s_aiLen = 0;
    s_aiBuf = nullptr;
    portEXIT_CRITICAL(&s_aiMux);
}

static void audioTask(void*)
{
    static int16_t out[256];
    static int16_t zeros[256] = {0};
    static uint32_t toneSample = 0;
    static uint8_t tonePad = 0;

    for (;;) {
        bool have = false;
        size_t n = 0;
        bool aiHandled = false;

        portENTER_CRITICAL(&s_aiMux);
        if (s_aiActive) {
            aiHandled = true;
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
        }
        portEXIT_CRITICAL(&s_aiMux);

        if (s_touchToneRequest) {
            uint8_t requestedPad = s_touchToneRequest;
            s_touchToneRequest = 0;
            if (!aiHandled) {
                tonePad = requestedPad;
                toneSample = 0;
            }
        }
        if (aiHandled) {
            tonePad = 0;
        }

        if (!aiHandled && g_bleConnected) {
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

        if (!aiHandled && tonePad) {
            const uint32_t noteSamples = I2S_SAMPLE_RATE / 50;
            const uint32_t totalSamples = noteSamples * 3;
            if (toneSample < totalSamples) {
                static const uint16_t baseNotes[4] = {760, 920, 680, 1040};
                uint32_t note = toneSample / noteSamples;
                uint32_t withinNote = toneSample % noteSamples;
                uint16_t startHz = baseNotes[(tonePad - 1 + note) % 4];
                uint16_t endHz = baseNotes[(tonePad + note) % 4];
                for (size_t i = 0; i < 256; i++) {
                    if (toneSample >= totalSamples) break;
                    note = toneSample / noteSamples;
                    withinNote = toneSample % noteSamples;
                    startHz = baseNotes[(tonePad - 1 + note) % 4];
                    endHz = baseNotes[(tonePad + note) % 4];
                    float progress = (float)withinNote / noteSamples;
                    float envelope = sinf(3.14159265f * progress);
                    float frequency = startHz + (endHz - startHz) * progress;
                    out[i] = (int16_t)(sinf(6.2831853f * frequency *
                                           (float)withinNote / I2S_SAMPLE_RATE) *
                                       envelope * 2800.0f);
                    toneSample++;
                }
                n = 256;
                have = true;
            } else {
                tonePad = 0;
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
