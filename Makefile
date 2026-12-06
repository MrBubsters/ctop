CC      ?= cc
PREFIX  ?= /usr/local
WARN    := -std=c11 -Wall -Wextra -Wshadow -Wformat=2 -Wno-format-nonliteral
CFLAGS  ?= -Os
SMALL   := -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fstack-protector-strong
LDSMALL := -Wl,--gc-sections -Wl,-z,relro,-z,now -s

all: ktop

ktop: ktop.c
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(SMALL) -o $@ $< $(LDFLAGS) $(LDSMALL) -ldl

# Self-contained binary with the smallest footprint. No NVIDIA support (NVML needs
# the dynamic loader); AMD GPUs still work.
static: ktop-static
ktop-static: ktop.c
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(SMALL) -DNO_NVML -static -o $@ $< $(LDFLAGS) $(LDSMALL)

test: tests/test_ktop.c ktop.c
	@mkdir -p build
	$(CC) $(WARN) -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
		-o build/test_ktop tests/test_ktop.c -ldl
	./build/test_ktop

install: ktop
	install -D -m 755 ktop $(DESTDIR)$(PREFIX)/bin/ktop
	install -D -m 644 ktop.1 $(DESTDIR)$(PREFIX)/share/man/man1/ktop.1

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/ktop $(DESTDIR)$(PREFIX)/share/man/man1/ktop.1

clean:
	rm -rf build ktop ktop-static

.PHONY: all static test install uninstall clean
