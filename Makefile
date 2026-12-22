# SPDX-License-Identifier: GPL-2.0-or-later
PREFIX  ?= /usr/local
LIBDIR  ?= $(PREFIX)/lib/barrot-proxy
UNITDIR ?= /etc/systemd/system
UDEVDIR ?= /etc/udev/rules.d
CFLAGS  ?= -O2 -Wall -Wextra

barrot-proxy: src/barrot-proxy.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $<

check:
	$(CC) -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
		-fno-sanitize-recover=all -o test-barrot-proxy tests/test-barrot-proxy.c
	./test-barrot-proxy
	rm test-barrot-proxy

install: barrot-proxy
	install -D -m 0755 barrot-proxy $(DESTDIR)$(LIBDIR)/barrot-proxy
	install -d $(DESTDIR)$(UNITDIR)
	sed 's|@LIBDIR@|$(LIBDIR)|' systemd/barrot-proxy.service.in \
		> $(DESTDIR)$(UNITDIR)/barrot-proxy.service
	chmod 0644 $(DESTDIR)$(UNITDIR)/barrot-proxy.service
	install -D -m 0644 udev/70-barrot-proxy.rules \
		$(DESTDIR)$(UDEVDIR)/70-barrot-proxy.rules
	if [ -z "$(DESTDIR)" ]; then systemctl daemon-reload && udevadm control --reload; fi

uninstall:
	if [ -z "$(DESTDIR)" ]; then systemctl stop barrot-proxy || true; fi
	rm -f $(DESTDIR)$(LIBDIR)/barrot-proxy $(DESTDIR)$(UNITDIR)/barrot-proxy.service \
		$(DESTDIR)$(UDEVDIR)/70-barrot-proxy.rules
	if [ -d $(DESTDIR)$(LIBDIR) ]; then rmdir $(DESTDIR)$(LIBDIR); fi
	if [ -z "$(DESTDIR)" ]; then systemctl daemon-reload && udevadm control --reload; fi

clean:
	rm -f barrot-proxy test-barrot-proxy

.PHONY: check install uninstall clean
