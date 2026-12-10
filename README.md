# Hitchnote

Hitchnote is a standalone voice recorder for the Waveshare ESP32-S3-RLCD-4.2 (non-touch). It records work sessions to a FAT32 microSD card, serves playback over local Wi-Fi, and uses OpenRouter to transcribe and summarize them when internet access is available. Its microphones recognize the recording commands offline.

![The recorder LCD with two reels, an audio trace and an elapsed-time counter](docs/recorder-lcd.png)

## Record a session

With firmware **3.0.2** running and the card inserted, say any start phrase below. Wait for the reels to turn before speaking. Say **Hitch stop** when you’re done.

| Action | Voice | Other controls |
| --- | --- | --- |
| Start | **Hey Hitch**, **Oye Hitch**, or **Hitch start** | Select **Record** in the local web app |
| Save | **Hitch stop** | Tap **KEY** during recording or select **Save** |
| Pair a browser | | Tap **KEY** while idle |
| Show hotspot credentials | | Hold **KEY** while idle |

The two new start phrases use the same recording path as “Hey Hitch.” The onboard English MultiNet7 model uses an explicit pronunciation for Spanish “oye.” The Radxa is optional once the ESP has been provisioned.

## Audio, transcripts and session notes

The ESP stores 16 kHz mono WAV segments under `/HITCH/T0000001/` and subsequent take directories. A segment closes every 30 seconds, including a shorter final segment. The local player serves these segments as one seekable recording. On startup the recorder repairs an interrupted take from the complete samples on the card. The OpenRouter worker saves each transcript beside its audio and resumes pending uploads when internet access and network time are available. An unconfirmed upload has a manual retry in the session view.

Once a saved session has a complete transcript, the recorder asks OpenRouter for the main theme, key points, decisions and next steps in the speakers’ language. It stores the result in the take’s `NOTES.TXT`. Long sessions are summarized in groups. Use **Retry processing** for an interrupted request.

## Connect a phone or computer

Open **https://hitchnote.local** on the recorder’s Wi-Fi network. Tap **KEY** while idle and enter the six-digit code on the page. A code lasts two minutes and pairs one browser. The browser remembers the recorder across restarts. **Forget this browser** revokes its token. The recorder remembers the four most recently paired browsers. Its existing device password also works in the pairing form.

For a new network, hold **KEY** while idle to display the **HitchNote** hotspot password. Join that hotspot and open **https://192.168.4.1**. In **Recorder settings → Wi-Fi**, choose **Find networks** or type an SSID. Wi-Fi setup, WAV playback and file downloads work locally. The small climate display reports the onboard SHTC3 reading.

## Provision a new device from the Radxa

Flash the firmware and speech model first. Connect the idle ESP to the Radxa over USB. The included provisioning script expects NetworkManager on `wlan0`, permission to read the saved Wi-Fi profile with `sudo -n nmcli`, libusb access to the recorder (`303a:8000`), Python 3 and OpenSSL.

From this checkout on the Radxa, run `python3 hitch_setup.py --status` to check USB access. The script reads the existing recorder configuration from `~/.config/meeting-site/openrouter-recorder.json`, using the `key` and `model` fields. The tested transcription model is `elevenlabs/scribe-v2`. Then run `python3 hitch_setup.py` to transfer the Wi-Fi profile, OpenRouter settings, device password and HTTPS identity to the board.

The script saves the URL and password in `~/.config/hitchnote-esp/phone-access.txt` and the device’s public certificate in `device.crt` beside it. Browsers may show a warning for the device’s self-signed certificate. On networks that filter multicast, use the DHCP address from `--status` or join the recorder hotspot.

## USB microphone mode (card absent)

1. Connect the board running the Hitch firmware using a USB data cable.
2. Double-click **Start Hitch.cmd** on the PC that will save the audio and transcript, or follow the [SBC handoff](Hitch-SBC-Handoff.md) for Linux. The timer and stationary reels are visible while idle. The host opens the microphone when the board sends a wake event.
3. Say **Hey Hitch**, **Oye Hitch**, or **Hitch start** and wait for the reels to turn. The timer starts when the host acknowledges recording. The tape between the reels moves with the microphone level.
4. Say **Hitch stop**, press the board's **KEY** button, or press **Enter** in the Windows recorder window. Each recording produces a timestamped WAV and matching text file in the `recordings` folder next to the launcher. The recorder then listens for the next wake phrase. Ctrl+C saves an active recording and exits.

For use with another application, select **Hitch USB Mic** in its audio input settings. The wake phrase controls the Hitch recorder. Other applications can open the microphone independently.

## Rebuild the firmware

From an ESP-IDF 5.4.3 environment, run `idf.py build` in this directory. In Windows PowerShell, set `$env:PYTHONUTF8='1'` first so the ESP-SR model packer can print its build report. The build produces the firmware, partition table and speech model. Flash them together with `idf.py -p COM19 flash`, substituting the bootloader port if it changes. To enter the ROM downloader, hold **BOOT** while reconnecting USB power and release it once the serial port appears. If using a battery, power-cycle the board with BOOT held.

## Set up the recorder on another Windows PC

Use 64-bit Python 3.12. From this folder run:

```powershell
python -m venv .venv
.\.venv\Scripts\python.exe -m pip install vosk==0.3.45 sounddevice==0.5.6 hidapi==0.16.0
```

Extract the English model folder `vosk-model-small-en-us-0.15` alongside `hitch.py` and launch **Start Hitch.cmd**. [Vosk model download](https://alphacephei.com/vosk/models/vosk-model-small-en-us-0.15.zip)

The microphone and display configuration follows the non-touch board schematic and Waveshare's ST7305 example. USB audio uses Espressif's UAC device component. [Waveshare hardware and examples](https://github.com/waveshareteam/ESP32-S3-RLCD-4.2) · [ESP USB audio documentation](https://docs.espressif.com/projects/esp-iot-solution/en/latest/usb/usb_device/usb_device_uac.html)
