# blespeaker — BLE-колонка и Wi-Fi ИИ-помощник на AtomS3R + Voice Pyramid

Прошивка для M5Stack **AtomS3R** с базой **Voice Pyramid** (Echo Pyramid).

Что умеет:

- принимать звук с ПК/телефона по BLE и играть его на динамике пирамиды;
- подсвечивать RGB-кольца пирамиды в такт музыке (VU-метр);
- регулировать громкость и яркость свайпами по боковым сенсорным площадкам;
- по тапу (или кнопке) записывать голос, распознавать его через OpenAI Whisper,
  получать ответ от GPT и озвучивать его через OpenAI TTS;
- хранить настройки (Wi-Fi, ключ API, громкость, яркость) в NVS.

---

## ⚠️ Важно про Bluetooth

В AtomS3R стоит **ESP32-S3**, у которого есть только **BLE**, но **нет
Bluetooth Classic**. Поэтому:

- AtomS3R **не может** притворяться обычным A2DP-динамиком и спариваться с
  Windows/Android как «колонка»;
- вместо этого прошивка поднимает **собственный BLE GATT-аудиосервис**, а на ПК
  запускается companion-скрипт `tools/ble_speaker.py`, который захватывает
  системный звук и отправляет его на устройство.

Официальная «Bluetooth-колонка» от M5Stack работает на Atom Matrix (ESP32 c
Bluetooth Classic) — с AtomS3R этот сценарий технически невозможен.

---

## Железо

| Компонент | Что используется |
|---|---|
| Мозг | AtomS3R (ESP32-S3-PICO-1-N8R8, 8 МБ flash, 8 МБ OPI PSRAM) |
| База | Voice Pyramid: STM32G030 (touch + RGB), ES8311 (DAC), ES7210 (ADC), AW87559 (PA), Si5351 (MCLK) |
| I2C базы | SDA = GPIO38, SCL = GPIO39 |
| I2S базы | BCLK = GPIO6, LRCK = GPIO8, ESP→DAC = GPIO7, ADC→ESP = GPIO5 |
| Кнопка AtomS3R | GPIO41 (активна вниз) |

Пирамиду **обязательно** питать от её собственного USB-C / HY2.0 (5 В), одного
питания от AtomS3R недостаточно — усилитель и подсветка потребляют заметно
больше.

---

## Сборка и прошивка

Нужен [PlatformIO Core](https://platformio.org/install) (или расширение для
VS Code).

```bash
cd blespeaker
pio run                 # сборка
pio run -t upload       # прошивка
pio device monitor      # лог, 115200
```

Параметры платы уже прописаны в `platformio.ini`:

- `board = esp32-s3-devkitc-1`
- `board_build.arduino.memory_type = qio_opi` (OPI PSRAM)
- `board_build.partitions = default_8MB.csv`
- `upload_flags = --no-stub` — обход бага esptool 4.5.1: на нативном
  USB-Serial/JTAG порту ESP32-S3 загрузочный stub перестаёт отвечать
  (`Stub running...` → `No serial data received`). ROM-загрузчик работает,
  просто медленнее.
- зависимости: `M5Echo-Pyramid`, `ArduinoJson`

При первом старте в логе должно появиться примерно такое:

```
==============================================
 AtomS3R Voice Pyramid 1.0.2
 AtomS3R + Voice Pyramid
==============================================
[CFG] ssid='<none>' key=none vol=45 bright=70
[AUDIO] init Voice Pyramid...
I2S Init OK (IDF4 Legacy) - 48000 Hz
[ES8311] Init OK
[AUDIO] STM32 fw=0x..
[AUDIO] ready
[BLE] advertising as 'AtomS3R-Pyramid'
[AI] worker started
```

---

## Настройка Wi-Fi и ключа OpenAI

Есть два способа.

### 1. Через BLE (рекомендуется)

```bash
cd tools
pip install -r requirements.txt

python ble_speaker.py provision \
    --ssid "MyWiFi" --pass "secret" \
    --key "sk-..." \
    --volume 60 --brightness 70
```

Устройство сохранит данные в NVS и переподключится к Wi-Fi. Ключ API хранится
в NVS; в исходниках его держать не обязательно.

### 2. Прямо в `src/config.h`

```c
#define DEFAULT_WIFI_SSID "MyWiFi"
#define DEFAULT_WIFI_PASS "secret"
#define DEFAULT_OPENAI_KEY "sk-..."
```

