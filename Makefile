# Geektar: kube32 Air Guitar + Live Jam Band
#
# Builds all WebAssembly pods out-of-tree against kube32 and renders inline-base64
# Kubernetes manifests into build/:
#   Core 3-node air guitar (build/airguitar.yaml):
#     - pods/strum     (AtomS3 Lite):   build/airguitar-strum.wasm
#     - pods/neck      (ESP-Mosaico):   build/airguitar-neck.wasm
#     - pods/synth     (macOS node):    build/airguitar-synth.wasm
#   Camera fist-strum pod (build/airguitar-cam-strum.yaml):
#     - pods/cam-strum (macOS node):    build/airguitar-cam-strum.wasm
#   Live jam-band audience instruments (build/jam-band.yaml + individual YAML):
#     - pods/shaker    (AtomS3 Lite):   build/geektar-shaker.wasm   -> build/geektar-shaker.yaml
#     - pods/keys      (Cardputer):     build/geektar-keys.wasm     -> build/geektar-keys.yaml
#     - pods/drums     (Cardputer Adv): build/geektar-drums.wasm    -> build/geektar-drums.yaml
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
JAM_MANIFEST_IN := manifests/jam-band.yaml
JAM_MANIFEST_OUT := build/jam-band.yaml

all: strum neck neck-ext synth manifest cam-strum mosaico-strum mosaico-drum jam-band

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

neck-ext: check-kube32
	@if [ -f pods/neck-ext/Makefile ]; then \
		mkdir -p build && \
		$(MAKE) -C pods/neck-ext KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/airguitar-neck-ext.wasm" && \
		$(PYTHON) -c 'import base64,os,sys; src,dst,w=sys.argv[1:4]; s=open(src).read(); b=base64.b64encode(open(w,"rb").read()).decode("ascii"); s=s.replace("\"@airguitar-neck-ext.wasm\"","\""+b+"\""); open(dst,"w").write(s); print(f"inlined {w} ({os.path.getsize(w)} B -> {len(b)} b64) -> {dst}")' manifests/airguitar-neck-ext.yaml build/airguitar-neck-ext.yaml build/airguitar-neck-ext.wasm; \
	fi

synth: check-kube32
	@mkdir -p build
	$(MAKE) -C pods/synth KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/airguitar-synth.wasm"

cam-strum: check-kube32
	@if [ -f pods/cam-strum/Makefile ]; then \
		mkdir -p build && \
		$(MAKE) -C pods/cam-strum KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/airguitar-cam-strum.wasm" && \
		$(PYTHON) -c 'import base64,os,sys; src,dst,w=sys.argv[1:4]; s=open(src).read(); b=base64.b64encode(open(w,"rb").read()).decode("ascii"); s=s.replace("\"@airguitar-cam-strum.wasm\"","\""+b+"\""); open(dst,"w").write(s); print(f"inlined {w} ({os.path.getsize(w)} B -> {len(b)} b64) -> {dst}")' manifests/airguitar-cam-strum.yaml build/airguitar-cam-strum.yaml build/airguitar-cam-strum.wasm; \
	fi

mosaico-strum: check-kube32
	@if [ -f pods/mosaico-strum/Makefile ]; then \
		mkdir -p build && \
		$(MAKE) -C pods/mosaico-strum KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/airguitar-mosaico-strum.wasm" && \
		$(PYTHON) -c 'import base64,os,sys; src,dst,w=sys.argv[1:4]; s=open(src).read(); b=base64.b64encode(open(w,"rb").read()).decode("ascii"); s=s.replace("\"@airguitar-mosaico-strum.wasm\"","\""+b+"\""); open(dst,"w").write(s); print(f"inlined {w} ({os.path.getsize(w)} B -> {len(b)} b64) -> {dst}")' manifests/airguitar-mosaico-strum.yaml build/airguitar-mosaico-strum.yaml build/airguitar-mosaico-strum.wasm; \
	fi

mosaico-drum: check-kube32
	@if [ -f pods/mosaico-drum/Makefile ]; then \
		mkdir -p build && \
		$(MAKE) -C pods/mosaico-drum KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/geektar-mosaico-drum.wasm" && \
		$(PYTHON) -c 'import base64,os,sys; src,dst,w=sys.argv[1:4]; s=open(src).read(); b=base64.b64encode(open(w,"rb").read()).decode("ascii"); s=s.replace("\"@geektar-mosaico-drum.wasm\"","\""+b+"\""); open(dst,"w").write(s); print(f"inlined {w} ({os.path.getsize(w)} B -> {len(b)} b64) -> {dst}")' manifests/geektar-mosaico-drum.yaml build/geektar-drum-kick.yaml build/geektar-mosaico-drum.wasm; \
	fi

shaker: check-kube32
	@mkdir -p build
	$(MAKE) -C pods/shaker KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/geektar-shaker.wasm"

keys: check-kube32
	@if [ -f pods/keys/Makefile ]; then \
		mkdir -p build && \
		$(MAKE) -C pods/keys KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/geektar-keys.wasm"; \
	fi

