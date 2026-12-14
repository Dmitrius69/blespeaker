#!/usr/bin/env python3
"""
Companion sender for the AtomS3R + Voice Pyramid firmware.

The ESP32-S3 in AtomS3R has no Bluetooth Classic, so the firmware implements
a custom BLE GATT audio sink:

    service   7a3d0001-6b1e-4c2a-9f10-53e6a1b20001
    audio     7a3d0002-...   write / write-without-response
    control   7a3d0003-...   write
    status    7a3d0004-...   read / notify

Audio packets carry IMA ADPCM (4 bits per sample, 48 kHz mono). Each packet
starts with the decoder state, so a lost packet never corrupts the stream:

    u16 seq | i16 predictor | u8 step_index | u8 reserved | 236 x ADPCM byte

236 bytes = 472 samples = 9.83 ms.

Requirements:  pip install bleak soundcard numpy

Examples:
    python ble_speaker.py scan
    python ble_speaker.py play                    # system audio (loopback)
    python ble_speaker.py play --mic              # microphone
    python ble_speaker.py status
    python ble_speaker.py provision --ssid MyWiFi --pass secret --key sk-...
    python ble_speaker.py volume 70
    python ble_speaker.py brightness 40
    python ble_speaker.py ai
"""

import argparse
import asyncio
import queue
import struct
import sys
import threading

try:
    from bleak import BleakClient, BleakScanner
except ImportError:  # pragma: no cover
    print("Install dependencies first:  pip install -r requirements.txt")
    raise

SERVICE_UUID = "7a3d0001-6b1e-4c2a-9f10-53e6a1b20001"
AUDIO_UUID = "7a3d0002-6b1e-4c2a-9f10-53e6a1b20002"
CTRL_UUID = "7a3d0003-6b1e-4c2a-9f10-53e6a1b20003"
STATUS_UUID = "7a3d0004-6b1e-4c2a-9f10-53e6a1b20004"

DEVICE_NAME = "AtomS3R-Pyramid"

CMD_VOLUME = 0x01
CMD_BRIGHTNESS = 0x02
CMD_AI_START = 0x03
CMD_AUDIO_STOP = 0x04
CMD_SET_SSID = 0x10
CMD_SET_PASS = 0x11
CMD_WIFI_SAVE = 0x12
CMD_SET_KEY = 0x13
CMD_WIFI_CLEAR = 0x14
CMD_SET_STT_URL = 0x15
CMD_SET_CHAT_URL = 0x16
CMD_SET_TTS_URL = 0x17
CMD_SET_STT_MODEL = 0x18
CMD_SET_CHAT_MODEL = 0x19
CMD_SET_TTS_MODEL = 0x1A
CMD_SET_TTS_VOICE = 0x1B
CMD_STATUS = 0x20

STATE_NAMES = [
    "BOOT", "WIFI_CONNECTING", "IDLE", "BT_AUDIO",
    "LISTENING", "THINKING", "SPEAKING", "ERROR",
]

# ---------------------------------------------------------------------------
#  IMA ADPCM encoder (must stay bit-exact with src/adpcm.cpp)
# ---------------------------------------------------------------------------
STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37,
    41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173,
    190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894,
    6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289,
    16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
]

INDEX_TABLE = [
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
]

SAMPLES_PER_PACKET = 472
HEADER = struct.Struct("<HhBB")
PACKET_BYTES = HEADER.size + SAMPLES_PER_PACKET // 2
ATT_OVERHEAD = 3  # ATT write header: opcode + handle (2 bytes)
MIN_MTU = PACKET_BYTES + ATT_OVERHEAD


def _clamp16(v):
    if v > 32767:
        return 32767
    if v < -32768:
        return -32768
    return v


