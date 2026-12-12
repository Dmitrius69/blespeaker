#pragma once
#include <stdint.h>
#include <stddef.h>

// Commands sent by the PC/phone to the BLE control characteristic.
// Byte 0 = command, remaining bytes = payload.
enum BleCtrl : uint8_t {
    CTRL_VOLUME     = 0x01,  // 1 byte 0..100
    CTRL_BRIGHTNESS = 0x02,  // 1 byte 0..100
    CTRL_AI_START   = 0x03,
    CTRL_AUDIO_STOP = 0x04,
    CTRL_STATUS     = 0x20,

    CTRL_SET_SSID   = 0x10,
    CTRL_SET_PASS   = 0x11,
    CTRL_WIFI_SAVE  = 0x12,
    CTRL_SET_KEY    = 0x13,
    CTRL_WIFI_CLEAR = 0x14,
};

struct ControlMessage {
    uint8_t cmd;
    uint16_t len;
    uint8_t data[256];
};

bool bleInit();
bool bleIsConnected();
bool blePopControl(ControlMessage& msg);
void bleSendStatus();
// Handles deferred advertising restart and connection-parameter updates.
// Call from the Arduino loop, never from a BLE callback.
void bleTick();
