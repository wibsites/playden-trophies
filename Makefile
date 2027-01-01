# Playden Trophies - Native PS5 ELF & Linux Unit Test Build System
# Strict Pure C11 (zero C++, zero libcxx, zero FFmpeg/libpng cross-compilation).

SHELL    := bash
PYTHON   ?= python3
HOST_CC  ?= clang
BUILD_DIR := build
PS5_OBJ_DIR := $(BUILD_DIR)/ps5
HOST_OBJ_DIR := $(BUILD_DIR)/host
TEST_BIN_DIR := tests/bin

ELF := playden-trophies.elf

# Embedded asset outputs generated from web/ and assets/
EMBEDDED_H := include/embedded_assets.h
EMBEDDED_C := src/embedded_assets.c

# Project Pure C sources (populated across Gates 2-4)
APP_SRCS := \
	src/config.c \
	src/logger.c \
	src/db.c \
	src/scanner.c \
	src/archiver.c \
	src/watcher.c \
	src/notify.c \
	src/media_tile.c \
	src/capture_avcap.c \
	src/steam_schema.c \
	src/web_server.c \
	src/main.c

# Single-file vendored C dependencies
THIRD_PARTY_SRCS := \
	third_party/sqlite3.c \
	third_party/cJSON.c \
	third_party/miniz.c

# SQLite compile flags tailored for safe embedded POSIX/PS5 operation
SQLITE_DEFS := \
	-DSQLITE_THREADSAFE=1 \
	-DSQLITE_OMIT_LOAD_EXTENSION \
	-DSQLITE_TEMP_STORE=3 \
	-DSQLITE_DQS=0 \
	-DSQLITE_DEFAULT_MEMSTATUS=0

COMMON_INCLUDES := -Iinclude -isystem third_party
APP_WARN_FLAGS  := -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter
TP_WARN_FLAGS   := -std=c11 -w

# =========================================================================
# Asset Generation (WAV chime, 512x512 icon, C asset bundle)
# =========================================================================
.PHONY: assets
assets: assets/trophy.wav assets/icon0.png $(EMBEDDED_H) $(EMBEDDED_C)

assets/trophy.wav: scripts/gen_trophy_wav.py
	$(PYTHON) scripts/gen_trophy_wav.py -o $@

assets/icon0.png: scripts/gen_icon.py
	$(PYTHON) scripts/gen_icon.py -o $@

