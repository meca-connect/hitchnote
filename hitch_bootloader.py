#!/usr/bin/python3
"""Put an idle Hitchnote microphone into the ESP32-S3 USB ROM downloader."""
import os
from pathlib import Path
import sqlite3
import sys
import time

import hidraw


def enter_download_mode():
    boards = [b for b in hidraw.enumerate(0x303A, 0x8000)
              if b["product_string"] == "Hitch USB Mic"
              and (b.get("usage_page") == 0xFF00 or b.get("interface_number") == 2)]
    if len(boards) != 1:
        raise RuntimeError("Connect one Hitch USB Mic in microphone mode.")
    board = boards[0]
    if board["release_number"] < 0x0205:
        raise RuntimeError("This firmware requires BOOT during reset. Button-free updates start with 2.0.5.")
    hid_name = Path(os.fsdecode(board["path"])).name
    hid_device = (Path("/sys/class/hidraw") / hid_name / "device").resolve(strict=True)
    usb_port = next(parent for parent in hid_device.parents if (parent / "idVendor").is_file())
    config = Path(os.environ.get("MEETING_CONFIG", Path.home() / ".config/meeting-site"))
    with sqlite3.connect((config / "library.db").as_uri() + "?mode=rw", uri=True) as db:
        # Prevent a web or wake start between the idle check and the USB mode change.
        db.execute("BEGIN IMMEDIATE")
        if db.execute("SELECT 1 FROM jobs WHERE state IN ('starting','recording','stopping') LIMIT 1").fetchone():
            raise RuntimeError("Save the active recording before entering download mode.")
        control = hidraw.device()
        control.open_path(board["path"])
        try:
            if control.get_feature_report(0, 2)[-1] != 1:
                raise RuntimeError("Wait until the board is in standby.")
            if control.send_feature_report(bytes((0, 0x42))) != 2:
                raise RuntimeError("The board did not accept the update command.")
        finally:
            control.close()
        until = time.monotonic() + 10
        while time.monotonic() < until:
            for tty in Path("/sys/class/tty").glob("ttyACM*"):
                if usb_port in tty.resolve().parents:
                    try:
                        if ((usb_port / "idVendor").read_text().strip() == "303a"
                                and (usb_port / "idProduct").read_text().strip() == "1001"
                                and (Path("/dev") / tty.name).exists()):
                            return Path("/dev") / tty.name
                    except FileNotFoundError:
                        pass
            time.sleep(0.1)
    raise RuntimeError("The USB downloader did not appear on the microphone’s port.")


if __name__ == "__main__":
    try:
        print(enter_download_mode())
    except (RuntimeError, OSError, sqlite3.Error) as error:
        sys.exit(str(error))
