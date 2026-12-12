#pragma once
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"

// Single-producer / single-consumer PCM ring buffer in PSRAM.
// Writing when full drops the oldest samples (low latency is more important
// than completeness for a live speaker stream).
class PcmRing {
public:
    bool begin(size_t capacitySamples);
    void reset();

    size_t available();
    size_t space();

    size_t write(const int16_t* src, size_t samples);
    size_t read(int16_t* dst, size_t samples);

private:
    int16_t* _buf = nullptr;
    size_t _cap = 0;
    volatile size_t _head = 0;
    volatile size_t _tail = 0;
    portMUX_TYPE _mux = portMUX_INITIALIZER_UNLOCKED;
};
