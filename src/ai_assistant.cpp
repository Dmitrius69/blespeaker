#include "ai_assistant.h"
#include "app_config.h"
#include "app_state.h"
#include "audio_system.h"
#include "config.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>
#include <vector>

// ============================================================
//  PSRAM-backed growable buffer
// ============================================================
class PsramBuffer : public Stream {
public:
    ~PsramBuffer() override
    {
        if (_buf) heap_caps_free(_buf);
    }

    bool reserve(size_t cap)
    {
        if (cap <= _cap) return true;
        uint8_t* p = (uint8_t*)heap_caps_realloc(_buf, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p) return false;
        _buf = p;
        _cap = cap;
        return true;
    }

    size_t write(uint8_t b) override
    {
        return write(&b, 1);
    }

    size_t write(const uint8_t* data, size_t size) override
    {
        if (!size) return 0;
        if (_len + size > _cap) {
            size_t need = _len + size;
            size_t cap = _cap ? _cap : 16384;
            while (cap < need) cap += cap / 2;
            if (!reserve(cap)) return 0;
        }
        memcpy(_buf + _len, data, size);
        _len += size;
        return size;
    }

    int available() override { return 0; }
    int read() override { return -1; }
    int peek() override { return -1; }
    void flush() override {}

    uint8_t* data() { return _buf; }
    size_t size() const { return _len; }

private:
    uint8_t* _buf = nullptr;
    size_t _len = 0;
    size_t _cap = 0;
};

// ============================================================
//  Conversation history
// ============================================================
struct ChatMsg {
    String role;
    String content;
};

static std::vector<ChatMsg> s_history;
static EventGroupHandle_t s_events = nullptr;
static const EventBits_t AI_BIT = BIT0;

static const char* kSystemPrompt =
    "Ты — голосовой помощник в устройстве M5Stack AtomS3R с пирамидой. "
    "Отвечай по-русски, дружелюбно и кратко: 1–3 предложения, без списков, "
    "без markdown и без эмодзи, потому что ответ будет озвучен. "
    "Если чего-то не знаешь — честно скажи об этом.";

static void setError(const char* msg)
{
    Serial.printf("[AI] ERROR: %s\n", msg);
    g_state = SysState::ERROR;
    vTaskDelay(pdMS_TO_TICKS(1500));
    g_state = SysState::IDLE;
}

// ============================================================
//  WAV helpers
// ============================================================
static inline void put16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static inline void put32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static inline uint32_t get32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void writeWavHeader(uint8_t* b, size_t dataBytes, uint32_t rate)
{
    memcpy(b, "RIFF", 4);
    put32(b + 4, (uint32_t)(36 + dataBytes));
    memcpy(b + 8, "WAVEfmt ", 8);
    put32(b + 16, 16);
    put16(b + 20, 1);          // PCM
    put16(b + 22, 1);          // mono
    put32(b + 24, rate);
    put32(b + 28, rate * 2);   // byte rate
    put16(b + 32, 2);          // block align
    put16(b + 34, 16);         // bits
    memcpy(b + 36, "data", 4);
    put32(b + 40, (uint32_t)dataBytes);
}

struct WavInfo {
    const int16_t* samples = nullptr;
    size_t frames = 0;
    uint32_t rate = 0;
    uint8_t channels = 0;
};

