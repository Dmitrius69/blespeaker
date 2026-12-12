#include "pcm_ring.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <string.h>

bool PcmRing::begin(size_t capacitySamples)
{
    _cap = capacitySamples;
    _buf = (int16_t*)heap_caps_malloc(_cap * sizeof(int16_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_buf) _buf = (int16_t*)malloc(_cap * sizeof(int16_t));
    if (!_buf) {
        Serial.println("[RING] allocation failed");
        _cap = 0;
        return false;
    }
    reset();
    Serial.printf("[RING] %u samples (%u bytes)\n",
                  (unsigned)_cap, (unsigned)(_cap * 2));
    return true;
}

void PcmRing::reset()
{
    portENTER_CRITICAL(&_mux);
    _head = _tail = 0;
    portEXIT_CRITICAL(&_mux);
}

size_t PcmRing::available()
{
    portENTER_CRITICAL(&_mux);
    size_t n = (_head + _cap - _tail) % _cap;
    portEXIT_CRITICAL(&_mux);
    return n;
}

size_t PcmRing::space()
{
    portENTER_CRITICAL(&_mux);
    size_t n = (_cap - 1) - ((_head + _cap - _tail) % _cap);
    portEXIT_CRITICAL(&_mux);
    return n;
}

size_t PcmRing::write(const int16_t* src, size_t samples)
{
    if (!_buf || !_cap || samples == 0) return 0;

    if (samples > _cap - 1) {
        src += (samples - (_cap - 1));
        samples = _cap - 1;
    }

    portENTER_CRITICAL(&_mux);

    size_t used = (_head + _cap - _tail) % _cap;
    size_t freeN = (_cap - 1) - used;
    while (freeN < samples) {
        _tail = (_tail + 1) % _cap;
        freeN++;
    }

    size_t first = samples;
    if (_head + first > _cap) first = _cap - _head;
    memcpy(&_buf[_head], src, first * sizeof(int16_t));
    if (samples > first) {
        memcpy(_buf, src + first, (samples - first) * sizeof(int16_t));
    }
    _head = (_head + samples) % _cap;

    portEXIT_CRITICAL(&_mux);
    return samples;
}

size_t PcmRing::read(int16_t* dst, size_t samples)
{
    if (!_buf || !_cap || samples == 0) return 0;

    portENTER_CRITICAL(&_mux);
    size_t avail = (_head + _cap - _tail) % _cap;
    size_t n = samples < avail ? samples : avail;

    size_t first = n;
    if (_tail + first > _cap) first = _cap - _tail;
    memcpy(dst, &_buf[_tail], first * sizeof(int16_t));
    if (n > first) {
        memcpy(dst + first, _buf, (n - first) * sizeof(int16_t));
    }
    _tail = (_tail + n) % _cap;
    portEXIT_CRITICAL(&_mux);

    return n;
}
