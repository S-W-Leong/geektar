# airguitar-neck-ext: ESP-Mosaico #3 480x480 AMOLED Extended Guitar Fretboard (Frets 5-8) Wasm pod
WASM_LD ?= $(firstword $(shell command -v wasm-ld 2>/dev/null) $(wildcard $(HOME)/.rustup/toolchains/*/lib/rustlib/*/bin/rust-lld))
CLANG ?= $(if $(wildcard /opt/homebrew/opt/llvm@22/bin/clang),/opt/homebrew/opt/llvm@22/bin/clang,clang)
KUBE32_ROOT ?= ../../..
OUT ?= ../../build/airguitar-neck-ext.wasm

CFLAGS = --target=wasm32 -Oz -nostdlib -ffreestanding -fno-exceptions -mcpu=mvp -msign-ext -mbulk-memory -Wall -Wextra -I$(KUBE32_ROOT)/include/runtime -I../common
LDFLAGS = $(if $(findstring rust-lld,$(WASM_LD)),-flavor wasm) --no-entry --allow-undefined --strip-all -z stack-size=8192 --initial-memory=65536 --max-memory=65536

all: $(OUT)

build/neck_ext.o: neck_ext.c ../common/airguitar_proto.h $(KUBE32_ROOT)/include/runtime/k32_app_abi.h
	@mkdir -p build
	$(CLANG) $(CFLAGS) -c neck_ext.c -o $@

$(OUT): build/neck_ext.o
	@test -n "$(WASM_LD)" || { echo "no WebAssembly linker: install lld (wasm-ld) or Rust (rust-lld), or set WASM_LD"; exit 1; }
	@mkdir -p $(dir $(OUT))
	$(WASM_LD) $(LDFLAGS) -o $@ build/neck_ext.o
	@ls -la $@

clean:
	rm -rf build $(OUT)

.PHONY: all clean
