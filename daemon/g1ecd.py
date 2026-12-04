#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""g1ecd - privileged fan/RGB service for the TECNO MEGA MINI GAMING G1.

The GUI (or anything else in the wheel/gamemode group) talks to this service
over the system bus. It is the only process that writes the g1ec_hwmon sysfs
files, so the GUI can run unprivileged. Requires the g1ec_hwmon kernel module.
"""

import argparse
import glob
import grp
import json
import os
import pwd
import signal
import sys

from gi.repository import Gio, GLib

try:
    from gi.repository import GLibUnix
except ImportError:  # older PyGObject
    GLibUnix = None

BUS_NAME = "io.github.olterman.g1ec"
OBJECT_PATH = "/io/github/olterman/g1ec"
INTERFACE = "io.github.olterman.g1ec"
ALLOWED_GROUPS = {"wheel", "gamemode"}
DEFAULT_STATE_PATH = "/var/lib/g1ec/state.json"

# Development/testing escape hatch: G1EC_BUS=session talks on the session bus,
# G1EC_HWMON=/path points at a fake or alternate hwmon directory,
# G1EC_STATE=/path points at a fake or alternate state file.
BUS_TYPE = (Gio.BusType.SESSION if os.environ.get("G1EC_BUS") == "session"
            else Gio.BusType.SYSTEM)

INTROSPECTION_XML = """
<node>
  <interface name="io.github.olterman.g1ec">
    <method name="GetState">
      <arg type="a{sv}" direction="out"/>
    </method>
    <method name="SetFanDuty">
      <arg type="u" direction="in"/>
      <arg type="u" direction="in"/>
    </method>
    <method name="SetFanAuto">
      <arg type="u" direction="in"/>
    </method>
    <method name="SetMode">
      <arg type="s" direction="in"/>
    </method>
    <method name="SetRgb">
      <arg type="b" direction="in"/>
    </method>
    <signal name="StateChanged">
      <arg type="a{sv}"/>
    </signal>
  </interface>
