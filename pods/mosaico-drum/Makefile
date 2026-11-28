# geektar-mosaico-drum: Parameterized ESP-Mosaico 480x480 AMOLED Drum Pad Wasm pod
WASM_LD ?= $(firstword $(shell command -v wasm-ld 2>/dev/null) $(wildcard $(HOME)/.rustup/toolchains/*/lib/rustlib/*/bin/rust-lld))
CLANG ?= $(if $(wildcard /opt/homebrew/opt/llvm@22/bin/clang),/opt/homebrew/opt/llvm@22/bin/clang,clang)
KUBE32_ROOT ?= ../../..
OUT ?= ../../build/geektar-mosaico-drum.wasm

CFLAGS = --target=wasm32 -Oz -nostdlib -ffreestanding -fno-exceptions -mcpu=mvp -msign-ext -mbulk-memory -Wall -Wextra \
         -I$(KUBE32_ROOT)/include/runtime \
         -I$(KUBE32_ROOT)/managed_components/espressif__bmi270_sensor/firmware \
         -I../common
LDFLAGS = $(if $(findstring rust-lld,$(WASM_LD)),-flavor wasm) --no-entry --allow-undefined --strip-all -z stack-size=8192 --initial-memory=65536 --max-memory=65536

DEPS = mosaico_drum.c ../common/airguitar_proto.h ../neck/bmi270_wasm.h \
       $(KUBE32_ROOT)/include/runtime/k32_app_abi.h \
       $(KUBE32_ROOT)/managed_components/espressif__bmi270_sensor/firmware/bmi270_image.h

all: $(OUT)

build/mosaico_drum.o: $(DEPS)
	@mkdir -p build
	$(CLANG) $(CFLAGS) -c mosaico_drum.c -o $@

$(OUT): build/mosaico_drum.o
	@test -n "$(WASM_LD)" || { echo "no WebAssembly linker: install lld (wasm-ld) or Rust (rust-lld), or set WASM_LD"; exit 1; }
	@mkdir -p $(dir $(OUT))
	$(WASM_LD) $(LDFLAGS) -o $@ build/mosaico_drum.o
	@ls -la $@

clean:
	rm -rf build $(OUT)

.PHONY: all clean