Значения из `config.h` используются только пока в NVS ничего не сохранено.

Модели и голос тоже меняются в `config.h`:

```c
#define OPENAI_STT_MODEL  "whisper-1"
#define OPENAI_CHAT_MODEL "gpt-4o-mini"
#define OPENAI_TTS_MODEL  "tts-1"
#define OPENAI_TTS_VOICE  "alloy"
#define OPENAI_STT_LANG   "ru"
```

### Полностью локальный голосовой ИИ (STT + TTS + чат)

AtomS3R отправляет аудио по Wi-Fi на три OpenAI-compatible сервиса в локальной
сети: STT (`/audio/transcriptions`), чат (`/chat/completions`) и TTS
(`/audio/speech`). STT-сервис должен принимать multipart WAV и возвращать JSON с
полем `text`, а TTS — WAV. Сервисы должны слушать LAN-интерфейс компьютера, а не
только `localhost`.

В `tools/local_ai/` лежит готовый стек для Windows: **whisper.cpp** (STT),
**Piper** (TTS) и прокси к **Ollama**. Один порт `8000` отдаёт все три маршрута,
поэтому в брандмауэре нужно открыть только его.

Установка (нужен Python 3.14 — у onnxruntime пока нет колёс под 3.15 — и `uv`
или `py` launcher):

```powershell
cd tools\local_ai
.\setup.ps1                   # whisper small + голос irina, около 550 МБ
.\setup.ps1 -OpenFirewall     # то же плюс правило брандмауэра (от администратора)
```

Запуск и готовая команда `provision` с IP компьютера:

```powershell
.\run.ps1
# другой размер модели / голос:
.\run.ps1 -Model medium -Voice ru_RU-dmitri-medium

# записать настройки в колонку по BLE (когда сервер уже запущен):
.\provision.ps1
```

Скрипт печатает команду вида (выполнять из папки `tools/`):

```powershell
python ble_speaker.py provision --key= `
    --stt-url "http://192.168.1.110:8000/v1" --stt-model "small" `
    --chat-url "http://192.168.1.110:8000/v1" --chat-model "qwen3.5:4b" `
    --tts-url "http://192.168.1.110:8000/v1" --tts-model "piper-local" `
    --tts-voice "ru_RU-irina-medium"
```

Добавьте `--ssid/--pass`, если колонка ещё не подключена к Wi-Fi (только 2.4 ГГц).
`--key=` очищает ранее сохранённый ключ OpenAI (в PowerShell пустая строка
`--key ""` не передаётся в native-команду). Проверка сервера без колонки:

```powershell
curl.exe http://127.0.0.1:8000/health
```

Что важно знать:

- чат идёт через прокси в Ollama (`http://127.0.0.1:11434/v1`), поэтому Ollama
  должен быть запущен, а модель загружена: `ollama pull qwen3.5:4b`;
- сервер сам добавляет `reasoning_effort: "none"` для Ollama, иначе Qwen3-модели
  тратят весь ответ на «размышления» и возвращают пустой `content`;
- TTS отдаёт только WAV — прошивка не умеет декодировать MP3;
- `small` — минимум для нормального русского, `medium` заметно точнее, но
  медленнее; на CPU распознавание 5–10-секундной фразы занимает 2–5 с;
- если брандмауэр не открыт, разрешите Python доступ в частной сети или
  запустите `setup.ps1 -OpenFirewall` от администратора.

Можно подключить и внешние сервисы: `--chat-url`/`--stt-url`/`--tts-url`
настраиваются отдельно, а облачные значения по умолчанию сохраняются для тех
сервисов, URL которых не изменён.

---

## Управление

| Действие | Что происходит |
|---|---|
| Свайп по левой паре сенсоров | громкость ±5 |
| Свайп по правой паре сенсоров | яркость подсветки ±10 |
| Короткий тап по любому сенсору | старт ИИ (повторный тап — отмена) |
| Кнопка GPIO41 | старт/отмена ИИ |

Сенсоры пирамиды: TP1–TP4, статус читается из регистра `0x00`. Пары
`TP1/TP2` и `TP3/TP4` соответствуют сторонам; если направление свайпа
кажется инвертированным, поменяйте в `config.h`:

