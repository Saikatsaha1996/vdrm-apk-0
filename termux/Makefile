
CC = clang
PKG_CONFIG ?= pkg-config

CFLAGS = -O2 -Wall -Wextra -fPIC \
         $(shell $(PKG_CONFIG) --cflags libdrm)

LDFLAGS = $(shell $(PKG_CONFIG) --libs libdrm) -ldl -pthread

THREAD_FLAGS = -pthread

TARGETS = libvdrm.so vdrm_test sim_producer vdrm-daemon

.PHONY: all clean install

all: $(TARGETS)

libvdrm.so: libvdrm.c
	$(CC) $(CFLAGS) -shared -o $@ $< -ldl $(THREAD_FLAGS)

vdrm_test: vdrm_test.c
	$(CC) -O2 -Wall -Wextra \
		$(shell $(PKG_CONFIG) --cflags libdrm) \
		-o $@ $< $(LDFLAGS)

sim_producer: sim_producer.c
	$(CC) -O2 -Wall -Wextra $(THREAD_FLAGS) -o $@ $<

vdrm-daemon: vdrm-daemon.c
	$(CC) -O2 -Wall -Wextra $(THREAD_FLAGS) -o $@ $<

clean:
	rm -f $(TARGETS)

install: all
	install -Dm755 libvdrm.so $(PREFIX)/lib/libvdrm.so
	install -Dm755 vdrm_test $(PREFIX)/bin/vdrm_test
	install -Dm755 sim_producer $(PREFIX)/bin/sim_producer
	install -Dm755 vdrm-daemon $(PREFIX)/bin/vdrm-daemon