drums: check-kube32
	@if [ -f pods/drums/Makefile ]; then \
		mkdir -p build && \
		$(MAKE) -C pods/drums KUBE32_ROOT="$(KUBE32_ABS)" OUT="$(BUILD_ABS)/geektar-drums.wasm"; \
	fi

manifest: $(MANIFEST_IN)
	@mkdir -p build
	@$(PYTHON) -c 'import base64,os,sys; src,dst=sys.argv[1:3]; s=open(src).read(); pods=[("@airguitar-strum.wasm","build/airguitar-strum.wasm"),("@airguitar-neck.wasm","build/airguitar-neck.wasm"),("@airguitar-synth.wasm","build/airguitar-synth.wasm")]; missing=[p for _,p in pods if not os.path.isfile(p)]; missing and sys.exit("missing wasm: "+", ".join(missing)); items=[(t,p,base64.b64encode(open(p,"rb").read()).decode("ascii")) for t,p in pods]; [print(f"inlined {p} ({os.path.getsize(p)} B -> {len(b)} b64)") for _,p,b in items]; [s:=s.replace("\""+t+"\"","\""+b+"\"") for t,_,b in items]; open(dst,"w").write(s); print("wrote",dst)' "$(MANIFEST_IN)" "$(MANIFEST_OUT)"

jam-manifest: $(JAM_MANIFEST_IN)
	@mkdir -p build
	@$(PYTHON) -c 'import base64,os,sys; src,dst=sys.argv[1:3]; raw=open(src).read(); pods=[("geektar-shaker","@geektar-shaker.wasm","build/geektar-shaker.wasm"),("geektar-keys","@geektar-keys.wasm","build/geektar-keys.wasm"),("geektar-drums","@geektar-drums.wasm","build/geektar-drums.wasm")]; rendered=raw; avail=[(n,t,p,base64.b64encode(open(p,"rb").read()).decode("ascii")) for n,t,p in pods if os.path.isfile(p)]; [print(f"inlined {p} ({os.path.getsize(p)} B -> {len(b)} b64)") for _,_,p,b in avail]; [rendered:=rendered.replace("\""+t+"\"","\""+b+"\"") for _,t,_,b in avail]; docs=[d.strip() for d in rendered.split("\n---\n") if d.strip() and not all(l.strip().startswith("#") or not l.strip() for l in d.splitlines())]; open(dst,"w").write("\n---\n".join(docs)+"\n") if len(avail)==len(pods) else None; [open("build/"+n+".yaml","w").write("\n---\n".join([d for d in docs if "name: "+n+"\n" in d])+"\n") for n,_,_,_ in avail]; [print("wrote build/"+n+".yaml ("+str(os.path.getsize("build/"+n+".yaml"))+" B)") for n,_,_,_ in avail]; print("wrote",dst,"("+str(os.path.getsize(dst))+" B)") if len(avail)==len(pods) else print("note: skipped combined",dst,"until all 3 jam pods are built")' "$(JAM_MANIFEST_IN)" "$(JAM_MANIFEST_OUT)"

jam-band: shaker keys drums jam-manifest

clean:
	$(MAKE) -C pods/strum clean OUT="$(BUILD_ABS)/airguitar-strum.wasm"
	$(MAKE) -C pods/neck clean OUT="$(BUILD_ABS)/airguitar-neck.wasm"
	@if [ -f pods/neck-ext/Makefile ]; then $(MAKE) -C pods/neck-ext clean OUT="$(BUILD_ABS)/airguitar-neck-ext.wasm"; fi
	$(MAKE) -C pods/synth clean OUT="$(BUILD_ABS)/airguitar-synth.wasm"
	@if [ -f pods/cam-strum/Makefile ]; then $(MAKE) -C pods/cam-strum clean OUT="$(BUILD_ABS)/airguitar-cam-strum.wasm"; fi
	@if [ -f pods/mosaico-strum/Makefile ]; then $(MAKE) -C pods/mosaico-strum clean OUT="$(BUILD_ABS)/airguitar-mosaico-strum.wasm"; fi
	@if [ -f pods/mosaico-drum/Makefile ]; then $(MAKE) -C pods/mosaico-drum clean OUT="$(BUILD_ABS)/geektar-mosaico-drum.wasm"; fi
	$(MAKE) -C pods/shaker clean OUT="$(BUILD_ABS)/geektar-shaker.wasm"
	@if [ -f pods/keys/Makefile ]; then $(MAKE) -C pods/keys clean OUT="$(BUILD_ABS)/geektar-keys.wasm"; fi
	@if [ -f pods/drums/Makefile ]; then $(MAKE) -C pods/drums clean OUT="$(BUILD_ABS)/geektar-drums.wasm"; fi
	rm -rf build

.PHONY: all check-kube32 strum neck neck-ext synth cam-strum mosaico-strum mosaico-drum shaker keys drums manifest jam-manifest jam-band clean
