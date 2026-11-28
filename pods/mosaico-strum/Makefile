# airguitar-mosaico-strum: ESP-Mosaico #2 480x480 AMOLED 6-String Strum & Pluck Wasm pod
WASM_LD ?= $(firstword $(shell command -v wasm-ld 2>/dev/null) $(wildcard $(HOME)/.rustup/toolchains/*/lib/rustlib/*/bin/rust-lld))
CLANG ?= $(if $(wildcard /opt/homebrew/opt/llvm@22/bin/clang),/opt/homebrew/opt/llvm@22/bin/clang,clang)
KUBE32_ROOT ?= ../../..
OUT ?= ../../build/airguitar-mosaico-strum.wasm

CFLAGS = --target=wasm32 -Oz -nostdlib -ffreestanding -fno-exceptions -mcpu=mvp -msign-ext -mbulk-memory -Wall -Wextra -I$(KUBE32_ROOT)/include -I../common
LDFLAGS = $(if $(findstring rust-lld,$(WASM_LD)),-flavor wasm) --no-entry --allow-undefined --strip-all -z stack-size=8192 --initial-memory=65536 --max-memory=65536

all: $(OUT)

build/mosaico_strum.o: mosaico_strum.c ../common/airguitar_proto.h $(KUBE32_ROOT)/include/runtime/k32_app_abi.h
	@mkdir -p build
	$(CLANG) $(CFLAGS) -c mosaico_strum.c -o $@

$(OUT): build/mosaico_strum.o
	@test -n "$(WASM_LD)" || { echo "no WebAssembly linker: install lld (wasm-ld) or Rust (rust-lld), or set WASM_LD"; exit 1; }
	@mkdir -p $(dir $(OUT))
	$(WASM_LD) $(LDFLAGS) -o $@ build/mosaico_strum.o
	@ls -la $@

clean:
	rm -rf build $(OUT)

.PHONY: all clean