```c
#define SWIPE_INVERT_LEFT  1
#define SWIPE_INVERT_RIGHT 1
```

Громкость и яркость сохраняются в NVS через 1.5 с после последнего изменения,
чтобы не изнашивать флеш.

---

## Python-компаньон (BLE-колонка)

`tools/ble_speaker.py` умеет:

- сканировать эфир;
- стримить системный звук Windows (WASAPI loopback) или микрофон;
- читать статус;
- менять громкость/яркость;
- запускать ИИ;
- записывать Wi-Fi и ключ OpenAI.

### Установка

```bash
cd tools
pip install -r requirements.txt
```

Нужен BLE-адаптер (4.0+) и Python 3.10+.

### Примеры

```bash
python ble_speaker.py scan
python ble_speaker.py play                 # системный звук (loopback)
python ble_speaker.py play --mic           # микрофон ПК
python ble_speaker.py status
python ble_speaker.py volume 70
python ble_speaker.py brightness 40
python ble_speaker.py ai
python ble_speaker.py stop
```

Если в эфире несколько устройств, укажите адрес или часть имени:

```bash
python ble_speaker.py --device 7A:3D:... play
python ble_speaker.py --device Pyramid status
```

Во время `play` скрипт печатает число отправленных пакетов и число
«underrun» (нехватка данных). Несколько underrun в начале — нормально, пока
заполняется буфер. Если они идут постоянно, см. «Проблемы».

---

## Как это работает

### BLE-аудиотракт

- Моно, 48 кГц, IMA ADPCM (4 бита на сэмпл) → 24 КБ/с.
- Один пакет: 6 байт заголовка + 236 байт данных = **242 байта**,
  это 472 сэмпла ≈ 9.83 мс.
- Заголовок: `u16 seq | i16 predictor | u8 step_index | u8 reserved`.
  Состояние адаптивного декодера передаётся в каждом пакете, поэтому потеря
  пакета не «ломает» звук — следующий пакет декодируется с корректного
  состояния.
- На устройстве стоит кольцевой буфер на 8192 сэмпла (~170 мс). Воспроизведение
  стартует после накопления 4096 сэмплов (~85 мс).

UUID:

```
service  7a3d0001-6b1e-4c2a-9f10-53e6a1b20001
audio    7a3d0002-6b1e-4c2a-9f10-53e6a1b20002   write / write-no-response
control  7a3d0003-6b1e-4c2a-9f10-53e6a1b20003   write
status   7a3d0004-6b1e-4c2a-9f10-53e6a1b20004   read / notify
```

### Команды управления

Первый байт — команда, дальше payload:

| Код | Команда | Payload |
|---|---|---|
| `0x01` | громкость | 1 байт 0–100 |
| `0x02` | яркость | 1 байт 0–100 |
| `0x03` | старт ИИ | — |
| `0x04` | стоп аудио | — |
| `0x10` | SSID | UTF-8 |
| `0x11` | пароль Wi-Fi | UTF-8 |
| `0x12` | сохранить Wi-Fi и переподключиться | — |
| `0x13` | API key (пустой payload удаляет ключ) | UTF-8 |
| `0x14` | очистить Wi-Fi | — |
| `0x15`–`0x17` | URL STT, чата и TTS | UTF-8 |
| `0x18`–`0x1B` | модели STT, чата, TTS и голос | UTF-8 |
| `0x20` | запросить статус | — |

Статус (8 байт): `state, volume, brightness, wifi, ble, ai_busy, rssi(int8), 0`.

### ИИ-сценарий

1. Тап → состояние `LISTENING`, запись с микрофона ES7210.
2. Простой VAD: калибровка шума 400 мс, ожидание речи до 4 с, остановка после
   1 с тишины, максимум 12 с.
3. Микширование в моно + даунсэмплинг 48 → 16 кГц (ФНЧ + децимация на 3).
4. WAV → `POST /v1/audio/transcriptions` (Whisper).
5. `POST /v1/chat/completions` с коротким системным промптом (ответ по-русски,
   1–3 предложения) и историей из 6 последних сообщений.
6. `POST /v1/audio/speech` (`tts-1`, WAV) → разбор WAV → ресемплинг в 48 кГц →
   воспроизведение.
7. Затемнение в `IDLE`.

HTTPS-запросы используют `WiFiClientSecure::setInsecure()` (сертификат не
проверяется); локальные `http://` endpoints соединяются без TLS. API key
добавляется только если он задан.

