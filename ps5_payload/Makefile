PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
VERSION ?= 3.0.0-standalone
REPO_ROOT ?= ..

PS5_CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
PS5_LD := ld.lld
PS5_STRIP := $(PS5_PAYLOAD_SDK)/bin/prospero-strip
OBJCOPY := $(shell command -v llvm-objcopy-18 || command -v llvm-objcopy)
PS5_INCDIR := $(PS5_PAYLOAD_SDK)/target/include
PS5_LIBDIR := $(PS5_PAYLOAD_SDK)/target/lib

SAVEMGR_DIR := savemgr/src
WORKER_DIR := worker/src
TRANSFER_DIR := transfer
BUILD_DIR := build
DIST_DIR := dist

WORKER_CFLAGS := -O2 -Wall -D_BSD_SOURCE -std=gnu11 -I$(WORKER_DIR) -I$(WORKER_DIR)/ps5 -I$(PS5_INCDIR) \
                 -DWORKER_VERSION=\"v1.6.6-unified\"
WORKER_SRCS := $(WORKER_DIR)/local_main.c \
               $(WORKER_DIR)/local_validation.c \
               $(WORKER_DIR)/config.c \
               $(WORKER_DIR)/json.c \
               $(WORKER_DIR)/zip.c \
               $(WORKER_DIR)/util.c \
               $(WORKER_DIR)/log.c \
               $(WORKER_DIR)/killswitch.c \
               $(WORKER_DIR)/tcp.c \
               $(WORKER_DIR)/ps5/http.c \
               $(WORKER_DIR)/ps5/worker.c \
               $(WORKER_DIR)/ps5/savedata.c \
               $(WORKER_DIR)/ps5/chives.c \
               $(WORKER_DIR)/ps5/chives_io.c \
               $(WORKER_DIR)/ps5/metadata_layout.c \
               $(WORKER_DIR)/ps5/pfs_rebuild.c
WORKER_OBJS := $(patsubst $(WORKER_DIR)/%.c,$(BUILD_DIR)/worker/%.o,$(WORKER_SRCS))

SAVEMGR_CFLAGS := -O2 -Wall -D_BSD_SOURCE -std=gnu11 -I$(SAVEMGR_DIR) -I$(TRANSFER_DIR) -I$(BUILD_DIR) -I$(PS5_INCDIR) \
                  -DGARLIC_VERSION=\"$(VERSION)\"
TRANSFER_CFLAGS := -O2 -Wall -Wextra -D_BSD_SOURCE -std=gnu11 -I$(TRANSFER_DIR) -I$(SAVEMGR_DIR) -I$(BUILD_DIR) -I$(PS5_INCDIR)
SQLITE_FLAGS := -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_WAL -w
LDFLAGS := -L$(PS5_LIBDIR)
LIBS := -lkernel_sys -lkernel -lSceSystemService -lSceUserService -lSceFsInternalForVsh -lSceRegMgr -lSceNet

