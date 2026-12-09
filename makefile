CC      = gcc
CFLAGS  = -g -Wall -Wextra -std=gnu17 -D_GNU_SOURCE
LDFLAGS =
LIBS    = -lpthread -lm

# make UI=1  -> build with the microui/SDL2 status window
UI ?= 1

INCLUDES = -I. \
    -I./data_structures/include/ \
    -I./threads/include/ \
    -I./utils/include/ \
    -I./cjson/

SRC := main.c \
       cjson/cJSON.c \
       $(wildcard threads/source/*.c) \
       $(wildcard utils/source/*.c) \
       $(wildcard data_structures/source/*.c)

# make VERBOSE=1 -> log every packet (slow: one stderr write per packet)
# Extra -D flags, e.g. make DEFS=-DWORKER_IDLE_TIMEOUT_SEC=1
CFLAGS += $(DEFS)

ifeq ($(VERBOSE),1)
    CFLAGS += -DSCTR_VERBOSE
endif

ifeq ($(UI),1)
    SRC      += $(wildcard microui/source/*.c) $(wildcard ui/source/*.c)
    INCLUDES += -I./microui/include/ -I./ui/include/
    CFLAGS   += -DSCTR_UI $(shell sdl2-config --cflags)
    LIBS     += $(shell sdl2-config --libs) -lGL
endif

# Our own sources only (no vendored cJSON/microui) for clang-tidy.
LINT_SRC := main.c \
       $(wildcard threads/source/*.c) \
       $(wildcard utils/source/*.c) \
       $(wildcard data_structures/source/*.c)

BUILD_DIR = ./binaries
TARGET    = $(BUILD_DIR)/main.exe

.PHONY: all compile run test itest itest-quick itest-tsan itest-asan tsan asan clean

all: compile

compile:
	mkdir -p $(BUILD_DIR)
	$(CC) $(SRC) $(INCLUDES) $(CFLAGS) $(LDFLAGS) $(LIBS) -o $(TARGET)

# No sudo: ports 5000/8080 are unprivileged and broadcast needs no root.
# make run CONFIG=configs/config_1.json -> per-MCU params from that file.
CONFIG ?= configs/config_1.json
run: compile
	$(TARGET) $(CONFIG) 2> ./text/err.txt

# Sanitizer builds. Run them the same way as `run` and read text/err.txt.
tsan: CFLAGS += -O1 -fsanitize=thread
tsan: LDFLAGS += -fsanitize=thread
tsan: compile

asan: CFLAGS += -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
asan: LDFLAGS += -fsanitize=address,undefined
asan: compile

test:
	@for c in $(LINT_SRC); do \
		echo "Checking $$c..."; \
		clang-tidy $$c -- $(CFLAGS) $(INCLUDES); \
	done

# Integration tests: mock IEDs (module 1b) and mock monitor/actuator
# (modules 3 and 6) talk to a headless relay over real UDP sockets.
# The relay is built separately so the UI build in TARGET is left alone.
ITEST_BIN = $(BUILD_DIR)/relay_itest.exe

# The test build broadcasts its events on loopback only (127.255.255.255),
# so running the suite puts nothing on the LAN.
ITEST_DEFS = DEFS="-DBROADCAST_ADDR='\"127.255.255.255\"'"

itest:
	$(MAKE) compile UI=0 TARGET=$(ITEST_BIN) $(ITEST_DEFS)
	python3 python_code/test_relay.py --binary $(ITEST_BIN)

# Same suite without the slow real-time and stress scenarios.
itest-quick:
	$(MAKE) compile UI=0 TARGET=$(ITEST_BIN) $(ITEST_DEFS)
	python3 python_code/test_relay.py --binary $(ITEST_BIN) --quick

# The suite against sanitizer builds; any sanitizer report fails the test.
# TSan is run with ASLR off: on recent kernels (vm.mmap_rnd_bits = 32) it
# aborts with "unexpected memory mapping" otherwise.
itest-tsan:
	$(MAKE) tsan UI=0 TARGET=$(ITEST_BIN) $(ITEST_DEFS)
	python3 python_code/test_relay.py --binary $(ITEST_BIN) --wrapper "setarch $$(uname -m) -R"

itest-asan:
	$(MAKE) asan UI=0 TARGET=$(ITEST_BIN) $(ITEST_DEFS)
	python3 python_code/test_relay.py --binary $(ITEST_BIN)

clean:
	rm -f $(TARGET) $(ITEST_BIN)
