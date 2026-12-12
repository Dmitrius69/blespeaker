#include "ble_audio.h"
#include "adpcm.h"
#include "app_config.h"
#include "app_state.h"
#include "audio_system.h"
#include "config.h"

#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <WiFi.h>
#include <string.h>

static BLEServer* s_server = nullptr;
static BLECharacteristic* s_status = nullptr;
static QueueHandle_t s_ctrlQueue = nullptr;

static int16_t s_decodeBuf[BLE_AUDIO_SAMPLES];

// BLE callbacks run in the Bluetooth task. They must stay short, so they only
// record what happened; all printing and re-advertising is done from bleTick().
static volatile bool     s_advPending   = false;
static volatile uint32_t s_advAtMs      = 0;
static volatile bool     s_paramsPending = false;
static volatile uint32_t s_connAtMs     = 0;
static volatile bool     s_connPending  = false;
static volatile bool     s_discPending  = false;
static volatile bool     s_mtuPending   = false;
static volatile uint16_t s_mtu          = 23;
static volatile uint8_t  s_discReason   = 0;
static volatile uint32_t s_lastConnMs   = 0;
static volatile uint32_t s_connCount    = 0;
static volatile uint32_t s_discCount    = 0;
static uint8_t  s_peerBda[6] = {0};
static uint32_t s_stormStartMs = 0;
static uint32_t s_stormCount   = 0;
static uint32_t s_advDelayMs   = 300;

class ServerCallbacks : public BLEServerCallbacks {
    void onConnect(BLEServer* server, esp_ble_gatts_cb_param_t* param) override
    {
        (void)server;
        g_bleConnected = true;
        audioFlush();
        if (param) {
            memcpy(s_peerBda, param->connect.remote_bda, sizeof(s_peerBda));
        }
        s_connAtMs    = millis();
        s_paramsPending = true;
        s_connCount++;
        s_connPending = true;
    }

    void onDisconnect(BLEServer* server, esp_ble_gatts_cb_param_t* param) override
    {
        (void)server;
        g_bleConnected = false;
        audioFlush();
        s_discReason = param ? param->disconnect.reason : 0xFF;
        s_lastConnMs = millis() - s_connAtMs;
        s_discCount++;
        s_discPending = true;

        // Do not restart advertising from inside the callback: the controller
        // may still be tearing the link down. bleTick() does it a bit later.
        s_advPending = true;
        s_advAtMs    = millis() + s_advDelayMs;
    }

    void onMtuChanged(BLEServer* server, esp_ble_gatts_cb_param_t* param) override
    {
        (void)server;
        if (param) {
            s_mtu = param->mtu.mtu;
            s_mtuPending = true;
        }
    }
};

class AudioCallbacks : public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic* ch) override
    {
        if (g_aiBusy) return;

        uint8_t* data = ch->getData();
        size_t len = ch->getLength();
        if (!data || len <= BLE_AUDIO_HEADER) return;

        // Header: u16 seq, i16 predictor, u8 step index, u8 reserved
        AdpcmState st;
        st.predictor = (int16_t)((uint16_t)data[2] | ((uint16_t)data[3] << 8));
        st.index = data[4];

        size_t bytes = len - BLE_AUDIO_HEADER;
        if (bytes > BLE_AUDIO_SAMPLES / 2) bytes = BLE_AUDIO_SAMPLES / 2;

        size_t n = adpcmDecode(data + BLE_AUDIO_HEADER, bytes, s_decodeBuf,
                               BLE_AUDIO_SAMPLES, st);
        if (n) audioPushBle(s_decodeBuf, n);
    }
};

class ControlCallbacks : public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic* ch) override
    {
        uint8_t* data = ch->getData();
        size_t len = ch->getLength();
        if (!data || len < 1 || !s_ctrlQueue) return;

        ControlMessage msg = {};
        msg.cmd = data[0];
        msg.len = (uint16_t)(len - 1);
        if (msg.len > sizeof(msg.data)) msg.len = sizeof(msg.data);
        memcpy(msg.data, data + 1, msg.len);
        xQueueSend(s_ctrlQueue, &msg, 0);
    }
};