---

## Индикация

| Состояние | Цвет / эффект |
|---|---|
| `BOOT`, `WIFI_CONNECTING` | оранжевая пульсация |
| `IDLE` | слабое голубое «дыхание» |
| `BT_AUDIO` | радужный VU-метр по уровню сигнала |
| `LISTENING` | зелёный VU-метр по уровню микрофона |
| `THINKING` | бегущая синяя «комета» |
| `SPEAKING` | фиолетовый VU-метр |
| `ERROR` | красное мигание |

Оба кольца (каналы RGB1 и RGB2) обновляются одной I2C-записью на канал
(56 байт: 14 светодиодов × `{B,G,R,0}`).

---

## Структура проекта

```
blespeaker/
├── platformio.ini
├── README.md
├── src/
│   ├── main.cpp            точка входа, главный цикл
│   ├── config.h            пины, UUID, модели, настройки по умолчанию
│   ├── app_state.*         глобальное состояние и уровни для LED
│   ├── app_config.*        NVS-конфиг (Wi-Fi, ключ, громкость, яркость)
│   ├── adpcm.*             IMA ADPCM декодер
│   ├── pcm_ring.*          SPSC-кольцо PCM в PSRAM
│   ├── audio_system.*      I2S, кодеки, BLE/AI воспроизведение, VU
│   ├── ble_audio.*         GATT-сервер, приём пакетов, команды
│   ├── wifi_manager.*      подключение и переподключение Wi-Fi
│   ├── ai_assistant.*      запись, VAD, Whisper/GPT/TTS, воспроизведение
│   ├── led_effects.*       эффекты и запись RGB-блоков
│   └── touch_input.*       сенсоры, свайпы, тапы, кнопка
└── tools/
    ├── ble_speaker.py      companion для ПК
    ├── requirements.txt
    └── local_ai/
        ├── setup.ps1       загрузка whisper.cpp, Piper и моделей
        ├── run.ps1         запуск локального STT/TTS/чата
        ├── provision.ps1   запись адресов сервера в колонку по BLE
        └── local_ai_server.py  OpenAI-совместимый сервер на одном порту
```

---

## Проблемы и решения

**Устройство перезагружается по кругу, в логе
`Should enable WiFi modem sleep when both WiFi and Bluetooth are enabled`.**
Это ошибка старых версий прошивки: Wi-Fi запускался с отключённым modem sleep
при работающем BLE, и ESP-IDF вызывал `abort()`. В версии 1.0.1 и новее modem
sleep всегда включён — прошейте актуальную сборку.

**`A fatal error occurred: No serial data received` при прошивке.**
Баг esptool 4.5.1 на нативном USB-Serial/JTAG порту ESP32-S3: после
`Stub running...` порт замолкает. В `platformio.ini` уже стоит
`upload_flags = --no-stub`, прошивайте из папки проекта. Если ошибка осталась:

```bash
pio run -t upload --upload-port COM3
```

и убедитесь, что порт не занят монитором (закройте `pio device monitor` или
вкладку Serial Monitor в VS Code).

**`[AUDIO] PA (AW87559) not detected` / нет звука.**
Питание: пирамида должна быть подключена к **своему** USB Type-C или
HY2.0-4P (5 В) снизу. Производитель прямо предупреждает: «Powering from any
other source may prevent the device from starting normally». От одного AtomS3R
STM32, ES8311 и Si5351 работают, а усилитель AW87559 — нет.
Прошивка печатает диагностику:

```
[AUDIO] PA (AW87559) not detected; check the pyramid 5V supply
[AUDIO] amplifier does not ACK on I2C at 0x5B
[AUDIO] pyramid 5V rail = 1118 mV
[AUDIO] pyramid 5V input is unpowered: connect its own USB-C
```

`~1.1 В` — это наводка через переходной разъём, реальные 5 В дают около
`5000 mV`, и сообщение об отсутствии питания исчезает.

**`[ES7210] Chip ID reg(0x3D) = 0x00/0xFF` / микрофон не работает, ИИ не слышит.**
Микрофонный АЦП ES7210 не выдерживает 400 кГц на длинной шине и не подтверждает
адрес. Начиная с версии 1.0.2 прошивка после инициализации переводит шину на
100 кГц и заново настраивает ES7210 — в логе появляется
`[ES7210] Chip ID reg(0x3D) = 0x72`. Если и это не помогло, проверьте питание
пирамиды (см. выше) и плотность посадки AtomS3R в разъём.