static bool parseWav(const uint8_t* d, size_t n, WavInfo& info)
{
    if (!d || n < 44) return false;
    if (memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return false;

    size_t pos = 12;
    uint32_t dataSize = 0;
    const uint8_t* dataPtr = nullptr;

    while (pos + 8 <= n) {
        const uint8_t* id = d + pos;
        uint32_t sz = get32(d + pos + 4);
        pos += 8;

        if (!memcmp(id, "fmt ", 4)) {
            if (pos + 16 > n) return false;
            uint16_t fmt = (uint16_t)(d[pos] | (d[pos + 1] << 8));
            uint16_t ch = (uint16_t)(d[pos + 2] | (d[pos + 3] << 8));
            uint32_t rate = get32(d + pos + 4);
            uint16_t bits = (uint16_t)(d[pos + 14] | (d[pos + 15] << 8));
            if (fmt != 1 || ch < 1 || bits != 16 || rate < 8000 || rate > 96000) {
                return false;
            }
            info.channels = (uint8_t)ch;
            info.rate = rate;
        } else if (!memcmp(id, "data", 4)) {
            dataPtr = d + pos;
            dataSize = sz;
            if (dataSize > n - pos) dataSize = (uint32_t)(n - pos);
            break;
        }

        if (sz > n - pos) break;
        pos += sz + (sz & 1);
    }

    if (!dataPtr || !info.rate || !info.channels) return false;
    info.samples = (const int16_t*)dataPtr;
    info.frames = dataSize / ((size_t)info.channels * 2);
    return info.frames > 0;
}

static int16_t* resampleTo48k(const int16_t* src, size_t frames, uint32_t rate,
                              uint8_t channels, size_t& outFrames)
{
    if (!src || !frames || !rate || !channels) return nullptr;

    outFrames = (size_t)((uint64_t)frames * I2S_SAMPLE_RATE / rate);
    if (!outFrames) return nullptr;

    int16_t* out = (int16_t*)heap_caps_malloc(outFrames * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) return nullptr;

    double step = (double)rate / (double)I2S_SAMPLE_RATE;

    for (size_t i = 0; i < outFrames; i++) {
        double p = i * step;
        size_t i0 = (size_t)p;
        if (i0 >= frames) i0 = frames - 1;
        size_t i1 = (i0 + 1 < frames) ? i0 + 1 : i0;
        double frac = p - (double)i0;

        int32_t a, b;
        if (channels == 1) {
            a = src[i0];
            b = src[i1];
        } else {
            a = ((int32_t)src[i0 * channels] + src[i0 * channels + 1]) / 2;
            b = ((int32_t)src[i1 * channels] + src[i1 * channels + 1]) / 2;
        }
        int32_t v = (int32_t)(a + (b - a) * frac);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[i] = (int16_t)v;
    }
    return out;
}

static void updateMicSpectrum(const int16_t* samples, size_t count)
{
    static const uint16_t frequencies[] = {125, 250, 500, 1000, 2000, 3000, 4000, 6000};
    static float window[320];
    static float windowSum = 0.0f;
    static bool windowReady = false;
    if (!samples || count != sizeof(window) / sizeof(window[0])) return;

    if (!windowReady) {
        for (size_t i = 0; i < count; i++) {
            window[i] = 0.5f - 0.5f * cosf(2.0f * 3.14159265f * i / (count - 1));
            windowSum += window[i];
        }
        windowReady = true;
    }

    for (size_t band = 0; band < sizeof(frequencies) / sizeof(frequencies[0]); band++) {
        int bin = (int)(0.5f + (float)frequencies[band] * count / MIC_SAMPLE_RATE);
        float omega = 2.0f * 3.14159265f * bin / count;
        float coeff = 2.0f * cosf(omega);
        float q1 = 0.0f;
        float q2 = 0.0f;

        for (size_t i = 0; i < count; i++) {
            float q0 = (float)samples[i] * window[i] + coeff * q1 - q2;
            q2 = q1;
            q1 = q0;
        }

        float power = q1 * q1 + q2 * q2 - coeff * q1 * q2;
        float amplitude = power > 0.0f ? sqrtf(power) * 2.0f / windowSum : 0.0f;
        int level = (int)(255.0f * log10f(1.0f + amplitude / 80.0f) / log10f(21.0f));
        if (level > 255) level = 255;
        g_micSpectrum[band] = (uint8_t)level;
    }
}

static String apiEndpoint(const char* baseUrl, const char* path)
{
    String url(baseUrl);
    while (url.endsWith("/")) url.remove(url.length() - 1);
    url += path;
    return url;
}

static WiFiClient* selectHttpClient(const String& url, WiFiClient& plainClient,
                                   WiFiClientSecure& secureClient, uint32_t timeoutMs)
{
    if (url.startsWith("https://")) {
        secureClient.setInsecure();
        secureClient.setTimeout(timeoutMs / 1000);
        return &secureClient;
    }
    return &plainClient;
}

static void addApiKey(HTTPClient& http)
{
    if (g_cfg.apiKey[0]) {
        http.addHeader("Authorization", String("Bearer ") + g_cfg.apiKey);
    }
}

// ============================================================
//  HTTP
// ============================================================
static bool httpPostRaw(const String& url, const String& contentType,
                        const uint8_t* body, size_t len, String& response,
                        uint32_t timeoutMs)
{
    WiFiClient plainClient;
    WiFiClientSecure secureClient;
    WiFiClient* client = selectHttpClient(url, plainClient, secureClient, timeoutMs);

    HTTPClient http;
    http.setConnectTimeout(15000);
    http.setTimeout(timeoutMs);
    http.setReuse(false);

    if (!http.begin(*client, url)) {
        Serial.println("[HTTP] begin failed");
        return false;
    }

    addApiKey(http);
    http.addHeader("Content-Type", contentType);

    int code = http.POST((uint8_t*)body, len);
    if (code <= 0) {
        Serial.printf("[HTTP] POST failed: %d\n", code);
        http.end();
        return false;
    }

    response = http.getString();
    http.end();

    if (code != 200) {
        Serial.printf("[HTTP] %d: %.250s\n", code, response.c_str());
        return false;
    }
    return true;
}

static bool transcribe(const uint8_t* wav, size_t wavLen, String& text)
{
    const char* boundary = "----AtomS3RFormBoundary7MA4YWxkTrZu0gW";

    String head;
    head += "--"; head += boundary;
    head += "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n";
    head += g_cfg.sttModel;
    head += "\r\n--"; head += boundary;
    head += "\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\n";
    head += OPENAI_STT_LANG;
    head += "\r\n--"; head += boundary;
    head += "\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\njson";
    head += "\r\n--"; head += boundary;
    head += "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n";
    head += "Content-Type: audio/wav\r\n\r\n";

    String tail = "\r\n--";
    tail += boundary;
    tail += "--\r\n";

    size_t total = head.length() + wavLen + tail.length();
    uint8_t* body = (uint8_t*)heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) {
        Serial.println("[STT] body allocation failed");
        return false;
    }
    memcpy(body, head.c_str(), head.length());
    memcpy(body + head.length(), wav, wavLen);
    memcpy(body + head.length() + wavLen, tail.c_str(), tail.length());

    String response;
    String url = apiEndpoint(g_cfg.sttUrl, "/audio/transcriptions");
    bool ok = httpPostRaw(url, String("multipart/form-data; boundary=") + boundary,
                          body, total, response, 60000);
    heap_caps_free(body);
    if (!ok) return false;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, response);
    if (err) {
        Serial.printf("[STT] JSON error: %s\n", err.c_str());
        return false;
    }

    text = doc["text"].as<String>();
    text.trim();
    return text.length() > 0;
}