WEB_INPUTS := $(wildcard web/*)
$(EMBEDDED_H) $(EMBEDDED_C): scripts/gen_web_assets.py assets/param.json assets/icon0.png assets/trophy.wav $(WEB_INPUTS)
	$(PYTHON) scripts/gen_web_assets.py \
		--web-dir web \
		--assets-dir assets \
		--header $(EMBEDDED_H) \
		--source $(EMBEDDED_C)

# =========================================================================
# PS5 Payload Target (requires PS5_PAYLOAD_SDK built with clang-18 / lld-18)
# =========================================================================
PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
LLVM_CONFIG ?= $(shell command -v llvm-config-18 2>/dev/null || echo /usr/bin/llvm-config-18)
export LLVM_CONFIG
PS5_CC    := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
PS5_STRIP := $(PS5_PAYLOAD_SDK)/bin/prospero-strip

PS5_CFLAGS_BASE := -O2 -ffunction-sections -fdata-sections $(COMMON_INCLUDES) \
                   -DPLAYDEN_PLATFORM_PS5=1 -D_BSD_SOURCE -D_DEFAULT_SOURCE
PS5_LDFLAGS     := -Wl,--gc-sections
# Keep DT_NEEDED strictly minimal (only prospero-clang defaults: libkernel_web,
# libSceLibcInternal, libSceNet). NEVER link AppInstUtil/Avcap2/ResourceArbitrator/Ipmi/
# UserService/NetCtl statically — optional SPRXs are loaded at runtime only.
PS5_LIBS        :=

ELF_DEBUG := playden-trophies-debug.elf

PS5_APP_OBJS := $(patsubst %.c,$(PS5_OBJ_DIR)/%.o,$(APP_SRCS) $(EMBEDDED_C))
PS5_TP_OBJS  := $(patsubst %.c,$(PS5_OBJ_DIR)/%.o,$(THIRD_PARTY_SRCS))

.PHONY: all ps5
all: ps5

ps5: assets $(ELF)

$(PS5_OBJ_DIR)/src/%.o: src/%.c $(EMBEDDED_H)
	@mkdir -p $(dir $@)
	$(PS5_CC) $(PS5_CFLAGS_BASE) $(APP_WARN_FLAGS) -c $< -o $@

$(PS5_OBJ_DIR)/third_party/%.o: third_party/%.c
	@mkdir -p $(dir $@)
	$(PS5_CC) $(PS5_CFLAGS_BASE) $(TP_WARN_FLAGS) $(SQLITE_DEFS) -c $< -o $@

# Keep unstripped ELF (with .symtab and .comment intact for FW 14.23 verification)
# and also emit playden-trophies-debug.elf alongside playden-trophies.elf.
$(ELF): $(PS5_APP_OBJS) $(PS5_TP_OBJS)
	$(PS5_CC) $(PS5_LDFLAGS) -o $@ $^ $(PS5_LIBS)
	cp -f $@ $(ELF_DEBUG)

# =========================================================================
# Linux Host Unit Tests (runs in CI and local development)
# =========================================================================
HOST_CFLAGS_BASE := -O1 -g $(COMMON_INCLUDES) \
                    -DPLAYDEN_PLATFORM_HOST=1 -D_GNU_SOURCE -D_DEFAULT_SOURCE
HOST_LIBS        := -lpthread -lm -ldl

HOST_TP_OBJS := $(patsubst %.c,$(HOST_OBJ_DIR)/%.o,$(THIRD_PARTY_SRCS))

$(HOST_OBJ_DIR)/third_party/%.o: third_party/%.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS_BASE) $(TP_WARN_FLAGS) $(SQLITE_DEFS) -c $< -o $@

$(HOST_OBJ_DIR)/src/%.o: src/%.c $(EMBEDDED_H)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS_BASE) $(APP_WARN_FLAGS) -c $< -o $@

# Gate 2 Unit Tests: DB, Scanner, Archiver, Watcher, Notify, Media Tile, Schema
TEST_G2_SRCS := src/config.c src/logger.c src/db.c src/scanner.c \
                src/archiver.c src/watcher.c src/notify.c src/media_tile.c \
                src/steam_schema.c $(EMBEDDED_C)
TEST_G2_OBJS := $(patsubst %.c,$(HOST_OBJ_DIR)/%.o,$(TEST_G2_SRCS))

$(TEST_BIN_DIR)/test_db_scanner_watcher: tests/test_db_scanner_watcher.c $(TEST_G2_OBJS) $(HOST_TP_OBJS)
	@mkdir -p $(TEST_BIN_DIR)
	$(HOST_CC) $(HOST_CFLAGS_BASE) $(APP_WARN_FLAGS) $< $(TEST_G2_OBJS) $(HOST_TP_OBJS) -o $@ $(HOST_LIBS)

# Gate 3 Unit Tests: minimp4 H.264 -> MP4 muxing & capture ring buffer
TEST_G3_SRCS := src/config.c src/logger.c src/capture_avcap.c $(EMBEDDED_C)
TEST_G3_OBJS := $(patsubst %.c,$(HOST_OBJ_DIR)/%.o,$(TEST_G3_SRCS))

$(TEST_BIN_DIR)/test_minimp4: tests/test_minimp4.c $(TEST_G3_OBJS) $(HOST_TP_OBJS)
	@mkdir -p $(TEST_BIN_DIR)
	$(HOST_CC) $(HOST_CFLAGS_BASE) $(APP_WARN_FLAGS) $< $(TEST_G3_OBJS) $(HOST_TP_OBJS) -o $@ $(HOST_LIBS)

# Gate 4 Unit Tests: HTTP Range 206, REST API, Schema Fetch/Import, Backup & Restore
TEST_G4_SRCS := src/config.c src/logger.c src/db.c src/scanner.c \
                src/archiver.c src/watcher.c src/notify.c src/media_tile.c \
                src/capture_avcap.c src/steam_schema.c src/web_server.c $(EMBEDDED_C)
TEST_G4_OBJS := $(patsubst %.c,$(HOST_OBJ_DIR)/%.o,$(TEST_G4_SRCS))

$(TEST_BIN_DIR)/test_http_backup: tests/test_http_backup.c $(TEST_G4_OBJS) $(HOST_TP_OBJS)
	@mkdir -p $(TEST_BIN_DIR)
	$(HOST_CC) $(HOST_CFLAGS_BASE) $(APP_WARN_FLAGS) $< $(TEST_G4_OBJS) $(HOST_TP_OBJS) -o $@ $(HOST_LIBS)

# Full host binary build (verifies src/main.c compiles cleanly with -Werror and passes --selftest)
HOST_APP_OBJS := $(patsubst %.c,$(HOST_OBJ_DIR)/%.o,$(APP_SRCS) $(EMBEDDED_C))
$(TEST_BIN_DIR)/playden-trophies-host: $(HOST_APP_OBJS) $(HOST_TP_OBJS)
	@mkdir -p $(TEST_BIN_DIR)
	$(HOST_CC) $(HOST_CFLAGS_BASE) $(APP_WARN_FLAGS) $^ -o $@ $(HOST_LIBS)

.PHONY: test test-gate2 test-gate3 test-gate4 test-selftest
test-gate2: assets $(TEST_BIN_DIR)/test_db_scanner_watcher
	./$(TEST_BIN_DIR)/test_db_scanner_watcher

test-gate3: assets $(TEST_BIN_DIR)/test_minimp4
	./$(TEST_BIN_DIR)/test_minimp4

test-gate4: assets $(TEST_BIN_DIR)/test_http_backup
	./$(TEST_BIN_DIR)/test_http_backup

test-selftest: assets $(TEST_BIN_DIR)/playden-trophies-host
	$(PYTHON) -c "import subprocess, tempfile; d=tempfile.TemporaryDirectory(); subprocess.check_call(['./$(TEST_BIN_DIR)/playden-trophies-host', '--selftest', '--data-dir', d.name]); d.cleanup()"

test: test-gate2 test-gate3 test-gate4 test-selftest

.PHONY: clean distclean
clean:
	rm -rf $(BUILD_DIR) $(TEST_BIN_DIR) $(ELF) $(ELF_DEBUG) $(EMBEDDED_H) $(EMBEDDED_C)

distclean: clean
	rm -f assets/trophy.wav assets/icon0.png