</node>
"""

# Same curves as g1ec.c / AutoFanController.cs.
CPU_CURVE = ((60, 10), (75, 40), (85, 70), (95, 100))
PD_CURVE = ((50, 10), (65, 40), (75, 70), (85, 100))


def find_hwmon():
    override = os.environ.get("G1EC_HWMON")
    if override:
        return override
    for name_path in glob.glob("/sys/class/hwmon/hwmon*/name"):
        try:
            with open(name_path, encoding="ascii") as stream:
                if stream.read().strip() == "g1ec":
                    return os.path.dirname(name_path)
        except OSError:
            continue
    return None


def read_int(path, default=0):
    try:
        with open(path, encoding="ascii") as stream:
            return int(stream.read().strip())
    except (OSError, ValueError):
        return default


def write_int(path, value):
    with open(path, "w", encoding="ascii") as stream:
        stream.write(str(int(value)))


def interpolate(curve, temp):
    if temp <= curve[0][0]:
        return curve[0][1]
    if temp >= curve[-1][0]:
        return curve[-1][1]
    for (t0, d0), (t1, d1) in zip(curve, curve[1:]):
        if t0 <= temp <= t1:
            fraction = (temp - t0) / (t1 - t0)
            return int(round(d0 + fraction * (d1 - d0)))
    return curve[-1][1]


def restore_auto():
    hwmon = find_hwmon()
    if not hwmon:
        return
    for fan in (1, 2):
        try:
            write_int(os.path.join(hwmon, f"pwm{fan}_enable"), 0)
        except OSError:
            pass


class G1ecDaemon:
    def __init__(self):
        self.hwmon = find_hwmon()
        if not self.hwmon:
            raise RuntimeError("g1ec hwmon device not found; load g1ec_hwmon")

        self.mode = "auto"
        self.manual = [False, False]
        self.saved_duty = [50, 50]
        self.saved_rgb = None
        self.last_applied = [10, 10]
        self.failsafe = False
        self.connection = None
        self.iface = None
        self.loop = GLib.MainLoop()
        self.state_path = os.environ.get("G1EC_STATE") or DEFAULT_STATE_PATH

        self._load_state()
        self._apply_saved_state()

        GLib.timeout_add_seconds(2, self._tick)
        for signum in (signal.SIGINT, signal.SIGTERM):
            if GLibUnix is not None:
                GLibUnix.signal_add(GLib.PRIORITY_DEFAULT, signum,
                                    self._on_signal)
            else:
                GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signum,
                                     self._on_signal)

    # ---- sysfs ---------------------------------------------------------
    def _path(self, name):
        return os.path.join(self.hwmon, name)

    def _read(self, name, default=0):
        return read_int(self._path(name), default)

    def _write(self, name, value):
        write_int(self._path(name), value)

    def _write_fan(self, fan, duty):
        duty = max(0, min(100, int(duty)))
        self._write(f"pwm{fan}_enable", 1)
        self._write(f"pwm{fan}", int(round(duty * 255 / 100)))

    def _set_auto(self, fan):
        self._write(f"pwm{fan}_enable", 0)

    def _load_state(self):
        try:
            with open(self.state_path, encoding="ascii") as stream:
                data = json.load(stream)
        except (OSError, ValueError, TypeError):
            return
        if not isinstance(data, dict):
            return

        mode = data.get("mode")
        if mode in ("auto", "smart", "boost"):
            self.mode = mode
        for index, key in enumerate(("manual1", "manual2")):
            self.manual[index] = bool(data.get(key, False))
        for index, key in enumerate(("duty1", "duty2")):
            try:
                duty = int(data.get(key, 50))
            except (TypeError, ValueError):
                duty = 50
            self.saved_duty[index] = max(1, min(100, duty))
        rgb = data.get("rgb")
        if isinstance(rgb, bool):
            self.saved_rgb = rgb

    def _apply_saved_state(self):
        for fan in (1, 2):
            if self.manual[fan - 1]:
                self._write_fan(fan, self.saved_duty[fan - 1])

        if self.mode == "auto":
            for fan in (1, 2):
                if not self.manual[fan - 1]:
                    self._set_auto(fan)
        elif self.mode == "boost":
            for fan in (1, 2):
                if not self.manual[fan - 1]:
                    self._write_fan(fan, 100)
        else:
            self.last_applied = [10, 10]
            self._smart_apply(force=True)

        if self.saved_rgb is not None:
            self._write("rgb_backlight", 1 if self.saved_rgb else 0)

    def save_state(self):
        data = {
            "mode": self.mode,
            "manual1": self.manual[0],
            "manual2": self.manual[1],
            "duty1": self._duty(1) if self.manual[0] else 0,
            "duty2": self._duty(2) if self.manual[1] else 0,
            "rgb": bool(self._read("rgb_backlight")),
        }
        directory = os.path.dirname(self.state_path)
        try:
            if directory:
                os.makedirs(directory, exist_ok=True)
            temporary = self.state_path + ".tmp"
            with open(temporary, "w", encoding="ascii") as stream:
                json.dump(data, stream)
            os.chmod(temporary, 0o600)
            os.replace(temporary, self.state_path)
        except OSError as exc:
            print(f"g1ecd: could not save state: {exc}", file=sys.stderr)

    def _critical(self):
        return (self._read("temp1_input") // 1000 >= 95 or
                self._read("temp2_input") // 1000 >= 85)

    # ---- state / actions ----------------------------------------------
    def _duty(self, fan):
        if not self._read(f"pwm{fan}_enable"):
            return 0
        return int(round(self._read(f"pwm{fan}") * 100 / 255))

    def get_state(self):
        return {
            "cpu_temp": GLib.Variant("i", self._read("temp1_input") // 1000),
            "pd_temp": GLib.Variant("i", self._read("temp2_input") // 1000),
            "fan1_rpm": GLib.Variant("i", self._read("fan1_input")),
            "fan2_rpm": GLib.Variant("i", self._read("fan2_input")),
            "fan1_duty": GLib.Variant("i", self._duty(1)),
            "fan2_duty": GLib.Variant("i", self._duty(2)),
            "fan1_manual": GLib.Variant("b", self.manual[0]),
            "fan2_manual": GLib.Variant("b", self.manual[1]),
            "mode": GLib.Variant("s", self.mode),
            "rgb": GLib.Variant("b", bool(self._read("rgb_backlight"))),
            "failsafe": GLib.Variant("b", self.failsafe),
        }

    def set_fan_duty(self, fan, duty):
        if fan not in (1, 2):
            raise ValueError("fan must be 1 or 2")
        duty = max(0, min(100, int(duty)))
        if self.failsafe or self._critical():
            duty = 100
        self._write_fan(fan, duty)
        self.manual[fan - 1] = True
        self.save_state()

    def set_fan_auto(self, fan):
        if fan not in (1, 2):
            raise ValueError("fan must be 1 or 2")
        self.manual[fan - 1] = False
        if self.mode == "auto":
            self._set_auto(fan)
        elif self.mode == "boost":
            self._write_fan(fan, 100)
        else:
            self.last_applied[fan - 1] = -1
            self._smart_apply()
        self.save_state()

    def set_mode(self, mode):
        if mode not in ("auto", "smart", "boost"):
            raise ValueError("mode must be auto, smart or boost")
        self.mode = mode
        self.manual = [False, False]
        self.failsafe = False
        if mode == "auto":
            self._set_auto(1)
            self._set_auto(2)
        elif mode == "boost":
            self._write_fan(1, 100)
            self._write_fan(2, 100)
        else:
            self.last_applied = [10, 10]
            self._smart_apply(force=True)
        self.save_state()

    def set_rgb(self, on):
        self._write("rgb_backlight", 1 if on else 0)
        self.save_state()

    # ---- smart curve ---------------------------------------------------
    def _smart_apply(self, force=False):
        cpu = self._read("temp1_input") // 1000
        pd = self._read("temp2_input") // 1000
        target = max(interpolate(CPU_CURVE, cpu), interpolate(PD_CURVE, pd))
        if cpu >= 95 or pd >= 85:
            target = 100

        for fan in (1, 2):
            if self.manual[fan - 1]:
                continue
            previous = self.last_applied[fan - 1]
            if force or target >= previous:
                nxt = target
            else:
                nxt = max(target, previous - 5)
            if force or nxt != previous:
                self._write_fan(fan, nxt)
                self.last_applied[fan - 1] = nxt

    def _tick(self):
        try:
            if self._critical():
                if not self.failsafe:
                    self.failsafe = True
                    self.manual = [False, False]
                self._write_fan(1, 100)
                self._write_fan(2, 100)
            elif self.failsafe:
                self.failsafe = False
                self.set_mode(self.mode)
            elif self.mode == "smart":
                self._smart_apply()
            elif self.mode == "boost":
                self._write_fan(1, 100)
                self._write_fan(2, 100)
            self._emit()
        except OSError as exc:
            print(f"g1ecd: {exc}", file=sys.stderr)
        return True

    # ---- D-Bus ---------------------------------------------------------
    def _emit(self):
        if self.connection is not None:
            self.connection.emit_signal(
                None, OBJECT_PATH, INTERFACE, "StateChanged",
                GLib.Variant("(a{sv})", (self.get_state(),)))

    def _caller_allowed(self, connection, sender):
        if not sender:
            return False
        try:
            reply = connection.call_sync(
                "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "GetConnectionUnixUser",
                GLib.Variant("(s)", (sender,)),
                GLib.VariantType.new("(u)"), Gio.DBusCallFlags.NONE,
                1000, None)
            uid = reply.unpack()[0]
        except GLib.Error:
            return False

        if uid == 0:
            return True
        try:
            user = pwd.getpwuid(uid)
            gids = os.getgrouplist(user.pw_name, user.pw_gid)
            names = {grp.getgrgid(gid).gr_name for gid in gids}
        except KeyError:
            return False
        return bool(names & ALLOWED_GROUPS)

    def _on_method_call(self, connection, sender, path, iface_name,
                        method_name, parameters, invocation):
        if not self._caller_allowed(connection, sender):
            invocation.return_dbus_error(
                "org.freedesktop.DBus.Error.AccessDenied",
                "not in the wheel or gamemode group")
            return

        try:
            if method_name == "GetState":
                invocation.return_value(
                    GLib.Variant("(a{sv})", (self.get_state(),)))
            elif method_name == "SetFanDuty":
                fan, duty = parameters.unpack()
                self.set_fan_duty(fan, duty)
                self._emit()
                invocation.return_value(None)
            elif method_name == "SetFanAuto":
                (fan,) = parameters.unpack()
                self.set_fan_auto(fan)
                self._emit()
                invocation.return_value(None)
            elif method_name == "SetMode":
                (mode,) = parameters.unpack()
                self.set_mode(mode)
                self._emit()
                invocation.return_value(None)
            elif method_name == "SetRgb":
                (on,) = parameters.unpack()
                self.set_rgb(on)
                self._emit()
                invocation.return_value(None)
            else:
                invocation.return_dbus_error(
                    "org.freedesktop.DBus.Error.UnknownMethod",
                    f"unknown method {method_name}")
        except (OSError, ValueError) as exc:
            invocation.return_dbus_error(
                "io.github.olterman.g1ec.Error", str(exc))

    def _on_bus_acquired(self, connection, name):
        self.connection = connection
        node = Gio.DBusNodeInfo.new_for_xml(INTROSPECTION_XML)
        self.iface = node.interfaces[0]
        connection.register_object(
            OBJECT_PATH, self.iface, self._on_method_call, None, None)

    def _on_name_lost(self, connection, name):
        print(f"g1ecd: could not own {name} on the system bus",
              file=sys.stderr)
        self.loop.quit()

    def _on_signal(self):
        self.shutdown()
        return False

    def shutdown(self):
        try:
            restore_auto()
        finally:
            self.loop.quit()

    def run(self):
        Gio.bus_own_name(
            BUS_TYPE, BUS_NAME, Gio.BusNameOwnerFlags.NONE,
            self._on_bus_acquired, None, self._on_name_lost)
        self.loop.run()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--restore", action="store_true",
                        help="return both fans to the board curve and exit")
    args = parser.parse_args()

    if args.restore:
        restore_auto()
        return 0

    try:
        daemon = G1ecDaemon()
    except RuntimeError as exc:
        print(f"g1ecd: {exc}", file=sys.stderr)
        return 1
    daemon.run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
