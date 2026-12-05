CC      ?= cc
PREFIX  ?= /usr/local
WARN    := -std=c11 -Wall -Wextra -Wshadow -Wformat=2 -Wno-format-nonliteral
CFLAGS  ?= -Os
SMALL   := -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fstack-protector-strong
LDSMALL := -Wl,--gc-sections -Wl,-z,relro,-z,now -s

all: sysdash

sysdash: sysdash.c
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(SMALL) -o $@ $< $(LDFLAGS) $(LDSMALL) -ldl

# Self-contained binary with the smallest footprint. No NVIDIA support (NVML needs
# the dynamic loader); AMD GPUs still work.
static: sysdash-static
sysdash-static: sysdash.c
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(SMALL) -DNO_NVML -static -o $@ $< $(LDFLAGS) $(LDSMALL)

test: tests/test_sysdash.c sysdash.c
	@mkdir -p build
	$(CC) $(WARN) -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
		-o build/test_sysdash tests/test_sysdash.c -ldl
	./build/test_sysdash

install: sysdash
	install -D -m 755 sysdash $(DESTDIR)$(PREFIX)/bin/sysdash

clean:
	rm -rf build sysdash sysdash-static

.PHONY: all static test install clean