**`[AUDIO] Voice Pyramid init failed` / нет звука.**
Проверьте, что пирамида запитана от своего USB-C, а не только от AtomS3R.
Иногда помогает перезагрузка: STM32 в базе сбрасывает усилитель при старте.
Проверьте, что AtomS3R плотно сидит в разъёме.

**BLE подключается, но звук рвётся.**
Скрипт печатает `underrun`. Причины:

- хост не согласовал MTU 247 — `python ble_speaker.py status` и лог покажут
  размер; нужен адаптер/стек с поддержкой большого MTU;
- Windows выбрал интервал соединения 15 мс вместо 7.5 мс — в этом случае
  BLE физически не успевает принять 100 пакетов/с; попробуйте другой
  BLE-адаптер (внешний USB-BT 5.x обычно лучше встроенного);
- одновременно идёт активный Wi-Fi трафик — BLE и Wi-Fi делят радио, уменьшите
  нагрузку или отключите Wi-Fi, если ИИ не нужен.

**`Wi-Fi is not connected` при тапе.**
Проверьте `provision` и лог `[WiFi]`. Устройство поддерживает только 2.4 ГГц.

**Ошибки HTTP 401/429 или локальный ИИ недоступен.**
Для облачных endpoints проверьте API key и лимиты. Для локальных убедитесь, что
серверы доступны устройству по Wi-Fi, слушают LAN-интерфейс и реализуют нужные
OpenAI-compatible маршруты. Коды ошибок печатаются в лог (`[HTTP] ...`,
`[STT] ...`, `[CHAT] ...`, `[TTS] ...`).

**`Speech recognition failed` / `Speech synthesis failed` с `tools\local_ai`.**
Откройте `http://<IP-ПК>:8000/health` с телефона в той же Wi-Fi-сети: `stt` и
`tts` должны быть `true`, `chat` — `true`, если запущен Ollama. Если с ПК
работает, а с телефона нет — это брандмауэр Windows (разрешите Python в частной
сети или `setup.ps1 -OpenFirewall`). Лог распознавания пишется в
`tools/local_ai/whisper-server.log`, ошибки Piper и HTTP — в консоль `run.ps1`.
Проверьте, что в `--stt-url`/`--tts-url` указан `/v1` и тот же порт.

**`Chat request failed` / ассистент молчит.**
Убедитесь, что Ollama запущен (`ollama list`) и модель из `--chat-model`
существует. Для «думающих» моделей (Qwen3 и подобных) сервер сам добавляет
`reasoning_effort: "none"`; при использовании другого прокси добавьте этот
параметр сами или возьмите instruct-модель. Первый запрос после старта может
занимать 10–30 с, пока Ollama загружает модель в память.

**ИИ не слышит речь.**
Микрофоны пирамиды направлены вверх; говорите ближе. VAD-порог
подстраивается под шум, но при очень громком фоне запись может не начаться —
уменьшите шум или увеличьте `MIC_PREROLL_MS`/порог в `ai_assistant.cpp`.

**Loopback не захватывает звук.**
Некоторые приложения (DRM, эксклюзивный WASAPI) не попадают в общий микс.
Проверьте `python ble_speaker.py play --mic` — если с микрофона звук идёт,
проблема в захвате системы, а не в BLE.

**Свайпы не работают или работают «наоборот».**
Проверьте в логе `[TOUCH] volume=...` / `[TOUCH] brightness=...`.
Направление инвертируется в `config.h` (`SWIPE_INVERT_LEFT/RIGHT`).

---

## Ограничения

- Нет A2DP/Bluetooth Classic — только собственный BLE-протокол.
- Задержка тракта ПК→динамик ≈ 0.15–0.25 с (буфер + BLE). Для видео
  используйте плеер с компенсацией задержки.
- ИИ работает только при наличии интернета и ключа OpenAI.
- `tts-1` отдаёт WAV 24 кГц — прошивка ресемплирует его в 48 кГц линейной
  интерполяцией (для речи этого достаточно).
- Пирамида и AtomS3R питаются раздельно; при просадке 5 В усилитель может
  уходить в защиту.
