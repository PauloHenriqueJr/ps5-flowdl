PS5_PAYLOAD_SDK ?= /Users/elmineiro/.gemini/antigravity/scratch/ps5-payload-sdk
LLVM_CONFIG ?= /opt/homebrew/opt/llvm@18/bin/llvm-config
export PS5_PAYLOAD_SDK
export LLVM_CONFIG

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

VERSION := 1.0.0
ELF := FlowDL_v$(VERSION).elf
SHA := $(ELF).sha256

SRCS := src/main.c src/util.c src/engine.c src/server.c
CFLAGS := -O2 -Wall -Wextra -Isrc -D_GNU_SOURCE
LDFLAGS := -lSceNet -lSceSsl -lSceHttp -lSceNotification -lpthread

.PHONY: all clean ui

all: ui $(ELF) $(SHA)

ui: src/web_ui.h

src/web_ui.h: web/index.html tools_gen_ui.py
	python3 tools_gen_ui.py

$(ELF): $(SRCS) src/common.h src/web_ui.h
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

$(SHA): $(ELF)
	shasum -a 256 $(ELF) > $(SHA)

clean:
	rm -f $(ELF) $(SHA) src/web_ui.h