static bool chat(const String& userText, String& reply)
{
    JsonDocument doc;
    doc["model"] = g_cfg.chatModel;
    doc["max_tokens"] = 240;
    doc["temperature"] = 0.6;

    JsonArray messages = doc["messages"].to<JsonArray>();

    JsonObject sys = messages.add<JsonObject>();
    sys["role"] = "system";
    sys["content"] = kSystemPrompt;

    for (const auto& m : s_history) {
        JsonObject o = messages.add<JsonObject>();
        o["role"] = m.role;
        o["content"] = m.content;
    }

    JsonObject user = messages.add<JsonObject>();
    user["role"] = "user";
    user["content"] = userText;

    String payload;
    serializeJson(doc, payload);

    String response;
    String url = apiEndpoint(g_cfg.chatUrl, "/chat/completions");
    // Local LLMs may need to load a model on the first request, so allow more
    // time than the cloud endpoint did.
    if (!httpPostRaw(url, "application/json",
                     (const uint8_t*)payload.c_str(), payload.length(),
                     response, 90000)) {
        return false;
    }

    JsonDocument out;
    DeserializationError err = deserializeJson(out, response);
    if (err) {
        Serial.printf("[CHAT] JSON error: %s\n", err.c_str());
        return false;
    }

    JsonVariant content = out["choices"][0]["message"]["content"];
    if (!content.is<const char*>()) {
        Serial.println("[CHAT] no text in response");
        return false;
    }

    reply = content.as<const char*>();
    reply.trim();
    if (reply.length() > 450) reply = reply.substring(0, 450);

    if (s_history.size() > 6) {
        s_history.erase(s_history.begin(), s_history.begin() + (s_history.size() - 6));
    }
    s_history.push_back({"user", userText});
    s_history.push_back({"assistant", reply});
    if (s_history.size() > 6) {
        s_history.erase(s_history.begin(), s_history.begin() + (s_history.size() - 6));
    }

    return reply.length() > 0;
}

static bool synthesize(const String& text, PsramBuffer& out)
{
    JsonDocument doc;
    doc["model"] = g_cfg.ttsModel;
    doc["voice"] = g_cfg.ttsVoice;
    doc["input"] = text;
    doc["response_format"] = "wav";

    String payload;
    serializeJson(doc, payload);

    String url = apiEndpoint(g_cfg.ttsUrl, "/audio/speech");
    WiFiClient plainClient;
    WiFiClientSecure secureClient;
    WiFiClient* client = selectHttpClient(url, plainClient, secureClient, 60000);

    HTTPClient http;
    http.setConnectTimeout(15000);
    http.setTimeout(60000);
    http.setReuse(false);

    if (!http.begin(*client, url)) {
        Serial.println("[TTS] HTTP begin failed");
        return false;
    }

    addApiKey(http);
    http.addHeader("Content-Type", "application/json");

    int code = http.POST((uint8_t*)payload.c_str(), payload.length());
    if (code != 200) {
        String err = http.getString();
        Serial.printf("[TTS] HTTP %d: %.200s\n", code, err.c_str());
        http.end();
        return false;
    }

    int size = http.getSize();
    if (size > 0) out.reserve((size_t)size);

    int written = http.writeToStream(&out);
    http.end();

    if (written <= 44) {
        Serial.printf("[TTS] short response: %d\n", written);
        return false;
    }
    return true;
}

