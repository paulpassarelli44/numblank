# numblank - build, install for the current user, and uninstall.
#
#   make              build
#   make install      copy to ~/.local/bin and start automatically at login
#   make uninstall    remove both again
#
# No root needed.  For a system-wide install: sudo make install PREFIX=/usr/local AUTOSTART=/etc/xdg/autostart

PREFIX    ?= $(HOME)/.local
BINDIR    ?= $(PREFIX)/bin
AUTOSTART ?= $(HOME)/.config/autostart

CFLAGS  ?= -O2
CFLAGS  += -std=c99 -Wall -Wextra
LDFLAGS ?= -s
LDLIBS  = -lX11 -lXext

numblank: numblank.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

install: numblank
	install -D -m 755 numblank $(DESTDIR)$(BINDIR)/numblank
	install -d $(DESTDIR)$(AUTOSTART)
	sed 's|@BINDIR@|$(BINDIR)|' numblank.desktop.in > $(DESTDIR)$(AUTOSTART)/numblank.desktop
	@echo
	@echo "Installed. It starts by itself at your next login."
	@echo "To start it right now without logging out:  setsid -f $(BINDIR)/numblank"

uninstall:
	-pkill -x numblank
	rm -f $(DESTDIR)$(BINDIR)/numblank $(DESTDIR)$(AUTOSTART)/numblank.desktop

clean:
	rm -f numblank

.PHONY: install uninstall clean
