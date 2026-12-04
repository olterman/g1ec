#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Restart test for g1ecd state persistence.

    dbus-run-session -- python3 tests/test_persist.py
"""

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import gi

gi.require_version("GLib", "2.0")
from gi.repository import Gio, GLib

BUS_NAME = "io.github.olterman.g1ec"
OBJECT_PATH = "/io/github/olterman/g1ec"
INTERFACE = "io.github.olterman.g1ec"
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.environ["G1EC_BUS"] = "session"

FAKE = tempfile.mkdtemp(prefix="g1ec-persist-")
STATE = os.path.join(FAKE, "state.json")

for name, value in {
    "name": "g1ec\n",
    "temp1_input": "47000\n",
    "temp2_input": "53000\n",
    "fan1_input": "1600\n",
    "fan2_input": "1700\n",
    "pwm1": "0\n",
    "pwm2": "0\n",
    "pwm1_enable": "0\n",
    "pwm2_enable": "0\n",
    "rgb_backlight": "1\n",
}.items():
    with open(os.path.join(FAKE, name), "w") as stream:
        stream.write(value)

env = dict(os.environ, G1EC_HWMON=FAKE, G1EC_STATE=STATE, G1EC_BUS="session")
bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
proc = subprocess.Popen(
    [sys.executable, os.path.join(REPO, "daemon/g1ecd.py")],
    cwd=REPO, env=env)


def wait_for_name():
    for _ in range(60):
        result = bus.call_sync(
            "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "NameHasOwner",
            GLib.Variant("(s)", (BUS_NAME,)),
            GLib.VariantType.new("(b)"), Gio.DBusCallFlags.NONE, 500, None)
        if result.unpack()[0]:
            return
        time.sleep(0.1)
    raise RuntimeError("g1ecd did not acquire the bus name")


def call(method, params=None, reply=None):
    return bus.call_sync(
        BUS_NAME, OBJECT_PATH, INTERFACE, method, params,
        GLib.VariantType.new(reply) if reply else None,
        Gio.DBusCallFlags.NONE, 2000, None)


def state():
    raw = call("GetState", None, "(a{sv})").unpack()[0]
    return {key: (value.unpack() if isinstance(value, GLib.Variant) else value)
            for key, value in raw.items()}


try:
    wait_for_name()
    call("SetMode", GLib.Variant("(s)", ("smart",)))
    call("SetFanDuty", GLib.Variant("(uu)", (1, 30)))
    call("SetRgb", GLib.Variant("(b)", (False,)))

    with open(STATE) as stream:
        saved = json.load(stream)
    print("saved:", saved)
    assert saved["mode"] == "smart" and saved["manual1"] is True
    assert saved["duty1"] == 30 and saved["rgb"] is False

    proc.send_signal(signal.SIGTERM)
    proc.wait(timeout=5)
    print("first daemon stopped")

    proc = subprocess.Popen(
        [sys.executable, os.path.join(REPO, "daemon/g1ecd.py")],
        cwd=REPO, env=env)
    wait_for_name()
    time.sleep(0.5)
    restored = state()
    print("restored:", restored)
    assert restored["mode"] == "smart", restored
    assert restored["fan1_manual"] is True, restored
    assert restored["fan1_duty"] == 30, restored
    assert restored["rgb"] is False, restored
    print("persistence OK")
finally:
    if proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=5)
    shutil.rmtree(FAKE, ignore_errors=True)
