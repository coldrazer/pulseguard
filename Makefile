# PulseGuard build
#
#   make                 host build (Linux/macOS dev shim)
#   make qnx             QNX 8.0 build, aarch64le (Raspberry Pi 5 / QEMU aarch64)
#   make qnx ARCH=x86_64 QNX 8.0 build, x86_64 (QEMU x86_64 / VMware)
#
# QNX builds need the SDP environment sourced first:  source ~/qnx800/qnxsdp-env.sh

SRC      := src
COMMON   := $(SRC)/pg_platform.c
HDRS     := $(SRC)/pg_common.h $(SRC)/pg_platform.h
BINS     := pg_supervisor pg_core pg_sensor pg_display pg_stress
CFLAGS   ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -std=gnu11
UNAME    := $(shell uname)

ifeq ($(UNAME),Linux)
  HOSTLIBS := -lm -lpthread -lrt
else
  HOSTLIBS := -lm -lpthread
endif

ARCH     ?= aarch64le
QCC      ?= qcc
QCCFLAGS := -Vgcc_nto$(ARCH) -O2 -g -Wall -Wextra -Wno-unused-parameter -std=gnu11 -D_QNX_SOURCE
QNXLIBS  := -lm -lsocket

.PHONY: all host qnx clean run deploy

all: host
host: $(addprefix build/host/,$(BINS))
qnx:  $(addprefix build/qnx-$(ARCH)/,$(BINS))

build/ui_html.h: $(SRC)/ui/index.html scripts/embed_ui.py
	@mkdir -p build
	python3 scripts/embed_ui.py $< $@

build/host/pg_display: build/ui_html.h
build/qnx-$(ARCH)/pg_display: build/ui_html.h

build/host/%: $(SRC)/%.c $(COMMON) $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ibuild -I$(SRC) -o $@ $< $(COMMON) $(HOSTLIBS)

build/qnx-$(ARCH)/%: $(SRC)/%.c $(COMMON) $(HDRS)
	@mkdir -p $(dir $@)
	$(QCC) $(QCCFLAGS) -Ibuild -I$(SRC) -o $@ $< $(COMMON) $(QNXLIBS)

run: host
	./build/host/pg_supervisor --port 8080

# Copy the QNX binaries to a running target (QEMU or Pi) over ssh
TARGET ?= root@qnxpi.local
deploy: qnx
	ssh $(TARGET) mkdir -p /data/pulseguard
	scp build/qnx-$(ARCH)/pg_* qnx/pulseguard.sh $(TARGET):/data/pulseguard/

clean:
	rm -rf build
