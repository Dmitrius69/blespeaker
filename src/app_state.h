#pragma once
#include <stdint.h>

enum class SysState : uint8_t {
    BOOT = 0,
    WIFI_CONNECTING = 1,
    IDLE = 2,
    BT_AUDIO = 3,
    LISTENING = 4,
    THINKING = 5,
    SPEAKING = 6,
    ERROR = 7,
};

extern volatile SysState g_state;
extern volatile bool g_bleConnected;
extern volatile bool g_wifiConnected;
extern volatile bool g_aiBusy;
extern volatile bool g_aiCancel;

// 0..255, used by the LED effects
extern volatile uint8_t g_audioLevel;
extern volatile uint8_t g_micLevel;
extern volatile uint8_t g_micSpectrum[8];

const char* stateName(SysState s);
