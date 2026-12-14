PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin

.PHONY: all install test clean

all:
	@printf 'sat-rootfs-ab is a shell tool; nothing to build\n'

install:
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 sat-rootfs-ab $(DESTDIR)$(BINDIR)/sat-rootfs-ab

test:
	tests/run_tests.sh

clean:
	@true
