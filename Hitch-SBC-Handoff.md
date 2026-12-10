# Hitch USB microphone · SBC integration

Save any open take on Windows, then move the Waveshare's USB data cable to a **USB host port on the SBC**. Plug it in with all board buttons released so Hitch starts normally. The ESP listens for **“Hey Hitch”** using its onboard microphones and MultiNet7 model. Firmware 3.0.2 also accepts **“Oye Hitch”** and **“Hitch start”** and sends the same start event for all three. The SBC opens the microphone, records, and runs your transcription software. Your SBC can also start a recording itself from a button, API, or service. Both triggers use the same recording function.

This handoff covers Hitch firmware **2.0.2 through 2.0.5** (USB release values `0x0202` through `0x0205`). The example assumes a Linux SBC with ALSA and one Hitch attached. The firmware protocol was verified on the existing Windows setup. Both start/save paths in the example were tested with simulated devices and produced valid WAV files. Audio and HID access still need a hardware test on your SBC.

## What travels over USB

| Interface | What the SBC gets | How to use it |
| --- | --- | --- |
| USB Audio Class, interfaces 0–1 | **Hitch USB Mic**, mono, 16,000 Hz, signed 16-bit little-endian PCM | Open as an ordinary capture device. The ESP averages its two microphones into one channel. Each second is 32,000 bytes of PCM. |
| Vendor HID, interface 2 | Start and save events, plus a host-state heartbeat | Match VID `303a`, PID `8000`, product `Hitch USB Mic`, usage page `0xff00`. Use HIDAPI to open this interface. |

### One recording, end to end

1. **Arm the board.** Open HID and send feature report `00 01` immediately. Repeat every **one second** while idle. The first byte is HIDAPI's report-ID placeholder for this unnumbered report. The firmware receives the second byte as its payload.
2. **Start on the SBC.** Saying “Hey Hitch” makes the ESP send interrupt input byte `02` while the host is armed. On that event, open the USB audio input and start writing samples. A start command from your SBC's own UI calls the same code directly. Opening audio starts capture; the HID message alone does not create a recording.
3. **Acknowledge recording.** Once audio capture starts, send feature report `00 02` immediately and every second during recording. On 2.0.4 and later the reels turn, the timer advances, and the tape responds to sound. Earlier versions display REC. Wait for recording feedback before dictating. The wake event carries no audio or pre-roll.
4. **Finish and transcribe.** While recording, **KEY** sends interrupt byte `01`. Say **Hitch stop** on 2.0.5 or **Hitch stop now** on 2.0.4 to send the same byte. Your SBC can also request a stop locally. Close the WAV, send `00 01` to rearm, and hand the finalized path to your transcriber. For streaming transcription, feed it the same PCM blocks as the WAV writer and flush it on stop. A pause leaves the take open.
5. **Shut down.** Save any active recording, send `00 00` if connected, then close HID. If heartbeats lapse for more than **3.5 seconds**, the ESP treats the host as offline. It still recognizes the phrase locally. Wake notifications missed while the host is offline are not replayed.

**Direction matters.** Read wake and KEY events with HIDAPI `read()`. A polled `get_input_report()` on firmware 2.0.2 returns display diagnostics. An optional `get_feature_report(0, 2)[-1]` gives the board's displayed state: `1` listening, `2` recording, `3` recently heard the phrase, `4` loading the model, or `5` model error. A listening display alone does not confirm the host is sending heartbeats. [Linux HID report conventions](https://docs.kernel.org/hid/hidraw.html)

## Bring up a Debian-family SBC

```sh
sudo apt install usbutils alsa-utils libportaudio2 python3-hid python3-venv
python3 -m venv --system-site-packages .venv
.venv/bin/python -m pip install sounddevice
lsusb -d 303a:8000
arecord -l
.venv/bin/python -m sounddevice
```

Select the **input** device with Hitch in its name in the last command. Pass its numeric index to the example below. Recheck it after reconnecting USB. For an existing ALSA-based recorder, select Hitch's capture device from `arecord -l` and request `S16_LE`, one channel, 16000 Hz. The Debian `python3-hid` package provides the `hid` module used below. [Debian HIDAPI package](https://packages.debian.org/trixie/python3-hid)

For a headless service, its account needs access to both the Hitch `/dev/hidraw*` node and ALSA capture. If audio works but opening HID gives “permission denied,” grant the recorder's group access to that specific device. For example, on a system using the `audio` group, install this line in `/etc/udev/rules.d/70-hitch.rules`, reload with `sudo udevadm control --reload-rules`, and reconnect Hitch. The service account must belong to that group.

