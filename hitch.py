"""Record and transcribe when the ESP32 reports a hardware wake event."""
from datetime import datetime
import json
import msvcrt
from pathlib import Path
import time
import wave

import hid
import sounddevice as sd
import vosk

ROOT = Path(__file__).resolve().parent
RATE = 16000


class Recorder:
    def __init__(self, model, folder):
        self.model = model
        self.folder = folder
        self.audio = None
        self.words = None
        self.dictation = None

    def accept(self, data):
        self.audio.writeframes(data)
        if self.dictation.AcceptWaveform(data):
            self.write_text(self.dictation.Result())

    def start(self):
        self.folder.mkdir(parents=True, exist_ok=True)
        stem = datetime.now().strftime("Hitch-%Y%m%d-%H%M%S-%f")
        self.dictation = vosk.KaldiRecognizer(self.model, RATE)
        self.words = (self.folder / (stem + ".txt")).open("x", encoding="utf-8")
        self.audio = wave.open(str(self.folder / (stem + ".wav")), "wb")
        self.audio.setparams((1, 2, RATE, 0, "NONE", ""))
        print(f"Recording {stem}. Press KEY or Enter to save.", flush=True)

    def write_text(self, result):
        text = json.loads(result)["text"].strip()
        if text:
            print(text, flush=True)
            self.words.write(text + "\n")
            self.words.flush()

    def save(self):
        if self.audio is None:
            return
        try:
            self.write_text(self.dictation.FinalResult())
        finally:
            self.audio.close()
            self.words.close()
            self.audio = self.words = self.dictation = None
        print(f"Saved to {self.folder}. The ESP32 is listening.", flush=True)


def microphone():
    for i, dev in enumerate(sd.query_devices()):
        if (dev["max_input_channels"] and "hitch usb mic" in dev["name"].lower()
                and sd.query_hostapis(dev["hostapi"])["name"] == "Windows WASAPI"):
            return i
    raise RuntimeError("Windows did not find the Hitch USB Mic audio input.")


def run():
    vosk.SetLogLevel(-1)
    model = vosk.Model(str(ROOT / "vosk-model-small-en-us-0.15"))
    controls = [d for d in hid.enumerate(0x303a, 0x8000)
                if d["product_string"] == "Hitch USB Mic" and d["usage_page"] == 0xff00]
    if len(controls) != 1:
        raise RuntimeError("Connect one board running the Hitch USB Mic firmware, then start Hitch again.")
    if controls[0]["release_number"] < 0x0200:
        raise RuntimeError("Install the onboard wake detection firmware before starting this recorder.")
    recorder = Recorder(model, ROOT / "recordings")
    control = hid.device()
    control.open_path(controls[0]["path"])
    mic = None
    try:
        control.set_nonblocking(True)
        print('Say "Hey Hitch", "Oye Hitch", or "Hitch start". Wait for RECORDING, then dictate. Ctrl+C exits.', flush=True)
        last_state, heartbeat = None, 0
        while True:
            state = 2 if mic else 1
            if state != last_state or time.monotonic() >= heartbeat:
                control.send_feature_report(bytes([0, state]))
                last_state, heartbeat = state, time.monotonic() + 1
            key = control.read(8)
            event = key[-1] if key else 0
            enter = msvcrt.kbhit() and msvcrt.getwch() == "\r"
            if event == 2 and mic is None:
                mic = sd.RawInputStream(device=microphone(), samplerate=RATE, channels=1, dtype="int16",
                                        blocksize=800, latency="high", extra_settings=sd.WasapiSettings(auto_convert=True))
                mic.start()
                recorder.start()
                continue
            if mic and (event == 1 or enter):
                mic.close()
                mic = None
                recorder.save()
                continue
            if mic:
                data, overflow = mic.read(800)
                if overflow:
                    print("Audio input overran; a short section may be missing.", flush=True)
                recorder.accept(bytes(data))
            else:
                time.sleep(0.02)
    finally:
        try:
            recorder.save()
        finally:
            if mic:
                mic.close()
            try:
                control.send_feature_report(bytes([0, 0]))
            finally:
                control.close()


if __name__ == "__main__":
    try:
        run()
    except KeyboardInterrupt:
        pass
    except (OSError, RuntimeError, sd.PortAudioError) as error:
        raise SystemExit(str(error))
