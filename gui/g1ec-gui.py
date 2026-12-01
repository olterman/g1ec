#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""g1ec-gui - small GTK4 front end for the g1ecd fan/RGB service."""

import os
import sys
import time

import gi

gi.require_version("Gtk", "4.0")
from gi.repository import Gio, GLib, Gtk

BUS_NAME = "io.github.olterman.g1ec"
OBJECT_PATH = "/io/github/olterman/g1ec"
INTERFACE = "io.github.olterman.g1ec"
MODES = ("auto", "smart", "boost")
MODE_LABELS = ("Auto", "Smart", "Boost")
BUS_TYPE = (Gio.BusType.SESSION if os.environ.get("G1EC_BUS") == "session"
            else Gio.BusType.SYSTEM)


def value_of(variant, default=None):
    if variant is None:
        return default
    if isinstance(variant, GLib.Variant):
        return variant.unpack()
    return variant


class G1ecWindow(Gtk.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="G1 Fan Control")
        self.set_default_size(500, 440)
        self._connected = False
        self._updating = False
        self._debounce = [None, None]
        self._last_user = [0.0, 0.0]
        self._fans = []
        try:
            self._bus = Gio.bus_get_sync(BUS_TYPE, None)
        except GLib.Error:
            self._bus = None
        self._build()
        self._connect()
        GLib.timeout_add_seconds(1, self._refresh)

    # ---- widget tree ---------------------------------------------------
    def _build(self):
        header = Gtk.HeaderBar()
        header.set_title_widget(Gtk.Label(label="G1 Fan Control"))
        self.set_titlebar(header)

        root = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=14)
        for side in ("top", "bottom", "start", "end"):
            getattr(root, f"set_margin_{side}")(18)
        self.set_child(root)

        summary = Gtk.Box(spacing=28)
        self.cpu_label = Gtk.Label(label="CPU -- °C", xalign=0)
        self.pd_label = Gtk.Label(label="PD -- °C", xalign=0)
        self.cpu_label.set_markup("<b>CPU -- °C</b>")
        self.pd_label.set_markup("<b>PD -- °C</b>")
        summary.append(self.cpu_label)
        summary.append(self.pd_label)
        root.append(summary)

        mode_row = Gtk.Box(spacing=10)
        mode_row.append(Gtk.Label(label="Mode", xalign=0))
        self.mode_dropdown = Gtk.DropDown.new_from_strings(list(MODE_LABELS))
        self.mode_dropdown.set_hexpand(True)
        self.mode_dropdown.connect("notify::selected", self._on_mode_changed)
        mode_row.append(self.mode_dropdown)
        root.append(mode_row)

        for fan, title in ((1, "Intake"), (2, "Radiator")):
            root.append(self._fan_row(fan, title))

        rgb_row = Gtk.Box(spacing=10)
        rgb_row.append(Gtk.Label(label="Case lighting", xalign=0))
        self.rgb_switch = Gtk.Switch()
        self.rgb_switch.set_halign(Gtk.Align.END)
        self.rgb_switch.set_hexpand(True)
        self.rgb_switch.connect("notify::active", self._on_rgb_changed)
        rgb_row.append(self.rgb_switch)
        root.append(rgb_row)

        self.status = Gtk.Label(label="Connecting to g1ecd…", xalign=0)
        self.status.add_css_class("dim-label")
        root.append(self.status)

    def _fan_row(self, fan, title):
        frame = Gtk.Frame()
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        box.set_margin_top(10)
        box.set_margin_bottom(10)
        box.set_margin_start(12)
        box.set_margin_end(12)

        top = Gtk.Box(spacing=8)
        name = Gtk.Label(xalign=0)
        name.set_markup(f"<b>{title}</b>")
        rpm = Gtk.Label(label="-- RPM", xalign=1)
        rpm.set_hexpand(True)
        manual = Gtk.CheckButton(label="Manual")
        manual.connect("toggled", self._on_manual_toggled, fan)
        top.append(name)
        top.append(rpm)
        top.append(manual)

        slider = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 1, 100, 1)
        slider.set_digits(0)
        slider.set_draw_value(True)
        slider.set_value_pos(Gtk.PositionType.RIGHT)
        slider.set_sensitive(False)
        slider.connect("value-changed", self._on_slider_changed, fan)

        box.append(top)
        box.append(slider)
        frame.set_child(box)
        self._fans.append({"rpm": rpm, "manual": manual, "slider": slider})
        return frame

    # ---- user actions --------------------------------------------------
    def _cancel_debounce(self, fan):
        source = self._debounce[fan - 1]
        if source is not None:
            GLib.source_remove(source)
            self._debounce[fan - 1] = None

    def _on_manual_toggled(self, button, fan):
        if self._updating:
            return
        self._cancel_debounce(fan)
        widget = self._fans[fan - 1]
        active = button.get_active()
        widget["slider"].set_sensitive(active)
        if not active:
            self._call("SetFanAuto", GLib.Variant("(u)", (fan,)))
            return

        duty = int(widget["slider"].get_value())
        if duty <= 1:
            duty = 50
            self._updating = True
            widget["slider"].set_value(duty)
            self._updating = False
        self._call("SetFanDuty", GLib.Variant("(uu)", (fan, duty)))

    def _on_slider_changed(self, scale, fan):
        if self._updating:
            return
        if not self._fans[fan - 1]["manual"].get_active():
            return
        self._last_user[fan - 1] = time.monotonic()
        self._cancel_debounce(fan)
        self._debounce[fan - 1] = GLib.timeout_add(150, self._apply_fan, fan)

    def _apply_fan(self, fan):
        self._debounce[fan - 1] = None
        widget = self._fans[fan - 1]
        if not widget["manual"].get_active():
            return False
        duty = max(1, int(widget["slider"].get_value()))
        self._call("SetFanDuty", GLib.Variant("(uu)", (fan, duty)))
        return False

    def _on_mode_changed(self, dropdown, _pspec):
        if self._updating:
            return
        index = dropdown.get_selected()
        if 0 <= index < len(MODES):
            self._call("SetMode", GLib.Variant("(s)", (MODES[index],)))

    def _on_rgb_changed(self, switch, _pspec):
        if self._updating:
            return
        self._call("SetRgb", GLib.Variant("(b)", (switch.get_active(),)))

    # ---- D-Bus ---------------------------------------------------------
    def _connect(self):
        if self._bus is None:
            self.status.set_text("System D-Bus is not available")
            self._connected = False
            return
        try:
            result = self._bus.call_sync(
                "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "NameHasOwner",
                GLib.Variant("(s)", (BUS_NAME,)),
                GLib.VariantType.new("(b)"), Gio.DBusCallFlags.NONE,
                1000, None)
            self._connected = bool(result.unpack()[0])
            if not self._connected:
                self.status.set_text("g1ecd is not running")
        except GLib.Error as exc:
            self._connected = False
            self.status.set_text(f"D-Bus error: {exc.message}")

    def _call(self, method, parameters):
        if not self._connected:
            self.status.set_text("g1ecd is not running")
            return
        try:
            self._bus.call_sync(
                BUS_NAME, OBJECT_PATH, INTERFACE, method, parameters,
                None, Gio.DBusCallFlags.NONE, 2000, None)
        except GLib.Error as exc:
            self.status.set_text(f"{method} failed: {exc.message}")

    def _refresh(self):
        if not self._connected:
            self._connect()
        if not self._connected:
            return True
        try:
            result = self._bus.call_sync(
                BUS_NAME, OBJECT_PATH, INTERFACE, "GetState", None,
                GLib.VariantType.new("(a{sv})"), Gio.DBusCallFlags.NONE,
                1500, None)
            (state,) = result.unpack()
            self.status.set_text("Connected to g1ecd")
            self._apply_state(state)
        except GLib.Error as exc:
            self._connected = False
            self.status.set_text(f"g1ecd: {exc.message}")
        return True

    def _apply_state(self, state):
        self._updating = True
        try:
            cpu = value_of(state.get("cpu_temp"), 0)
            pd = value_of(state.get("pd_temp"), 0)
            mode = value_of(state.get("mode"), "auto")
            failsafe = bool(value_of(state.get("failsafe"), False))
            self.cpu_label.set_markup(f"<b>CPU {cpu} °C</b>")
            self.pd_label.set_markup(f"<b>PD {pd} °C</b>")
            self.mode_dropdown.set_selected(
                MODES.index(mode) if mode in MODES else 0)
            self.rgb_switch.set_active(
                bool(value_of(state.get("rgb"), False)))

            boost = mode == "boost"
            for fan in (1, 2):
                widget = self._fans[fan - 1]
                rpm = value_of(state.get(f"fan{fan}_rpm"), 0)
                manual = bool(value_of(state.get(f"fan{fan}_manual"), False))
                duty = int(value_of(state.get(f"fan{fan}_duty"), 0))

                if manual:
                    suffix = f" · manual {max(1, duty)}%"
                elif mode == "smart":
                    suffix = f" · smart {duty}%"
                elif mode == "boost":
                    suffix = " · boost 100%"
                else:
                    suffix = " · auto"
                widget["rpm"].set_text(f"{rpm} RPM{suffix}")
                widget["manual"].set_active(manual)
                widget["manual"].set_sensitive(not boost and not failsafe)
                widget["slider"].set_sensitive(
                    manual and not boost and not failsafe)
                if time.monotonic() - self._last_user[fan - 1] > 2.0:
                    widget["slider"].set_value(max(1, duty) if manual else 1)

            if failsafe:
                self.status.set_text("Thermal failsafe: both fans at 100%")
        finally:
            self._updating = False


class G1ecApp(Gtk.Application):
    def __init__(self):
        super().__init__(application_id="io.github.olterman.g1ec")

    def do_activate(self):
        window = self.props.active_window
        if window is None:
            window = G1ecWindow(self)
        window.present()


def main():
    return G1ecApp().run(sys.argv)


if __name__ == "__main__":
    sys.exit(main())