// ============================================================
//  Recording with simple VAD
// ============================================================
struct MicDownsampler {
    float hpX1 = 0;
    float hpY1 = 0;
    int32_t acc = 0;
    int cnt = 0;

    bool push(int16_t x, int16_t& y)
    {
        float fy = 0.97f * (hpY1 + (float)x - hpX1);
        hpX1 = (float)x;
        hpY1 = fy;

        acc += (int32_t)fy;
        if (++cnt == 3) {
            y = (int16_t)(acc / 3);
            acc = 0;
            cnt = 0;
            return true;
        }
        return false;
    }
};

static uint8_t* recordSpeech(size_t& wavLen)
{
    const size_t maxSamples = MIC_MAX_SAMPLES;
    const size_t wavBytes = 44 + maxSamples * sizeof(int16_t);

    uint8_t* wav = (uint8_t*)heap_caps_malloc(wavBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!wav) {
        Serial.println("[REC] wav allocation failed");
        return nullptr;
    }
    int16_t* pcm = (int16_t*)(wav + 44);

    audioFlushInput();

    int16_t mic[256];
    int16_t ref[256];
    MicDownsampler ds;

    uint32_t calStart = millis();
    double noiseSq = 0;
    size_t noiseN = 0;

    while (millis() - calStart < 400) {
        if (g_aiCancel) {
            heap_caps_free(wav);
            return nullptr;
        }
        audioReadMic(mic, ref, 256);
        for (int i = 0; i < 256; i++) {
            int16_t s;
            if (!ds.push(mic[i], s)) continue;
            noiseSq += (double)s * s;
            noiseN++;
        }
    }

    double noiseRms = noiseN ? sqrt(noiseSq / noiseN) : 80.0;
    double threshold = noiseRms * 4.0 + 120.0;
    if (threshold < 300.0) threshold = 300.0;
    if (threshold > 5000.0) threshold = 5000.0;

    Serial.printf("[REC] noise=%.0f threshold=%.0f\n", noiseRms, threshold);

    size_t pos = 0;
    bool speech = false;
    size_t speechStart = 0;
    uint32_t lastVoice = 0;
    uint32_t recStart = millis();
    uint64_t sumSq = 0;
    size_t chunkN = 0;
    int16_t spectrumFrame[320];

    while (pos < maxSamples) {
        if (g_aiCancel) break;

        audioReadMic(mic, ref, 256);

        for (int i = 0; i < 256; i++) {
            int16_t s;
            if (!ds.push(mic[i], s)) continue;

            if (pos < maxSamples) pcm[pos++] = s;

            sumSq += (uint64_t)((int64_t)s * s);
            spectrumFrame[chunkN] = s;
            chunkN++;

            if (chunkN >= 320) {  // 20 ms at 16 kHz
                updateMicSpectrum(spectrumFrame, chunkN);
                double rms = sqrt((double)(sumSq / chunkN));
                sumSq = 0;
                chunkN = 0;

                int lvl = (int)(rms / 40.0);
                if (lvl > 255) lvl = 255;
                g_micLevel = (uint8_t)lvl;

                if (!speech) {
                    if (rms > threshold) {
                        speech = true;
                        lastVoice = millis();
                        size_t pre = (size_t)MIC_SAMPLE_RATE * MIC_PREROLL_MS / 1000;
                        speechStart = pos > pre ? pos - pre : 0;
                        Serial.println("[REC] speech detected");
                    } else if (millis() - recStart > MIC_WAIT_MS) {
                        Serial.println("[REC] no speech");
                        break;
                    }
                } else {
                    if (rms > threshold * 0.7) lastVoice = millis();
                    if (millis() - lastVoice > MIC_SILENCE_MS) {
                        Serial.println("[REC] silence, stop");
                        break;
                    }
                }
            }
        }

        if (speech && millis() - lastVoice > MIC_SILENCE_MS) break;
        if (!speech && millis() - recStart > MIC_WAIT_MS) break;
    }

    g_micLevel = 0;
    memset((void*)g_micSpectrum, 0, sizeof(g_micSpectrum));

    if (!speech || pos <= speechStart) {
        heap_caps_free(wav);
        return nullptr;
    }

    size_t n = pos - speechStart;
    if (n < MIC_SAMPLE_RATE / 2) {
        Serial.println("[REC] too short");
        heap_caps_free(wav);
        return nullptr;
    }

    if (speechStart) {
        memmove(pcm, pcm + speechStart, n * sizeof(int16_t));
    }

    writeWavHeader(wav, n * sizeof(int16_t), MIC_SAMPLE_RATE);
    wavLen = 44 + n * sizeof(int16_t);

    Serial.printf("[REC] captured %.1f s\n", (double)n / MIC_SAMPLE_RATE);
    return wav;
}