CMP_SRCS := $(wildcard $(SAVEMGR_DIR)/CMP/*.c)
CMP_OBJS := $(patsubst $(SAVEMGR_DIR)/%.c,$(BUILD_DIR)/savemgr/%.o,$(CMP_SRCS))
TRANSFER_SRCS := $(wildcard $(TRANSFER_DIR)/*.c)
TRANSFER_OBJS := $(patsubst $(TRANSFER_DIR)/%.c,$(BUILD_DIR)/transfer/%.o,$(TRANSFER_SRCS))
ASSET_OBJS := $(BUILD_DIR)/ps5st_assets.o

SAVEMGR_OBJS := $(BUILD_DIR)/savemgr/main.o \
                $(BUILD_DIR)/savemgr/sqlite3.o \
                $(BUILD_DIR)/savemgr/miniz_tinfl.o \
                $(CMP_OBJS) \
                $(TRANSFER_OBJS) \
                $(ASSET_OBJS)

OUT_ELF := $(DIST_DIR)/ps5-save-transfer.elf

all: $(OUT_ELF)

$(BUILD_DIR)/worker/%.o: $(WORKER_DIR)/%.c
	@mkdir -p $(dir $@)
	$(PS5_CC) $(WORKER_CFLAGS) -c -o $@ $<

$(BUILD_DIR)/worker_bundle.o: $(WORKER_OBJS)
	@mkdir -p $(dir $@)
	$(PS5_LD) -r -o $@ $(WORKER_OBJS)
	$(OBJCOPY) \
		--keep-global-symbol=ps5st_worker_start \
		--keep-global-symbol=ps5st_ppr_derive \
		--keep-global-symbol=ps5st_worker_decrypt_file \
		--keep-global-symbol=ps5st_worker_encrypt_dir \
		--keep-global-symbol=ps5st_worker_resign_file $@

$(BUILD_DIR)/ps5st_assets.c $(BUILD_DIR)/ps5st_assets.h: $(REPO_ROOT)/app/static/index.html $(REPO_ROOT)/app/static/app.js $(REPO_ROOT)/app/static/style.css $(REPO_ROOT)/vendor/garlic_transfer/poc/templates/single-save.db scripts/gen_assets.py
	@mkdir -p $(BUILD_DIR)
	python3 scripts/gen_assets.py --repo-root $(REPO_ROOT) --out-dir $(BUILD_DIR)

$(BUILD_DIR)/ps5st_assets.o: $(BUILD_DIR)/ps5st_assets.c $(BUILD_DIR)/ps5st_assets.h
	@mkdir -p $(dir $@)
	$(PS5_CC) -O2 -I$(BUILD_DIR) -c -o $@ $<

$(BUILD_DIR)/savemgr/sqlite3.o: $(SAVEMGR_DIR)/sqlite3.c
	@mkdir -p $(dir $@)
	$(PS5_CC) -O2 -D_BSD_SOURCE -std=gnu11 -I$(PS5_INCDIR) $(SQLITE_FLAGS) -c -o $@ $<

$(BUILD_DIR)/savemgr/miniz_tinfl.o: $(SAVEMGR_DIR)/miniz_tinfl.c
	@mkdir -p $(dir $@)
	$(PS5_CC) -O2 -D_BSD_SOURCE -std=gnu11 -I$(SAVEMGR_DIR) -I$(PS5_INCDIR) -w -c -o $@ $<

$(BUILD_DIR)/savemgr/main.o: $(SAVEMGR_DIR)/main.c $(SAVEMGR_DIR)/sfo_account.h $(TRANSFER_DIR)/ps5st_http.h $(TRANSFER_DIR)/ps5st_jobs.h $(TRANSFER_DIR)/ps5st_platform.h
	@mkdir -p $(dir $@)
	$(PS5_CC) $(SAVEMGR_CFLAGS) -Wno-unused-function -c -o $@ $<

$(BUILD_DIR)/savemgr/CMP/%.o: $(SAVEMGR_DIR)/CMP/%.c
	@mkdir -p $(dir $@)
	$(PS5_CC) $(SAVEMGR_CFLAGS) -c -o $@ $<

$(BUILD_DIR)/transfer/%.o: $(TRANSFER_DIR)/%.c $(BUILD_DIR)/ps5st_assets.h
	@mkdir -p $(dir $@)
	$(PS5_CC) $(TRANSFER_CFLAGS) -c -o $@ $<

$(OUT_ELF): $(SAVEMGR_OBJS) $(BUILD_DIR)/worker_bundle.o
	@mkdir -p $(dir $@)
	$(PS5_CC) $(SAVEMGR_CFLAGS) $(LDFLAGS) -o $@ $(SAVEMGR_OBJS) $(BUILD_DIR)/worker_bundle.o $(LIBS)
	$(PS5_STRIP) --strip-all $@

clean:
	rm -rf $(BUILD_DIR) $(SAVEMGR_DIR)/ui.h $(OUT_ELF)

.PHONY: all clean
