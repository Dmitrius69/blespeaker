#pragma once
#include <stddef.h>
#include <stdint.h>

struct AdpcmState {
    int16_t predictor;
    uint8_t index;
};

// Decode IMA ADPCM nibbles. `bytes` is the number of packed bytes.
// Returns the number of decoded samples. State is carried between packets.
size_t adpcmDecode(const uint8_t* in, size_t bytes, int16_t* out,
                   size_t maxSamples, AdpcmState& state);

// Encoder is only used by the desktop companion; firmware only decodes.
