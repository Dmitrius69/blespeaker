#pragma once
#include <stdint.h>

// ============================================================
//  AtomS3R + Voice Pyramid firmware configuration
// ============================================================

#define FW_NAME    "AtomS3R Voice Pyramid"
#define FW_VERSION "1.0.2"

// Voice Pyramid external I2C bus (STM32, ES8311, ES7210, AW87559, Si5351)
#define PIN_EXT_SDA  38
#define PIN_EXT_SCL  39

// Voice Pyramid I2S bus. The M5Echo-Pyramid library swaps DOUT/DIN internally
// to match the board wiring, so pass these values in this exact order.
// Physically: ESP -> codec (speaker) = GPIO7, codec -> ESP (mic) = GPIO5.
#define PIN_I2S_BCLK 6    // I2S_SCLK
#define PIN_I2S_LRCK 8    // I2S_LRCK
#define PIN_I2S_DOUT 5    // library "dout" argument (actually codec -> ESP)
#define PIN_I2S_DIN  7    // library "din" argument (actually ESP -> codec)

// AtomS3R user button
#define PIN_BUTTON 41

// I2S always runs at 48 kHz. Microphone data is decimated to 16 kHz for STT.
#define I2S_SAMPLE_RATE  48000
#define MIC_SAMPLE_RATE  16000

// ============================================================
//  BLE audio (custom GATT transport)
// ============================================================
#define BLE_DEVICE_NAME "AtomS3R-Pyramid"

#define BLE_SERVICE_UUID "7a3d0001-6b1e-4c2a-9f10-53e6a1b20001"
#define BLE_AUDIO_UUID   "7a3d0002-6b1e-4c2a-9f10-53e6a1b20002"
#define BLE_CTRL_UUID    "7a3d0003-6b1e-4c2a-9f10-53e6a1b20003"
#define BLE_STATUS_UUID  "7a3d0004-6b1e-4c2a-9f10-53e6a1b20004"

// One BLE packet = 6-byte header + 236 bytes of nibbles = 472 samples.
// At 48 kHz this is 9.83 ms of audio. Total ATT payload = 242 bytes,
// which fits the common 247-byte BLE MTU (244-byte payload).
#define BLE_AUDIO_SAMPLES 472
#define BLE_AUDIO_HEADER  6
#define BLE_AUDIO_BYTES   (BLE_AUDIO_HEADER + BLE_AUDIO_SAMPLES / 2)

// BLE ring buffer: 8192 samples = 0.17 s at 48 kHz.
// This is the jitter buffer; 4096 samples is the prebuffer threshold
// (audio starts only after the ring has this much data).
#define BLE_RING_SAMPLES 8192
#define BLE_RING_PREBUFFER 4096

// Connection parameters requested from the central after a link is up.
// Units are 1.25 ms for the interval range and 10 ms for the supervision
// timeout. 12..24 = 15..30 ms keeps every BLE stack happy; shorter values
// (6..12) are rejected by some centrals and cause reconnect loops.
#define BLE_CONN_MIN_ITV 12
#define BLE_CONN_MAX_ITV 24
#define BLE_CONN_LATENCY 0
#define BLE_CONN_TIMEOUT 400   // 4 s

// ============================================================
//  Defaults. Everything can be changed over BLE and is stored in NVS.
//  You may hard-code Wi-Fi / API key here instead of provisioning.
// ============================================================
#define DEFAULT_WIFI_SSID ""
#define DEFAULT_WIFI_PASS ""
#define DEFAULT_OPENAI_KEY ""

#define OPENAI_BASE_URL  "https://api.openai.com/v1"
#define OPENAI_STT_MODEL "whisper-1"
#define OPENAI_CHAT_MODEL "gpt-4o-mini"
#define OPENAI_TTS_MODEL "tts-1"
#define OPENAI_TTS_VOICE "alloy"
#define OPENAI_STT_LANG  "ru"

#define DEFAULT_STT_URL   OPENAI_BASE_URL
#define DEFAULT_CHAT_URL  OPENAI_BASE_URL
#define DEFAULT_TTS_URL   OPENAI_BASE_URL
#define DEFAULT_STT_MODEL OPENAI_STT_MODEL
#define DEFAULT_CHAT_MODEL OPENAI_CHAT_MODEL
#define DEFAULT_TTS_MODEL OPENAI_TTS_MODEL
#define DEFAULT_TTS_VOICE OPENAI_TTS_VOICE

#define DEFAULT_VOLUME     45
#define DEFAULT_BRIGHTNESS 70

#define VOLUME_STEP     5
#define BRIGHTNESS_STEP 10

// ============================================================
//  Touch sliders
// ============================================================
// TP1/TP2 = left side, TP3/TP4 = right side
// Left  swipes adjust volume, right swipes adjust LED brightness.
// Set to 1 if the physical direction feels inverted on your unit.
#define SWIPE_INVERT_LEFT  0
#define SWIPE_INVERT_RIGHT 0

#define SWIPE_WINDOW_MS 600
#define TAP_MAX_MS      500
#define TOUCH_POLL_MS   15

// ============================================================
//  AI recording
// ============================================================
#define MIC_MAX_SECONDS   12
#define MIC_MAX_SAMPLES   (MIC_SAMPLE_RATE * MIC_MAX_SECONDS)
#define MIC_WAIT_MS       4000    // wait for speech after tap
#define MIC_SILENCE_MS    1000    // stop after this much silence
#define MIC_PREROLL_MS    400     // keep audio before detected speech