```udev
SUBSYSTEM=="hidraw", KERNEL=="hidraw*", ATTRS{idVendor}=="303a", ATTRS{idProduct}=="8000", GROUP="audio", MODE="0660"
```

## Enter download mode from the Radxa

With firmware 2.0.5 or later, run `~/.local/bin/hitch-bootloader` as the Hitchnote service user while the recorder is in standby. The helper sends HID feature report `00 42` and prints the ESP32-S3 ROM serial port once it appears at the same physical USB connection. Use that port with esptool. Firmware 2.0.4 and earlier require holding BOOT during reset to install the first update. The helper source is [hitch_bootloader.py](hitch_bootloader.py).

## Minimal Linux recorder

Save the block as `hitch_recorder.py`. Run `.venv/bin/python hitch_recorder.py INPUT_INDEX` with your device index. Speak **“Hey Hitch”** to start and press **KEY** to save. To test control entirely from the SBC, use the printed process ID with `kill -USR1 PID` to start and `kill -USR2 PID` to save. Ctrl+C saves the current clip and exits.

```python
import os
import signal
import sys
import time
import wave
from contextlib import ExitStack
from datetime import datetime
from pathlib import Path

import hid
import sounddevice as sd

device = int(sys.argv[1])
sd.check_input_settings(device=device, channels=1, dtype="int16", samplerate=16000)
boards = [d for d in hid.enumerate(0x303A, 0x8000)
          if d["product_string"] == "Hitch USB Mic"
          and (d.get("usage_page") == 0xFF00 or d.get("interface_number") == 2)]
if len(boards) != 1:
    sys.exit("Connect one Hitch USB Mic and check HID permissions.")

requests = []
signal.signal(signal.SIGUSR1, lambda *_: requests.append(2))
signal.signal(signal.SIGUSR2, lambda *_: requests.append(1))
signal.signal(signal.SIGTERM, lambda *_: requests.append(0))
folder = Path("recordings")
folder.mkdir(exist_ok=True)
ctl = hid.device()
ctl.open_path(boards[0]["path"])
clip = None
next_heartbeat = 0
print(f"Hitch recorder PID {os.getpid()}", flush=True)

def send_state(value):
    ctl.send_feature_report(bytes([0, value]))

def finish():
    global clip
    if clip is None:
        return
    resources, stream, wav, partial, final = clip
    clip = None
    resources.close()                  # Finalize the WAV header before publishing.
    partial.rename(final)
    print(f"Saved {final.resolve()}", flush=True)
    # Enqueue 'final' here for your transcription worker.

try:
    while True:
        if time.monotonic() >= next_heartbeat:
            send_state(2 if clip else 1)
            next_heartbeat = time.monotonic() + 1
        report = ctl.read(8, 10)       # Interrupt input, at most 10 ms of waiting.
        if report:
            requests.append(report[-1])
        event = requests.pop(0) if requests else None
        if event == 0:
            break
        if event == 2 and clip is None:
            final = folder / (datetime.now().strftime("Hitch-%Y%m%d-%H%M%S-%f") + ".wav")
            partial = final.with_suffix(".wav.part")
            with ExitStack() as opening:
                stream = opening.enter_context(sd.RawInputStream(
                    device=device, samplerate=16000, channels=1, dtype="int16",
                    blocksize=800, latency="high"))
                wav = opening.enter_context(wave.open(str(partial), "wb"))
                wav.setparams((1, 2, 16000, 0, "NONE", ""))
                clip = (opening.pop_all(), stream, wav, partial, final)
            send_state(2)
            print("Recording", flush=True)
        elif event == 1 and clip:
            finish()
            send_state(1)
        if clip:
            raw, overflow = clip[1].read(800)  # 50 ms of mono PCM
            clip[2].writeframes(bytes(raw))
            if overflow:
                print("Audio input overflow", file=sys.stderr)
except KeyboardInterrupt:
    pass
finally:
    try:
        finish()
    finally:
        try:
            send_state(0)
        except OSError:
            pass                       # USB may already have disconnected.
        ctl.close()
```

**Acceptance check.** Start and save a short clip with the SBC signals first. Play the WAV and verify it contains speech from the board. Then repeat with “Hey Hitch” and KEY. On 2.0.5, repeat once more using “Hitch stop” to save. Both paths should produce a playable WAV in `recordings/`. If only the signal-driven test works, check the HID read loop and idle heartbeat. Keep transcription in a separate worker so slow inference cannot interrupt heartbeats or audio capture.
