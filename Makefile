# ============================================================================
# TurfGrid: High-Concurrency Real-Time Territory War System
# Build System (Linux / POSIX Environment)
# ============================================================================

CC       := gcc
AR       := ar
CFLAGS   := -Wall -Wextra -O2 -g -std=c11 -D_GNU_SOURCE -Iinclude
LDFLAGS  := -pthread -lrt

# Auto-detect wide-char ncursesw (for UTF-8 half-block '▀'), fallback to ncurses
NCURSES_CFLAGS := $(shell pkg-config --cflags ncursesw 2>/dev/null || pkg-config --cflags ncurses 2>/dev/null)
NCURSES_LIBS   := $(shell pkg-config --libs ncursesw 2>/dev/null || pkg-config --libs ncurses 2>/dev/null)
ifeq ($(strip $(NCURSES_LIBS)),)
    NCURSES_LIBS := $(shell ldconfig -p 2>/dev/null | grep -q libncursesw && echo -lncursesw || echo -lncurses)
endif

BUILD_DIR := build
LIB_TURF  := $(BUILD_DIR)/libturf.a

LIB_SRCS  := src/lib/net.c src/lib/proto.c src/lib/logger.c
LIB_OBJS  := $(patsubst src/lib/%.c,$(BUILD_DIR)/lib_%.o,$(LIB_SRCS))

SRV_SRCS  := src/server/ipc.c src/server/server.c
SRV_OBJS  := $(patsubst src/server/%.c,$(BUILD_DIR)/srv_%.o,$(SRV_SRCS))

CLI_SRCS  := src/client/ui.c src/client/stress.c src/client/client.c
CLI_OBJS  := $(patsubst src/client/%.c,$(BUILD_DIR)/cli_%.o,$(CLI_SRCS))

TARGETS   := server client

.PHONY: all clean run-server run-client run-stress run-sec-test

all: $(LIB_TURF) $(TARGETS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

# 1. Static Library Encapsulation (libturf.a)
$(BUILD_DIR)/lib_%.o: src/lib/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB_TURF): $(LIB_OBJS)
	$(AR) rcs $@ $^

# 2. Multi-Process Server
$(BUILD_DIR)/srv_%.o: src/server/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

server: $(SRV_OBJS) $(LIB_TURF)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

# 3. Multi-Threaded Client (Ncurses TUI + 20..2000 Thread AI Stress Engine)
$(BUILD_DIR)/cli_%.o: src/client/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(NCURSES_CFLAGS) -c $< -o $@

client: $(CLI_OBJS) $(LIB_TURF)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) $(NCURSES_LIBS)

# Quick Demo Targets
run-server: server
	./server 8888

run-client: client
	./client 127.0.0.1 8888 --name Player1 --team red

run-stress: client
	./client 127.0.0.1 8888 --stress 100 --duration 15

run-sec-test: client
	./client 127.0.0.1 8888 --test-security

clean:
	rm -rf $(BUILD_DIR) $(TARGETS) final_turf_500x500.ppm
