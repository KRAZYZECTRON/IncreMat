import asyncio

import sys

import threading

import queue

from pathlib import Path

from bleak.backends.winrt.util import allow_sta

allow_sta()

from bleak import BleakClient, BleakScanner

try:

    import pygame

except ImportError:

    print("Missing dependency. Run: pip install bleak pygame")

    sys.exit(1)
DEVICE_NAME        = "IncreMat"
SERVICE_UUID       = "4fafc201-1fb5-459e-8fcc-c5c9c3319100"
PLAYBACK_CHAR_UUID = "4fafc201-1fb5-459e-8fcc-c5c9c3319106"

MP3_ROOT       = Path(__file__).resolve().parent / "mp3"
SCAN_TIMEOUT_S = 15.0

play_queue: queue.Queue = queue.Queue()


def track_path(layer: int, chunk: int) -> Path:
    return MP3_ROOT / f"{layer:02d}" / f"{chunk:03d}.mp3"


def audio_thread() -> None:
    """Runs entirely in its own thread — pygame/SDL owns this COM apartment."""
    pygame.mixer.init()
    print("[audio] mixer ready")
    while True:
        item = play_queue.get()
        if item is None:          # sentinel → shutdown
            break
        layer, chunk = item
        path = track_path(layer, chunk)
        if not path.exists():
            print(f"[miss] L{layer} C{chunk}  ->  {path}")
            continue
        print(f"[play] L{layer} C{chunk}  ->  {path.name}")
        try:
            pygame.mixer.music.load(str(path))
            pygame.mixer.music.play()
        except pygame.error as e:
            print(f"[err ] pygame: {e}")


def on_playback_notify(_sender, data: bytearray) -> None:
    if len(data) < 2:
        print(f"[warn] short notify: {bytes(data).hex()}")
        return
    play_queue.put((data[0], data[1]))


async def run() -> None:
    # Audio lives in its own thread — bleak gets the main asyncio thread (MTA)
    t = threading.Thread(target=audio_thread, daemon=True)
    t.start()

    print(f"Scanning for {DEVICE_NAME} (up to {SCAN_TIMEOUT_S:.0f}s)...")
    device = await BleakScanner.find_device_by_name(DEVICE_NAME, timeout=SCAN_TIMEOUT_S)
    if device is None:
        print(f"Could not find '{DEVICE_NAME}'. Is the ESP32 on and advertising?")
        play_queue.put(None)
        return

    print(f"Connecting to {device.address}...")
    async with BleakClient(device) as client:
        if not client.is_connected:
            print("Failed to connect.")
            play_queue.put(None)
            return
        print("Connected. Discovering services...")
        for svc in client.services:
            print(f"  service {svc.uuid}")
            for ch in svc.characteristics:
                props = ",".join(ch.properties)
                print(f"    char  {ch.uuid}  [{props}]")

        print("Listening for playback notifications. Ctrl+C to quit.")
        await client.start_notify(PLAYBACK_CHAR_UUID, on_playback_notify)
        try:
            while client.is_connected:
                await asyncio.sleep(1.0)
        finally:
            try:
                await client.stop_notify(PLAYBACK_CHAR_UUID)
            except Exception:
                pass

    print("Disconnected.")
    play_queue.put(None)   # shut down audio thread cleanly


if __name__ == "__main__":
    try:
        asyncio.run(run())
    except KeyboardInterrupt:
        play_queue.put(None)
        print("\nBye.")