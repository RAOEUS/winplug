PREFIX ?= $(HOME)/.local
CXXFLAGS ?= -O2 -g
TP := third_party
HOST_SRC := src/host.cpp src/be_vst2.cpp src/be_vst3.cpp src/be_clap.cpp $(TP)/pluginterfaces/base/funknown.cpp
HDRS := $(wildcard src/*.h)

all: build/winplug-host.exe.so build/libwinplug.so

# The host is a winelib program: Win32 API for the plugins, plain Linux syscalls for the IPC.
build/winplug-host.exe.so: $(HOST_SRC) src/xembed.cpp $(HDRS)
	@mkdir -p build
	g++ -std=c++20 $(CXXFLAGS) -fPIC -c -o build/xembed.o src/xembed.cpp
	wineg++ -std=c++20 $(CXXFLAGS) -Wno-attributes -I$(TP) -I$(TP)/clap/include -o build/winplug-host.exe $(HOST_SRC) build/xembed.o -lole32 -lgdi32 -ldxgi -lxcb

build/libwinplug.so: src/shim.cpp $(HDRS)
	@mkdir -p build
	g++ -std=c++20 $(CXXFLAGS) -fPIC -shared -fvisibility=hidden -o $@ src/shim.cpp -lpthread

build/testhost: test/testhost.cpp src/vst2.h
	@mkdir -p build
	g++ -std=c++20 -O1 -g -o $@ test/testhost.cpp -lX11 -ldl

# One runnable check: load a bridged plugin, play a note, round-trip its state.
#   make test PLUGIN=~/.vst/winplug/Something.so
test: build/testhost
	build/testhost "$(PLUGIN)"

install: all
	install -Dm755 build/winplug-host.exe.so $(PREFIX)/lib/winplug/winplug-host.exe.so
	install -Dm755 build/libwinplug.so $(PREFIX)/lib/winplug/libwinplug.so
	install -Dm755 winplug $(PREFIX)/bin/winplug
	mkdir -p $(PREFIX)/share/applications
	sed 's|@BIN@|$(PREFIX)/bin|' dist/winplug.desktop > $(PREFIX)/share/applications/winplug.desktop

# Optional: update Proton builds weekly (runs ProtonPlus, skipped while Wine is in use).
UNITS := $(HOME)/.config/systemd/user
autoupdate:
	mkdir -p $(UNITS)
	sed 's|@BIN@|$(PREFIX)/bin|' dist/winplug-update.service > $(UNITS)/winplug-update.service
	cp dist/winplug-update.timer $(UNITS)/
	systemctl --user daemon-reload
	systemctl --user enable --now winplug-update.timer

.PHONY: all test install autoupdate clean
clean:
	rm -rf build

