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

class ServerCallbacks : public BLEServerCallbacks {
    void onConnect(BLEServer* server, esp_ble_gatts_cb_param_t* param) override
    {
        (void)server;
        g_bleConnected = true;
        audioFlush();
        Serial.println("[BLE] connected");
        if (param) {
            server->updateConnParams(param->connect.remote_bda, 6, 12, 0, 400);
        }
    }

    void onDisconnect(BLEServer* server) override
    {
        (void)server;
        g_bleConnected = false;
        audioFlush();
        Serial.println("[BLE] disconnected");
        BLEDevice::startAdvertising();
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