bool bleInit()
{
    s_ctrlQueue = xQueueCreate(4, sizeof(ControlMessage));
    if (!s_ctrlQueue) {
        Serial.println("[BLE] queue allocation failed");
        return false;
    }

    BLEDevice::init(BLE_DEVICE_NAME);
    BLEDevice::setMTU(247);

    s_server = BLEDevice::createServer();
    s_server->setCallbacks(new ServerCallbacks());

    BLEService* svc = s_server->createService(BLEUUID(BLE_SERVICE_UUID));

    BLECharacteristic* audio = svc->createCharacteristic(
        BLEUUID(BLE_AUDIO_UUID),
        BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
    audio->setCallbacks(new AudioCallbacks());

    BLECharacteristic* ctrl = svc->createCharacteristic(
        BLEUUID(BLE_CTRL_UUID),
        BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR |
        BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
    ctrl->setCallbacks(new ControlCallbacks());
    ctrl->addDescriptor(new BLE2902());

    s_status = svc->createCharacteristic(
        BLEUUID(BLE_STATUS_UUID),
        BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
    s_status->addDescriptor(new BLE2902());

    svc->start();

    BLEAdvertising* adv = BLEDevice::getAdvertising();
    adv->addServiceUUID(BLEUUID(BLE_SERVICE_UUID));
    adv->setScanResponse(true);
    adv->setMinPreferred(0x06);
    adv->setMaxPreferred(0x12);
    BLEDevice::startAdvertising();

    Serial.printf("[BLE] advertising as '%s'\n", BLE_DEVICE_NAME);
    return true;
}

bool bleIsConnected()
{
    return g_bleConnected;
}

bool blePopControl(ControlMessage& msg)
{
    if (!s_ctrlQueue) return false;
    return xQueueReceive(s_ctrlQueue, &msg, 0) == pdTRUE;
}

void bleSendStatus()
{
    if (!s_status) return;

    uint8_t st[8];
    st[0] = (uint8_t)g_state;
    st[1] = g_cfg.volume;
    st[2] = g_cfg.brightness;
    st[3] = g_wifiConnected ? 1 : 0;
    st[4] = g_bleConnected ? 1 : 0;
    st[5] = g_aiBusy ? 1 : 0;
    int8_t rssi = g_wifiConnected ? (int8_t)WiFi.RSSI() : 0;
    st[6] = (uint8_t)rssi;
    st[7] = 0;

    s_status->setValue(st, sizeof(st));
    if (g_bleConnected) s_status->notify();
}

static const char* hciReason(uint8_t r)
{
    switch (r) {
        case 0x05: return "auth failure";
        case 0x08: return "connection timeout";
        case 0x13: return "remote user terminated";
        case 0x16: return "local host terminated";
        case 0x1a: return "unsupported remote feature";
        case 0x22: return "LMP response timeout";
        case 0x28: return "instant passed";
        case 0x3b: return "unacceptable conn params";
        case 0x3d: return "MIC failure";
        case 0x3e: return "failed to establish";
        default:   return "other";
    }
}

void bleTick()
{
    uint32_t now = millis();

    if (s_connPending) {
        s_connPending = false;
        Serial.printf("[BLE] connected: peer %02X:%02X:%02X:%02X:%02X:%02X\n",
                      s_peerBda[0], s_peerBda[1], s_peerBda[2],
                      s_peerBda[3], s_peerBda[4], s_peerBda[5]);
    }

    if (s_mtuPending) {
        s_mtuPending = false;
        Serial.printf("[BLE] MTU=%u (payload %u)\n", (unsigned)s_mtu,
                      s_mtu > 3 ? (unsigned)(s_mtu - 3) : 0);
    }

    if (s_discPending) {
        s_discPending = false;
        Serial.printf("[BLE] disconnected: reason=0x%02X (%s) after %lu ms\n",
                      s_discReason, hciReason(s_discReason),
                      (unsigned long)s_lastConnMs);

        // A central that retries instantly can produce a reconnect storm that
        // hides the real problem in the log. Pause advertising for a moment.
        if (now - s_stormStartMs > 3000) {
            s_stormStartMs = now;
            s_stormCount   = 0;
        }
        if (++s_stormCount >= 6 && s_advDelayMs < 3000) {
            s_advDelayMs = 3000;
            s_advAtMs    = now + s_advDelayMs;
            Serial.println("[BLE] reconnect storm: pausing advertising for 3 s");
        }
    }

    if (g_bleConnected && s_advDelayMs != 300 && now - s_connAtMs > 5000) {
        s_advDelayMs = 300;
    }

    if (s_advPending && (int32_t)(now - s_advAtMs) >= 0) {
        s_advPending = false;
        BLEDevice::startAdvertising();
    }

    if (s_paramsPending && g_bleConnected && now - s_connAtMs > 200) {
        s_paramsPending = false;
        s_server->updateConnParams(s_peerBda, BLE_CONN_MIN_ITV, BLE_CONN_MAX_ITV,
                                   BLE_CONN_LATENCY, BLE_CONN_TIMEOUT);
        Serial.printf("[BLE] requesting conn interval %.1f..%.1f ms\n",
                      BLE_CONN_MIN_ITV * 1.25f, BLE_CONN_MAX_ITV * 1.25f);
    }
}
