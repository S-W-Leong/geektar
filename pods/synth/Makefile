# airguitar-synth: Mac speaker synthesizer Wasm pod (Karplus-Strong 6-string guitar)
WASM_LD ?= $(firstword $(shell command -v wasm-ld 2>/dev/null) $(wildcard $(HOME)/.rustup/toolchains/*/lib/rustlib/*/bin/rust-lld))
CLANG ?= $(if $(wildcard /opt/homebrew/opt/llvm@22/bin/clang),/opt/homebrew/opt/llvm@22/bin/clang,clang)
KUBE32_ROOT ?= ../../..
OUT ?= $(KUBE32_ROOT)/images/sd/airguitar-synth.wasm

CFLAGS = --target=wasm32 -Oz -nostdlib -ffreestanding -fno-exceptions -mcpu=mvp -msign-ext -mbulk-memory -ffunction-sections -fdata-sections -Wall -Wextra -I$(KUBE32_ROOT)/include -I../common
LDFLAGS = $(if $(findstring rust-lld,$(WASM_LD)),-flavor wasm) --no-entry --allow-undefined --gc-sections --strip-all -z stack-size=16384 --initial-memory=262144 --max-memory=262144

all: $(OUT)

build/airguitar_synth.o: airguitar_synth.c ../common/airguitar_proto.h $(KUBE32_ROOT)/include/runtime/k32_app_abi.h
	@mkdir -p build
	$(CLANG) $(CFLAGS) -c airguitar_synth.c -o $@

$(OUT): build/airguitar_synth.o
	@test -n "$(WASM_LD)" || { echo "no WebAssembly linker: install lld (wasm-ld) or Rust (rust-lld), or set WASM_LD"; exit 1; }
	@mkdir -p $(dir $(OUT))
	$(WASM_LD) $(LDFLAGS) -o $@ build/airguitar_synth.o
	@ls -la $@

clean:
	rm -rf build $(OUT)

.PHONY: all clean
