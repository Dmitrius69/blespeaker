#pragma once
#include <stddef.h>
#include <stdint.h>

class M5EchoPyramid;

bool audioInit();
void audioStartTask();
M5EchoPyramid& audioDevice();

void audioSetVolume(uint8_t volume);
void audioSetBrightness(uint8_t brightness);

// Microphone helpers. frames must be <= 256 (library limit).
void audioReadMic(int16_t* mic, int16_t* ref, size_t frames);
void audioFlushInput();
void audioTriggerTouchSound(uint8_t pad);

// BLE -> speaker
void audioPushBle(const int16_t* pcm, size_t samples);
void audioFlush();

// AI/TTS playback. The caller keeps the buffer alive until playback is done.
bool audioPlayPcm48(const int16_t* pcm, size_t samples);
bool audioPlaybackDone();
bool audioPlaybackActive();
void audioStopPlayback();
