CC      ?= cc
PREFIX  ?= /usr/local
WARN    := -std=c11 -Wall -Wextra -Wshadow -Wformat=2 -Wno-format-nonliteral
CFLAGS  ?= -Os
SMALL   := -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fstack-protector-strong
LDSMALL := -Wl,--gc-sections -Wl,-z,relro,-z,now -s

all: ctop

ctop: ctop.c
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(SMALL) -o $@ $< $(LDFLAGS) $(LDSMALL) -ldl

# Self-contained binary with the smallest footprint. No NVIDIA support (NVML needs
# the dynamic loader); AMD GPUs still work.
static: ctop-static
ctop-static: ctop.c
	$(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) $(SMALL) -DNO_NVML -static -o $@ $< $(LDFLAGS) $(LDSMALL)

test: tests/test_ctop.c ctop.c
	@mkdir -p build
	$(CC) $(WARN) -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
		-o build/test_ctop tests/test_ctop.c -ldl
	./build/test_ctop

install: ctop
	install -D -m 755 ctop $(DESTDIR)$(PREFIX)/bin/ctop

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/ctop

clean:
	rm -rf build ctop ctop-static

.PHONY: all static test install uninstall clean
