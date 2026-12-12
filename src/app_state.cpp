#include "app_state.h"

volatile SysState g_state = SysState::BOOT;
volatile bool g_bleConnected = false;
volatile bool g_wifiConnected = false;
volatile bool g_aiBusy = false;
volatile bool g_aiCancel = false;

volatile uint8_t g_audioLevel = 0;
volatile uint8_t g_micLevel = 0;
volatile uint8_t g_micSpectrum[8] = {};

const char* stateName(SysState s)
{
    switch (s) {
        case SysState::BOOT: return "BOOT";
        case SysState::WIFI_CONNECTING: return "WIFI";
        case SysState::IDLE: return "IDLE";
        case SysState::BT_AUDIO: return "BT_AUDIO";
        case SysState::LISTENING: return "LISTENING";
        case SysState::THINKING: return "THINKING";
        case SysState::SPEAKING: return "SPEAKING";
        case SysState::ERROR: return "ERROR";
        default: return "?";
    }
}