class AdpcmEncoder:
    """Stateful IMA ADPCM encoder matching the firmware decoder."""

    def __init__(self):
        self.predictor = 0
        self.index = 0

    def _decode_nibble(self, nibble):
        step = STEP_TABLE[self.index]
        diff = step >> 3
        if nibble & 1:
            diff += step >> 2
        if nibble & 2:
            diff += step >> 1
        if nibble & 4:
            diff += step
        if nibble & 8:
            diff = -diff

        self.predictor = _clamp16(self.predictor + diff)
        idx = self.index + INDEX_TABLE[nibble]
        self.index = 0 if idx < 0 else (88 if idx > 88 else idx)
        return self.predictor

    def _encode_sample(self, sample):
        step = STEP_TABLE[self.index]
        diff = int(sample) - self.predictor
        sign = 8 if diff < 0 else 0
        diff = -diff if sign else diff

        delta = 0
        if diff >= step:
            delta = 4
            diff -= step
        if diff >= (step >> 1):
            delta |= 2
            diff -= step >> 1
        if diff >= (step >> 2):
            delta |= 1

        nibble = sign | delta
        self._decode_nibble(nibble)
        return nibble

    def encode(self, samples):
        """Encode exactly SAMPLES_PER_PACKET int16 samples to packed nibbles."""
        out = bytearray(SAMPLES_PER_PACKET // 2)
        o = 0
        for i in range(0, SAMPLES_PER_PACKET, 2):
            lo = self._encode_sample(samples[i])
            hi = self._encode_sample(samples[i + 1])
            out[o] = (lo & 0x0F) | ((hi & 0x0F) << 4)
            o += 1
        return bytes(out)

    def packet(self, samples, seq=0):
        """Build a complete BLE packet. State is snapshotted before encoding."""
        header = HEADER.pack(seq & 0xFFFF, self.predictor, self.index, 0)
        return header + self.encode(samples)


# ---------------------------------------------------------------------------
#  Capture thread
# ---------------------------------------------------------------------------
def _capture_thread(dest, stop_event, use_mic):
    try:
        import numpy as np
        import soundcard as sc
    except ImportError:
        print("soundcard/numpy are required for streaming: pip install soundcard numpy")
        stop_event.set()
        return

    if use_mic:
        mic = sc.default_microphone()
    else:
        mic = sc.get_microphone(str(sc.default_speaker().name), include_loopback=True)

    print(f"Capturing from: {mic.name}")
    try:
        # channels=None keeps the device's native layout: loopback is usually
        # stereo, while many microphones are mono-only and reject channels=2.
        with mic.recorder(samplerate=48000, channels=None, blocksize=960) as rec:
            while not stop_event.is_set():
                data = rec.record(numframes=480)
                mono = data.mean(axis=1) if data.ndim > 1 else data
                pcm = np.clip(mono * 32767.0, -32768, 32767).astype(np.int16)
                if dest.full():
                    try:
                        dest.get_nowait()  # drop oldest
                    except queue.Empty:
                        pass
                dest.put_nowait(pcm)
    except Exception as exc:  # noqa: BLE001
        print(f"Capture failed: {exc}")
        stop_event.set()


# ---------------------------------------------------------------------------
#  BLE helpers
# ---------------------------------------------------------------------------
async def find_device(hint=None, timeout=8.0):
    print("Scanning for BLE devices...")
    devices = await BleakScanner.discover(timeout=timeout)
    if not devices:
        raise RuntimeError("No BLE devices found. Is the Pyramid powered on?")

    def matches(d):
        name = d.name or ""
        if hint:
            return hint.lower() in name.lower() or hint.lower() == d.address.lower()
        return name.startswith(DEVICE_NAME) or name == DEVICE_NAME

    for d in devices:
        if matches(d):
            print(f"Found: {d.name or '<no name>'} [{d.address}]")
            return d

    print("Available devices:")
    for d in devices:
        print(f"  {d.name or '<no name>'}  [{d.address}]")
    raise RuntimeError(
        f"Device '{hint or DEVICE_NAME}' not found. "
        "Pass --device with the name/address from the list above."
    )


async def connect(hint):
    device = await find_device(hint)
    client = BleakClient(device, timeout=15.0)
    await client.connect()

    if not client.is_connected:
        raise RuntimeError("Connection failed")

    mtu = getattr(client, "mtu_size", 0)
    print(f"Connected: {device.address} (MTU {mtu})")
    if mtu and mtu < MIN_MTU:
        print(f"WARNING: MTU {mtu} < {MIN_MTU}; audio streaming needs a "
              f"larger MTU. Control commands still work.")
    return client


async def write_ctrl(client, cmd, payload=b""):
    await client.write_gatt_char(CTRL_UUID, bytes([cmd]) + payload, response=True)


# ---------------------------------------------------------------------------
#  Commands
# ---------------------------------------------------------------------------
async def cmd_scan(_args):
    devices = await BleakScanner.discover(timeout=6.0)
    for d in devices:
        rssi = getattr(d, "rssi", "?")
        print(f"{d.address}  {rssi:>5}  {d.name or '<no name>'}")


async def cmd_play(args):
    try:
        import numpy as np
    except ImportError:
        raise RuntimeError("numpy is required: pip install numpy")

    client = await connect(args.device)

    mtu = getattr(client, "mtu_size", 0)
    if mtu and mtu < MIN_MTU:
        await client.disconnect()
        raise RuntimeError(
            f"BLE MTU is {mtu}, but audio needs at least {MIN_MTU}. "
            "Try an external USB Bluetooth 5.x adapter or another host."
        )

    dest = queue.Queue(maxsize=30)
    stop = threading.Event()
    threading.Thread(
        target=_capture_thread, args=(dest, stop, args.mic), daemon=True
    ).start()

    # Let the capture thread produce its first block or two.
    await asyncio.sleep(0.05)

    enc = AdpcmEncoder()
    leftover = np.empty(0, dtype=np.int16)
    period = SAMPLES_PER_PACKET / 48000.0
    loop = asyncio.get_running_loop()
    next_t = loop.time()
    underruns = 0
    sent = 0

    print("Streaming. Ctrl+C to stop.")
    try:
        while not stop.is_set() and client.is_connected:
            now = loop.time()
            if next_t > now:
                await asyncio.sleep(next_t - now)

            while leftover.size < SAMPLES_PER_PACKET:
                try:
                    chunk = dest.get_nowait()
                except queue.Empty:
                    break
                leftover = np.concatenate((leftover, chunk))

            if leftover.size >= SAMPLES_PER_PACKET:
                block = leftover[:SAMPLES_PER_PACKET]
                leftover = leftover[SAMPLES_PER_PACKET:]
            else:
                pad = np.zeros(SAMPLES_PER_PACKET - leftover.size, dtype=np.int16)
                block = np.concatenate((leftover, pad))
                leftover = np.empty(0, dtype=np.int16)
                underruns += 1

            packet = enc.packet(block, sent)
            await client.write_gatt_char(AUDIO_UUID, packet, response=False)
            sent += 1

            next_t += period
            if next_t < loop.time() - 0.2:
                next_t = loop.time()
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()
        print(f"\nStopped. Packets: {sent}, underruns: {underruns}")
        try:
            await client.disconnect()
        except Exception:
            pass


async def cmd_status(args):
    client = await connect(args.device)
    try:
        # Ask the firmware to publish a fresh status snapshot first.
        await write_ctrl(client, CMD_STATUS)
        await asyncio.sleep(0.25)
        data = bytes(await client.read_gatt_char(STATUS_UUID))
        if len(data) < 8:
            print(f"Status payload too short: {data.hex()}")
            return
        state_name = STATE_NAMES[data[0]] if data[0] < len(STATE_NAMES) else str(data[0])
        rssi = struct.unpack("b", data[6:7])[0]
        print(f"state       : {state_name}")
        print(f"volume      : {data[1]}")
        print(f"brightness  : {data[2]}")
        print(f"wifi        : {'yes' if data[3] else 'no'} (RSSI {rssi})")
        print(f"ble         : {'yes' if data[4] else 'no'}")
        print(f"ai busy     : {'yes' if data[5] else 'no'}")
    finally:
        await client.disconnect()


async def cmd_volume(args):
    client = await connect(args.device)
    try:
        await write_ctrl(client, CMD_VOLUME, bytes([max(0, min(100, args.value))]))
        print(f"Volume set to {max(0, min(100, args.value))}")
    finally:
        await client.disconnect()


async def cmd_brightness(args):
    client = await connect(args.device)
    try:
        await write_ctrl(client, CMD_BRIGHTNESS, bytes([max(0, min(100, args.value))]))
        print(f"Brightness set to {max(0, min(100, args.value))}")
    finally:
        await client.disconnect()


async def cmd_ai(args):
    client = await connect(args.device)
    try:
        await write_ctrl(client, CMD_AI_START)
        print("AI request sent")
    finally:
        await client.disconnect()


async def cmd_stop(args):
    client = await connect(args.device)
    try:
        await write_ctrl(client, CMD_AUDIO_STOP)
        print("Audio stopped")
    finally:
        await client.disconnect()


async def cmd_provision(args):
    client = await connect(args.device)
    try:
        if args.ssid is not None:
            await write_ctrl(client, CMD_SET_SSID, args.ssid.encode("utf-8"))
            print(f"SSID: {args.ssid}")
        if args.password is not None:
            await write_ctrl(client, CMD_SET_PASS, args.password.encode("utf-8"))
            print("Password: set")
        if args.key is not None:
            await write_ctrl(client, CMD_SET_KEY, args.key.encode("utf-8"))
            print("API key: cleared" if not args.key else "API key: set")
        ai_settings = [
            ("STT URL", args.stt_url, CMD_SET_STT_URL, 128),
            ("chat URL", args.chat_url, CMD_SET_CHAT_URL, 128),
            ("TTS URL", args.tts_url, CMD_SET_TTS_URL, 128),
            ("STT model", args.stt_model, CMD_SET_STT_MODEL, 64),
            ("chat model", args.chat_model, CMD_SET_CHAT_MODEL, 64),
            ("TTS model", args.tts_model, CMD_SET_TTS_MODEL, 64),
            ("TTS voice", args.tts_voice, CMD_SET_TTS_VOICE, 32),
        ]
        for name, value, command, max_bytes in ai_settings:
            if value is None:
                continue
            payload = value.encode("utf-8")
            if not payload or len(payload) > max_bytes:
                raise ValueError(f"{name} must be 1..{max_bytes} UTF-8 bytes")
            await write_ctrl(client, command, payload)
            print(f"{name}: updated")
        if args.clear_wifi:
            await write_ctrl(client, CMD_WIFI_CLEAR)
            print("Wi-Fi credentials cleared")
        elif args.ssid is not None or args.password is not None:
            await write_ctrl(client, CMD_WIFI_SAVE)
            print("Wi-Fi credentials saved, reconnecting")
        if args.volume is not None:
            v = max(0, min(100, args.volume))
            await write_ctrl(client, CMD_VOLUME, bytes([v]))
            print(f"Volume: {v}")
        if args.brightness is not None:
            b = max(0, min(100, args.brightness))
            await write_ctrl(client, CMD_BRIGHTNESS, bytes([b]))
            print(f"Brightness: {b}")
        if not any([args.ssid is not None, args.password is not None,
                    args.key is not None, args.volume is not None,
                    args.brightness is not None, args.clear_wifi,
                    any(value is not None for _, value, _, _ in ai_settings)]):
            print("Nothing to do; see --help")
    finally:
        await client.disconnect()


# ---------------------------------------------------------------------------
#  CLI
# ---------------------------------------------------------------------------
def build_parser():
    p = argparse.ArgumentParser(
        description="BLE audio sender / remote control for AtomS3R Voice Pyramid"
    )
    p.add_argument("--device", "-d", help="device name substring or MAC address")
    sub = p.add_subparsers(dest="command", required=True)

    sub.add_parser("scan", help="list BLE devices")

    play = sub.add_parser("play", help="stream audio to the speaker")
    play.add_argument("--mic", action="store_true",
                      help="capture the default microphone instead of system audio")

    sub.add_parser("status", help="read device status")
    sub.add_parser("ai", help="start the AI assistant")
    sub.add_parser("stop", help="stop audio playback")

    vol = sub.add_parser("volume", help="set volume (0-100)")
    vol.add_argument("value", type=int)

    bright = sub.add_parser("brightness", help="set LED brightness (0-100)")
    bright.add_argument("value", type=int)

    prov = sub.add_parser("provision", help="store Wi-Fi and AI service settings")
    prov.add_argument("--ssid")
    prov.add_argument("--pass", dest="password")
    prov.add_argument("--key", help="optional API key (empty string clears it)")
    prov.add_argument("--stt-url", help="base URL for OpenAI-compatible speech-to-text")
    prov.add_argument("--chat-url", help="base URL for OpenAI-compatible chat")
    prov.add_argument("--tts-url", help="base URL for OpenAI-compatible text-to-speech")
    prov.add_argument("--stt-model", help="speech-to-text model name")
    prov.add_argument("--chat-model", help="chat model name (e.g. Ollama model)")
    prov.add_argument("--tts-model", help="text-to-speech model name")
    prov.add_argument("--tts-voice", help="text-to-speech voice name")
    prov.add_argument("--volume", type=int)
    prov.add_argument("--brightness", type=int)
    prov.add_argument("--clear-wifi", action="store_true")

    return p


COMMANDS = {
    "scan": cmd_scan,
    "play": cmd_play,
    "status": cmd_status,
    "ai": cmd_ai,
    "stop": cmd_stop,
    "volume": cmd_volume,
    "brightness": cmd_brightness,
    "provision": cmd_provision,
}


def main():
    args = build_parser().parse_args()
    if args.command != "scan" and not args.device:
        args.device = None  # auto-detect by name
    try:
        asyncio.run(COMMANDS[args.command](args))
    except KeyboardInterrupt:
        print("\nInterrupted")
    except Exception as exc:  # noqa: BLE001
        print(f"Error: {exc}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
