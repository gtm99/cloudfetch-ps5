# CloudFetch - PS5 payload build (ps5-payload-sdk).
#
#   export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
#   make deps          # once: builds curl+mbedTLS, libarchive, xz, zstd, zlib into ./deps/ps5
#   make               # -> cloudfetch.elf
#   make send PS5_HOST=192.168.1.50      # sends it to elfldr on port 9021
#
# Linux test build: make -f Makefile.posix

PS5_HOST ?= ps5
PS5_PORT ?= 9021

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined (e.g. export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk))
endif

VERSION := $(shell cat VERSION 2>/dev/null || echo 0.0.0)
ELF     := cloudfetch.elf
DEPS    := deps/ps5
BUILD   := build/ps5

SRC := src/main.c src/api.c src/httpd.c src/queue.c src/pipeline.c src/download.c \
       src/resolve.c src/mega.c src/extract.c src/update.c src/smp.c src/storage.c src/serve.c \
       src/config.c src/log.c src/util.c src/platform_common.c src/platform_ps5.c \
       third_party/cjson/cJSON.c
GEN := $(BUILD)/assets.c $(BUILD)/cabundle.c
WEB := web/index.html web/app.js web/style.css web/send.html

CFLAGS := -O2 -g -Wall -Wno-unused-function -Wno-unknown-warning-option -Wno-unreachable-code-generic-assoc -I$(DEPS)/include -Isrc -DAPP_VERSION=\"$(VERSION)\" \
          -DCURL_STATICLIB
# Order matters: -lSceIpmi must come before -lSceAppInstUtil (ps5-payload-sdk issue #26).
LDADD := -L$(DEPS)/lib -larchive -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -leverest -lp256m \
         -llzma -lzstd -lz -lSceSystemService -lSceUserService -lSceIpmi -lSceAppInstUtil \
         -lkernel_sys -lpthread

all: $(ELF)

$(DEPS)/lib/libcurl.a $(DEPS)/lib/libarchive.a:
	@echo "Dependencies missing: run 'make deps' first."; exit 1

deps:
	./scripts/build-deps-ps5.sh

$(BUILD)/assets.c: $(WEB) tools/bin2c.py
	@mkdir -p $(BUILD)
	python3 tools/bin2c.py $@ asset_index_html=web/index.html asset_app_js=web/app.js asset_style_css=web/style.css asset_send_html=web/send.html

$(BUILD)/cabundle.c: certs/cacert.pem tools/bin2c.py
	@mkdir -p $(BUILD)
	python3 tools/bin2c.py $@ cf_cabundle=certs/cacert.pem

$(ELF): $(SRC) $(GEN) src/*.h Makefile VERSION $(DEPS)/lib/libcurl.a $(DEPS)/lib/libarchive.a
	$(CC) $(CFLAGS) -o $@ $(SRC) $(GEN) $(LDADD)

send: $(ELF)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)

# Same thing with netcat, if you prefer: nc -q 1 $(PS5_HOST) $(PS5_PORT) < $(ELF)
send-nc: $(ELF)
	nc -q 1 $(PS5_HOST) $(PS5_PORT) < $(ELF) || nc -N $(PS5_HOST) $(PS5_PORT) < $(ELF)

update-certs:
	./scripts/update-certs.sh

clean:
	rm -rf build $(ELF)

distclean: clean
	rm -rf deps

.PHONY: all deps send send-nc clean distclean update-certs
