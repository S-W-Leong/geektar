# geektar-shaker: AtomS3 Lite rhythm egg-shaker Wasm pod (80 KiB pool budget).
RUST_LLD ?= $(shell ls $(HOME)/.rustup/toolchains/*/lib/rustlib/*/bin/rust-lld 2>/dev/null | head -1)
CLANG ?= $(shell [ -x /opt/homebrew/opt/llvm@22/bin/clang ] && echo /opt/homebrew/opt/llvm@22/bin/clang || echo clang)
PYTHON ?= python3
KUBE32_ROOT ?= ../../..
OUT ?= $(KUBE32_ROOT)/images/sd/geektar-shaker.wasm
MEM_CAP    ?= 4096
STACK_SIZE ?= 512

CFLAGS = --target=wasm32 -Oz -nostdlib -ffreestanding -fno-exceptions -ffunction-sections -fdata-sections -mcpu=mvp -msign-ext -mbulk-memory -Wall -Wextra -Werror -I$(KUBE32_ROOT)/include
LDFLAGS = -flavor wasm --no-entry --allow-undefined --gc-sections --strip-all --stack-first -z stack-size=$(STACK_SIZE) --initial-memory=65536 --max-memory=65536 -Map=build/geektar-shaker.map

all: $(OUT)

build/shaker.o: shaker.c ../common/airguitar_proto.h $(KUBE32_ROOT)/include/runtime/k32_app_abi.h
	@mkdir -p build
	$(CLANG) $(CFLAGS) -c shaker.c -o $@

$(OUT): build/shaker.o
	@mkdir -p $(dir $(OUT))
	$(RUST_LLD) $(LDFLAGS) -o $@ build/shaker.o
	$(PYTHON) $(KUBE32_ROOT)/apps/tessera/common/wasm_inspect.py $@ --map build/geektar-shaker.map --cap $(MEM_CAP) --stack $(STACK_SIZE)
	@ls -la $@

clean:
	rm -rf build $(OUT)

.PHONY: all clean
