# Aalbus initramfs: irtool (C), the mksh /init and the aalbus-mkinitramfs generator.
# Plain POSIX make: works with bmake and with GNU make.

PREFIX  ?= /usr
BINDIR  ?= $(PREFIX)/bin
SBINDIR ?= $(PREFIX)/sbin
DATADIR ?= $(PREFIX)/share/aalbus-initramfs
MANDIR  ?= $(PREFIX)/share/man

CC      ?= cc
CFLAGS  ?= -Os
WARN     = -Wall -Wextra
# irtool goes into the initramfs on its own, so link it statically.
LDSTATIC ?= -static

all: irtool aalbus-mkinitramfs.out

irtool: irtool.c
	$(CC) $(CFLAGS) $(WARN) $(CPPFLAGS) $(LDFLAGS) $(LDSTATIC) -o $@ irtool.c

aalbus-mkinitramfs.out: aalbus-mkinitramfs
	sed 's|@IRDATADIR@|$(DATADIR)|' aalbus-mkinitramfs > $@

install: all
	mkdir -p $(DESTDIR)$(SBINDIR) $(DESTDIR)$(DATADIR)
	cp irtool $(DESTDIR)$(SBINDIR)/irtool
	chmod 755 $(DESTDIR)$(SBINDIR)/irtool
	cp aalbus-mkinitramfs.out $(DESTDIR)$(SBINDIR)/aalbus-mkinitramfs
	chmod 755 $(DESTDIR)$(SBINDIR)/aalbus-mkinitramfs
	cp init mdevd.conf $(DESTDIR)$(DATADIR)/
	chmod 755 $(DESTDIR)$(DATADIR)/init
	chmod 644 $(DESTDIR)$(DATADIR)/mdevd.conf

clean:
	rm -f irtool aalbus-mkinitramfs.out

.PHONY: all install clean