static bool playWav(const uint8_t* data, size_t len)
{
    WavInfo info;
    if (!parseWav(data, len, info)) {
        Serial.println("[PLAY] bad WAV");
        return false;
    }

    size_t outFrames = 0;
    int16_t* pcm = resampleTo48k(info.samples, info.frames, info.rate,
                                   info.channels, outFrames);
    if (!pcm) {
        Serial.println("[PLAY] resample failed");
        return false;
    }

    bool started = audioPlayPcm48(pcm, outFrames);
    if (!started) {
        heap_caps_free(pcm);
        return false;
    }

    uint32_t start = millis();
    uint32_t timeout = (uint32_t)(outFrames * 1000ULL / I2S_SAMPLE_RATE) + 8000;

    while (!audioPlaybackDone() && millis() - start < timeout) {
        if (g_aiCancel) {
            audioStopPlayback();
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    if (audioPlaybackActive()) {
        audioStopPlayback();
    }

    while (audioPlaybackActive() && millis() - start < timeout + 1000) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    // Let the last I2S DMA buffer finish before freeing PSRAM.
    vTaskDelay(pdMS_TO_TICKS(40));
    heap_caps_free(pcm);
    return !g_aiCancel;
}

// ============================================================
//  AI worker
// ============================================================
static void aiTask(void*)
{
    for (;;) {
        xEventGroupWaitBits(s_events, AI_BIT, pdTRUE, pdFALSE, portMAX_DELAY);

        if (g_aiBusy) continue;
        g_aiBusy = true;
        g_aiCancel = false;

        uint8_t* wav = nullptr;

        do {
            if (!g_wifiConnected) {
                setError("Wi-Fi is not connected");
                break;
            }
            audioFlush();
            audioStopPlayback();

            g_state = SysState::LISTENING;
            size_t wavLen = 0;
            wav = recordSpeech(wavLen);
            if (!wav) {
                if (!g_aiCancel) setError("No speech detected");
                break;
            }

            if (g_aiCancel) break;

            g_state = SysState::THINKING;

            String text;
            if (!transcribe(wav, wavLen, text)) {
                if (!g_aiCancel) setError("Speech recognition failed");
                break;
            }
            heap_caps_free(wav);
            wav = nullptr;

            if (g_aiCancel) break;
            Serial.printf("[AI] user: %s\n", text.c_str());

            String reply;
            if (!chat(text, reply)) {
                if (!g_aiCancel) setError("Chat request failed");
                break;
            }
            if (g_aiCancel) break;
            Serial.printf("[AI] reply: %s\n", reply.c_str());

            g_state = SysState::SPEAKING;

            PsramBuffer tts;
            if (!synthesize(reply, tts)) {
                if (!g_aiCancel) setError("Speech synthesis failed");
                break;
            }

            if (!playWav(tts.data(), tts.size()) && !g_aiCancel) {
                setError("Playback failed");
                break;
            }
        } while (false);

        if (wav) heap_caps_free(wav);
        g_aiBusy = false;
        g_aiCancel = false;
        g_state = SysState::IDLE;
        g_micLevel = 0;
    }
}

void aiInit()
{
    s_events = xEventGroupCreate();
    if (!s_events) {
        Serial.println("[AI] event group allocation failed");
        return;
    }
    xTaskCreatePinnedToCore(aiTask, "ai", 24576, nullptr, 2, nullptr, 0);
    Serial.println("[AI] worker started");
}

void aiRequest(const char* reason)
{
    if (g_aiBusy) {
        Serial.println("[AI] cancel requested");
        aiCancel();
        return;
    }
    Serial.printf("[AI] request (%s)\n", reason ? reason : "manual");
    if (s_events) xEventGroupSetBits(s_events, AI_BIT);
}

void aiCancel()
{
    g_aiCancel = true;
    audioStopPlayback();
}

bool aiIsBusy()
{
    return g_aiBusy;
}
