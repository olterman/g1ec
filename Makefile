CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -Wpedantic
PREFIX  ?= /usr/local

all: g1ec

g1ec: g1ec.c
	$(CC) $(CFLAGS) -o $@ $<

install: g1ec
	install -Dm755 g1ec $(DESTDIR)$(PREFIX)/bin/g1ec
	install -Dm644 g1ec.service $(DESTDIR)/etc/systemd/system/g1ec.service

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/g1ec
	rm -f $(DESTDIR)/etc/systemd/system/g1ec.service

# Kernel hwmon driver (fans, temps, RGB backlight under /sys/class/hwmon).
kmod:
	$(MAKE) -C kmod

kmod-clean:
	$(MAKE) -C kmod clean

install-kmod: kmod
	$(MAKE) -C kmod install
	install -Dm644 kmod/g1ec_hwmon.conf $(DESTDIR)/etc/modules-load.d/g1ec_hwmon.conf

uninstall-kmod:
	rm -f /lib/modules/$(shell uname -r)/updates/g1ec_hwmon.ko*
	rm -f /lib/modules/$(shell uname -r)/extra/g1ec_hwmon.ko*
	rm -f /etc/modules-load.d/g1ec_hwmon.conf
	depmod -A

dkms-install:
	-dkms add ./kmod
	dkms install g1ec-hwmon/0.1.0
	install -Dm644 g1ec_hwmon.conf $(DESTDIR)/etc/modules-load.d/g1ec_hwmon.conf

dkms-remove:
	-dkms remove g1ec-hwmon/0.1.0 --all
	rm -f $(DESTDIR)/etc/modules-load.d/g1ec_hwmon.conf
	depmod -A

# GTK4 GUI + root D-Bus daemon (uses the g1ec_hwmon driver).
install-daemon:
	install -Dm755 daemon/g1ecd.py $(DESTDIR)$(PREFIX)/bin/g1ecd
	install -Dm644 daemon/g1ecd.service $(DESTDIR)/etc/systemd/system/g1ecd.service
	sed -i 's|@PREFIX@|$(PREFIX)|g' $(DESTDIR)/etc/systemd/system/g1ecd.service
	install -Dm644 daemon/io.github.olterman.g1ec.conf $(DESTDIR)/etc/dbus-1/system.d/io.github.olterman.g1ec.conf

install-gui:
	install -Dm755 gui/g1ec-gui.py $(DESTDIR)$(PREFIX)/bin/g1ec-gui
	install -Dm644 gui/io.github.olterman.g1ec.desktop $(DESTDIR)$(PREFIX)/share/applications/io.github.olterman.g1ec.desktop
	sed -i 's|@PREFIX@|$(PREFIX)|g' $(DESTDIR)$(PREFIX)/share/applications/io.github.olterman.g1ec.desktop
	install -Dm644 gui/io.github.olterman.g1ec.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/io.github.olterman.g1ec.svg

install-app: install-daemon install-gui

uninstall-app:
	rm -f $(DESTDIR)$(PREFIX)/bin/g1ecd
	rm -f $(DESTDIR)/etc/systemd/system/g1ecd.service
	rm -f $(DESTDIR)/etc/dbus-1/system.d/io.github.olterman.g1ec.conf
	rm -f $(DESTDIR)$(PREFIX)/bin/g1ec-gui
	rm -f $(DESTDIR)$(PREFIX)/share/applications/io.github.olterman.g1ec.desktop
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/io.github.olterman.g1ec.svg

check:
	python3 -m py_compile daemon/g1ecd.py gui/g1ec-gui.py

clean:
	rm -f g1ec
	$(MAKE) -C kmod clean

.PHONY: all install uninstall kmod kmod-clean install-kmod uninstall-kmod dkms-install dkms-remove install-daemon install-gui install-app uninstall-app check clean
