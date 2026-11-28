# Geektar: 3-node kube32 air guitar prototype
#
# Builds all 3 WebAssembly pods out-of-tree against kube32 and renders
# build/airguitar.yaml (manifests/airguitar.yaml with inline base64 images):
#   - pods/strum (AtomS3 Lite):  build/airguitar-strum.wasm
#   - pods/neck  (ESP-Mosaico):  build/airguitar-neck.wasm
#   - pods/synth (macOS node):   build/airguitar-synth.wasm
#
# Override KUBE32_ROOT if your kube32 checkout is elsewhere:
#   make KUBE32_ROOT=/path/to/kube32
PYTHON ?= python3
KUBE32_ROOT ?= $(firstword \
  $(if $(wildcard ../kube32/managed_components/espressif__bmi270_sensor/firmware/bmi270_image.h),../kube32) \
  $(wildcard ../kube32/.agents/session/mosaico/wt-kit) \
  $(wildcard ../kube32))
KUBE32_ABS := $(abspath $(KUBE32_ROOT))
BUILD_ABS := $(abspath build)
MANIFEST_IN := manifests/airguitar.yaml
MANIFEST_OUT := build/airguitar.yaml

all: strum neck synth manifest

check-kube32:
	@test -f "$(KUBE32_ABS)/include/runtime/k32_app_abi.h" || { \
		echo "error: KUBE32_ROOT='$(KUBE32_ROOT)' does not contain include/runtime/k32_app_abi.h (pass KUBE32_ROOT=/path/to/kube32)"; \
		exit 1; \
	}

strum: check-kube32
	@mkdir -p build
	$(MAKE) -C pods/strum KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/airguitar-strum.wasm"

neck: check-kube32
	@mkdir -p build
	$(MAKE) -C pods/neck KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/airguitar-neck.wasm"

synth: check-kube32
	@mkdir -p build
	$(MAKE) -C pods/synth KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/airguitar-synth.wasm"

manifest: $(MANIFEST_IN)
	@mkdir -p build
	@$(PYTHON) -c 'import base64,os,sys; src,dst=sys.argv[1:3]; s=open(src).read(); pods=[("@airguitar-strum.wasm","build/airguitar-strum.wasm"),("@airguitar-neck.wasm","build/airguitar-neck.wasm"),("@airguitar-synth.wasm","build/airguitar-synth.wasm")]; missing=[p for _,p in pods if not os.path.isfile(p)]; missing and sys.exit("missing wasm: "+", ".join(missing)); items=[(t,p,base64.b64encode(open(p,"rb").read()).decode("ascii")) for t,p in pods]; [print(f"inlined {p} ({os.path.getsize(p)} B -> {len(b)} b64)") for _,p,b in items]; [s:=s.replace("\""+t+"\"","\""+b+"\"") for t,_,b in items]; open(dst,"w").write(s); print("wrote",dst)' "$(MANIFEST_IN)" "$(MANIFEST_OUT)"

clean:
	$(MAKE) -C pods/strum clean OUT="$(BUILD_ABS)/airguitar-strum.wasm"
	$(MAKE) -C pods/neck clean OUT="$(BUILD_ABS)/airguitar-neck.wasm"
	$(MAKE) -C pods/synth clean OUT="$(BUILD_ABS)/airguitar-synth.wasm"
	rm -rf build

.PHONY: all check-kube32 strum neck synth manifest clean
