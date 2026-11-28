# airguitar-neck: ESP-Mosaico (ESP32-S31) 6-string touch & 1-axis neck Wasm pod
RUST_LLD ?= $(shell ls $(HOME)/.rustup/toolchains/*/lib/rustlib/*/bin/rust-lld | head -1)
CLANG ?= $(shell [ -x /opt/homebrew/opt/llvm@22/bin/clang ] && echo /opt/homebrew/opt/llvm@22/bin/clang || echo clang)
KUBE32_ROOT ?= ../../..
OUT ?= $(KUBE32_ROOT)/images/sd/airguitar-neck.wasm

CFLAGS = --target=wasm32 -Oz -nostdlib -ffreestanding -fno-exceptions -mcpu=mvp -msign-ext -mbulk-memory -Wall -Wextra \
         -I$(KUBE32_ROOT)/include/runtime \
         -I$(KUBE32_ROOT)/managed_components/espressif__bmi270_sensor/firmware
LDFLAGS = -flavor wasm --no-entry --allow-undefined -z stack-size=8192 --initial-memory=65536 --max-memory=65536

DEPS = airguitar_neck.c bmi270_wasm.h neck_tracker.h \
       ../common/airguitar_proto.h \
       $(KUBE32_ROOT)/include/runtime/k32_app_abi.h \
       $(KUBE32_ROOT)/managed_components/espressif__bmi270_sensor/firmware/bmi270_image.h

all: $(OUT)

build/airguitar_neck.o: $(DEPS)
	@mkdir -p build
	$(CLANG) $(CFLAGS) -c airguitar_neck.c -o $@

$(OUT): build/airguitar_neck.o
	@mkdir -p $(dir $(OUT))
	$(RUST_LLD) $(LDFLAGS) -o $@ build/airguitar_neck.o
	@ls -la $@

clean:
	rm -rf build $(OUT)

.PHONY: all clean
