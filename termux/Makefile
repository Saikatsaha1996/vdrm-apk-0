CC ?= clang
CFLAGS = -O2 -Wall -fPIC $(shell pkg-config --cflags libdrm)
LDFLAGS = $(shell pkg-config --libs libdrm) -lpthread

all: libvdrm.so vdrm_test sim_producer

libvdrm.so: libvdrm.c
	$(CC) $(CFLAGS) -shared -o $@ $< -ldl -lpthread

vdrm_test: vdrm_test.c
	$(CC) -O2 -Wall $(shell pkg-config --cflags libdrm) -o $@ $< $(LDFLAGS)

sim_producer: sim_producer.c
	$(CC) -O2 -Wall -o $@ $<

clean:
	rm -f libvdrm.so vdrm_test sim_producer
