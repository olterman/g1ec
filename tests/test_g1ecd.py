#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end test for g1ecd + the GTK4 client, using a fake hwmon directory.

Run it under a private session bus:

    dbus-run-session -- python3 tests/test_g1ecd.py

The daemon/client half needs a graphical session for Gtk.init(); the daemon
half runs regardless.
"""

import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import importlib.util

import gi

gi.require_version("GLib", "2.0")
gi.require_version("Gtk", "4.0")
from gi.repository import Gio, GLib, Gtk

BUS_NAME = "io.github.olterman.g1ec"
OBJECT_PATH = "/io/github/olterman/g1ec"
INTERFACE = "io.github.olterman.g1ec"
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.environ["G1EC_BUS"] = "session"


def make_fake(path):
    os.makedirs(path, exist_ok=True)
    files = {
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
    }
    for name, data in files.items():
        with open(os.path.join(path, name), "w") as stream:
            stream.write(data)


def main():
    fake = tempfile.mkdtemp(prefix="g1ec-fake-")
    make_fake(fake)
    state_path = os.path.join(fake, "state.json")
    env = dict(os.environ, G1EC_HWMON=fake, G1EC_STATE=state_path)
    proc = subprocess.Popen(
        [sys.executable, os.path.join(REPO, "daemon/g1ecd.py")],
        cwd=REPO, env=env)
    try:
        def read(name):
            with open(os.path.join(fake, name)) as stream:
                return int(stream.read().strip())

        bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        for _ in range(50):
            result = bus.call_sync(
                "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "NameHasOwner",
                GLib.Variant("(s)", (BUS_NAME,)),
                GLib.VariantType.new("(b)"), Gio.DBusCallFlags.NONE,
                500, None)
            if result.unpack()[0]:
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("g1ecd did not acquire the bus name")

        def call(method, params=None, reply=None):
            return bus.call_sync(
                BUS_NAME, OBJECT_PATH, INTERFACE, method, params,
                GLib.VariantType.new(reply) if reply else None,
                Gio.DBusCallFlags.NONE, 2000, None)

        def state():
            raw = call("GetState", None, "(a{sv})").unpack()[0]
            return {key: (value.unpack()
                          if isinstance(value, GLib.Variant) else value)
                    for key, value in raw.items()}

        current = state()
        assert current["cpu_temp"] == 47 and current["pd_temp"] == 53
        assert current["fan1_rpm"] == 1600 and current["fan2_rpm"] == 1700
        assert current["mode"] == "auto" and current["rgb"] is True
        assert not current["fan1_manual"] and not current["fan2_manual"]
        print("initial state OK")

        call("SetMode", GLib.Variant("(s)", ("boost",)))
        assert state()["mode"] == "boost"
        assert read("pwm1") == 255 and read("pwm2") == 255
        assert read("pwm1_enable") == 1 and read("pwm2_enable") == 1
        print("boost OK")

        call("SetFanDuty", GLib.Variant("(uu)", (1, 25)))
        assert state()["fan1_manual"] and not state()["fan2_manual"]
        assert read("pwm1") == 64
        print("manual 25% OK")

        call("SetMode", GLib.Variant("(s)", ("smart",)))
        assert state()["mode"] == "smart"
        assert 35 <= read("pwm1") <= 45 and 35 <= read("pwm2") <= 45
        assert not state()["fan1_manual"] and not state()["fan2_manual"]
        print("smart curve OK (pwm=%d)" % read("pwm1"))

        call("SetRgb", GLib.Variant("(b)", (False,)))
        assert state()["rgb"] is False and read("rgb_backlight") == 0
        print("rgb off OK")
        call("SetRgb", GLib.Variant("(b)", (True,)))
        assert state()["rgb"] is True and read("rgb_backlight") == 1
        print("rgb on OK")

        call("SetMode", GLib.Variant("(s)", ("auto",)))
        assert read("pwm1_enable") == 0 and read("pwm2_enable") == 0
        print("back to auto OK")

        if os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"):
            Gtk.init()
            spec = importlib.util.spec_from_file_location(
                "g1ec_gui", os.path.join(REPO, "gui/g1ec-gui.py"))
            gui = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(gui)

            # A plain, unregistered Gtk.Application is enough to construct the
            # window; GTK's "must be added after startup" warning is harmless.
            app = Gtk.Application(
                application_id="io.github.olterman.g1ec.test")
            win = gui.G1ecWindow(app)
            win._refresh()
            assert "47" in win.cpu_label.get_text(), win.cpu_label.get_text()
            assert "53" in win.pd_label.get_text(), win.pd_label.get_text()
            assert win.rgb_switch.get_active() is True
            assert win.mode_dropdown.get_selected() == 0
            win.mode_dropdown.set_selected(2)   # user picks Boost
            time.sleep(0.3)
            win._refresh()
            assert state()["mode"] == "boost"
            assert win.mode_dropdown.get_selected() == 2
            print("GUI D-Bus + state OK")
            call("SetMode", GLib.Variant("(s)", ("auto",)))
        else:
            print("GUI client test skipped (no DISPLAY/WAYLAND_DISPLAY)")

        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=5)
        assert read("pwm1_enable") == 0 and read("pwm2_enable") == 0
        print("SIGTERM restore OK")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(fake, ignore_errors=True)


if __name__ == "__main__":
    main()
