#!/usr/bin/python3
"""Provision the standalone Hitch over its physical USB connection from the Radxa."""
import argparse
import ctypes as C
from ctypes.util import find_library
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import time

PRIVATE = Path.home() / ".config/hitchnote-esp"
WEB_ACCESS = PRIVATE / "phone-access.txt"


def control(request, data=None):
    lib = C.CDLL(find_library("usb-1.0"))
    ptr = C.c_void_p
    lib.libusb_init.argtypes = [C.POINTER(ptr)]
    lib.libusb_open_device_with_vid_pid.argtypes = [ptr, C.c_uint16, C.c_uint16]
    lib.libusb_open_device_with_vid_pid.restype = ptr
    lib.libusb_close.argtypes = [ptr]
    lib.libusb_exit.argtypes = [ptr]
    lib.libusb_control_transfer.argtypes = [ptr, C.c_uint8, C.c_uint8, C.c_uint16, C.c_uint16,
                                            C.c_void_p, C.c_uint16, C.c_uint]
    ctx = ptr()
    if lib.libusb_init(C.byref(ctx)) != 0:
        raise RuntimeError("USB initialization failed.")
    try:
        handle = lib.libusb_open_device_with_vid_pid(ctx, 0x303a, 0x8000)
        if not handle:
            raise RuntimeError("Cannot open the Hitch USB device.")
        try:
            size = 768 if data is None else len(data)
            buf = C.create_string_buffer(size)
            if data is not None:
                buf.raw = data
            rc = lib.libusb_control_transfer(handle, 0xc0 if data is None else 0x40, request,
                                             0, 0, buf, size, 4000)
            if rc < 0 or (data is not None and rc != size):
                raise RuntimeError(f"Hitch USB request failed ({rc}).")
            return buf.raw[:rc] if data is None else b""
        finally:
            lib.libusb_close(handle)
    finally:
        lib.libusb_exit(ctx)


def station_config():
    name = subprocess.check_output(["nmcli", "-g", "GENERAL.CONNECTION", "device", "show", "wlan0"],
                                   text=True).strip()
    def field(key):
        return subprocess.check_output(["sudo","-n","nmcli","--escape","no","--show-secrets",
                                        "-g",key,"connection","show",name],text=True).rstrip("\n")
    return field("802-11-wireless.ssid"),field("802-11-wireless-security.psk")


def provision():
    PRIVATE.mkdir(mode=0o700,exist_ok=True)
    cert, key = PRIVATE/"device.crt", PRIVATE/"device.key"
    if not (cert.is_file() and key.is_file()):
        subprocess.run(["openssl","req","-x509","-newkey","ec","-pkeyopt","ec_paramgen_curve:P-256",
                        "-nodes","-keyout",str(key),"-out",str(cert),"-days","3650","-subj","/CN=Hitchnote",
                        "-addext","subjectAltName=DNS:hitchnote,DNS:hitchnote.local,IP:192.168.4.1"],
                       check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    access_file=PRIVATE/"device-password"
    if not access_file.exists():
        access_file.write_text(secrets.token_urlsafe(15))
    access=access_file.read_text().strip()
    wifi, psk=station_config()
    saved=json.loads((Path.home()/".config/meeting-site/openrouter-recorder.json").read_text())
    payload=dict(wifi=wifi,psk=psk,key=saved["key"],model=saved["model"],access=access,
                 cert=cert.read_text(),tlskey=key.read_text())
    before=json.loads(control(0x51))
    if before["recording"]:
        raise RuntimeError("Finish the recording before provisioning.")
    data=json.dumps(payload,separators=(",",":")).encode()
    if len(data)>=4096:
        raise RuntimeError("Setup payload exceeds the device capacity.")
    control(0x50,data)
    endpoint=""
    for _ in range(45):
        time.sleep(1)
        try:
            after=json.loads(control(0x51))
            if after.get("ip") and after.get("web")=="Ready":
                endpoint="https://"+after["ip"]
                break
        except (ValueError,RuntimeError):
            pass
    WEB_ACCESS.write_text("HitchNote local recorder\nHome Wi-Fi: "+(endpoint or "pending DHCP")+"\n"
                          "Bookmark: https://hitchnote.local\nPairing: Tap KEY while idle for a six-digit code.\n"
                          "Recorder hotspot: HitchNote\nHotspot URL: https://192.168.4.1\n"
                          "Username: hitch\nDevice and hotspot password: "+access+"\n"
                          "HTTPS certificate: device.crt in the Radxa setup directory.\n")
    print("Provisioned. Home URL:",endpoint or "pending DHCP","; credentials:",WEB_ACCESS)


if __name__=="__main__":
    os.umask(0o077)
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--status",action="store_true")
    args=parser.parse_args()
    if args.status:
        print(control(0x51).decode())
    else:
        provision()
