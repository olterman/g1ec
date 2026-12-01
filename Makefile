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

clean:
	rm -f g1ec
	$(MAKE) -C kmod clean

.PHONY: all install uninstall kmod kmod-clean install-kmod uninstall-kmod dkms-install dkms-remove clean
