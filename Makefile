PREFIX ?= $(HOME)/.local
CXXFLAGS ?= -O2 -g
TP := third_party
HOST_SRC := src/host.cpp src/d2d.cpp src/be_vst2.cpp src/be_vst3.cpp src/be_clap.cpp $(TP)/pluginterfaces/base/funknown.cpp
HDRS := $(wildcard src/*.h)

all: build/winplug-host.exe.so build/libwinplug.so

# The host is a winelib program: Win32 API for the plugins, plain Linux syscalls for the IPC.
build/winplug-host.exe.so: $(HOST_SRC) src/xembed.cpp $(HDRS)
	@mkdir -p build
	g++ -std=c++20 $(CXXFLAGS) -fPIC -c -o build/xembed.o src/xembed.cpp
	wineg++ -std=c++20 $(CXXFLAGS) -Wno-attributes -I$(TP) -I$(TP)/clap/include -o build/winplug-host.exe $(HOST_SRC) build/xembed.o -lole32 -lgdi32 -lxcb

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

# MIDI in and out for every format, using tiny echo plugins built here as winelib DLLs.
TESTP := build/testplugins
WTEST := wineg++ -std=c++20 -O1 -shared -Wno-attributes -I$(TP) -I$(TP)/clap/include
test-midi: all build/testhost
	@mkdir -p $(TESTP)
	$(WTEST) -o $(TESTP)/echo_vst2.dll.so test/plugins/echo_vst2.cpp test/plugins/echo_vst2.spec
	$(WTEST) -o $(TESTP)/echo_clap_midi.clap.so test/plugins/echo_clap.cpp test/plugins/echo_clap.spec
	$(WTEST) -DNOTE_DIALECT -o $(TESTP)/echo_clap_notes.clap.so test/plugins/echo_clap.cpp test/plugins/echo_clap.spec
	$(WTEST) -o $(TESTP)/echo_vst3.vst3.so test/plugins/echo_vst3.cpp test/plugins/echo_vst3.spec $(TP)/pluginterfaces/base/funknown.cpp -lole32
	@set -e; for t in "vst2 echo_vst2.dll" "clap echo_clap_midi.clap" "clap echo_clap_notes.clap" "vst3 echo_vst3.vst3"; do set -- $$t; \
		echo "== $$2"; python3 test/stamp.py $$1 $(TESTP)/$$2.so $(TESTP)/$$2.bridged.so; \
		build/testhost $(TESTP)/$$2.bridged.so --midi-echo | grep -E "got|MIDI echo|FAIL|^OK"; done

install: all
	install -Dm755 build/winplug-host.exe.so $(PREFIX)/lib/winplug/winplug-host.exe.so
	install -Dm755 build/libwinplug.so $(PREFIX)/lib/winplug/libwinplug.so
	install -Dm755 winplug $(PREFIX)/bin/winplug
	mkdir -p $(PREFIX)/share/applications
	sed 's|@BIN@|$(PREFIX)/bin|' dist/winplug.desktop > $(PREFIX)/share/applications/winplug.desktop

# Background helpers (systemd user units): pick up newly installed plugins automatically, and
# update Proton builds weekly through ProtonPlus (skipped while Wine is in use).
UNITS := $(HOME)/.config/systemd/user
services:
	mkdir -p $(UNITS)
	for u in winplug-watch.service winplug-update.service; do sed 's|@BIN@|$(PREFIX)/bin|' dist/$$u > $(UNITS)/$$u; done
	cp dist/winplug-update.timer $(UNITS)/
	systemctl --user daemon-reload
	systemctl --user enable --now winplug-watch.service winplug-update.timer
	systemctl --user restart winplug-watch.service

# Native Instruments: a launcher for Native Access plus the handler for its native-access:// login
# link. Without the handler the browser sign-in never gets back to the app.
native-access:
	sed 's|@BIN@|$(PREFIX)/bin|' dist/native-access > $(PREFIX)/bin/native-access
	chmod 755 $(PREFIX)/bin/native-access
	mkdir -p $(PREFIX)/share/applications
	sed 's|@BIN@|$(PREFIX)/bin|' dist/native-access-url.desktop > $(PREFIX)/share/applications/native-access-url.desktop
	xdg-mime default native-access-url.desktop x-scheme-handler/native-access

uninstall:
	-systemctl --user disable --now winplug-watch.service winplug-update.timer
	rm -f $(UNITS)/winplug-watch.service $(UNITS)/winplug-update.service $(UNITS)/winplug-update.timer
	rm -f $(PREFIX)/bin/winplug $(PREFIX)/bin/native-access $(PREFIX)/share/applications/winplug.desktop $(PREFIX)/share/applications/native-access-url.desktop
	rm -rf $(PREFIX)/lib/winplug $(HOME)/.vst/winplug

.PHONY: all test test-midi install services native-access uninstall clean
clean:
	rm -rf build

