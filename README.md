# winplug

Use Windows VST2, VST3 and CLAP plugins in Linux DAWs. A small, from-scratch plugin bridge.

    git submodule update --init   # VST3 and CLAP headers
    make && make install         # needs wine (with winegcc), g++, libxcb, libX11
    winplug                      # web UI: pick plugins and Wine/Proton runner, sync

`winplug sync` finds 64-bit plugins in your Wine prefixes (`~/.wine*`, the usual `Common Files/VST3`,
`CLAP`, `VstPlugins` folders, plus any folder you add) and writes one native plugin per Windows
plugin into `~/.vst/winplug/`. Rescan in your DAW and they are there.

## How it works

    DAW ── loads ──> ~/.vst/winplug/Foo.so      native VST2 shim (src/shim.cpp)
                          │  shared memory + futex: audio, MIDI, transport, parameter cache
                          │  unix socket: everything else
                     winplug-host.exe.so          one Wine process per instance (src/host.cpp)
                          └─ Foo.dll / Foo.vst3 / Foo.clap   (src/be_*.cpp, one backend per format)

- Every Windows format is exposed as a Linux **VST2** plugin, the one format every Linux DAW loads.
- Each shim is a copy of `libwinplug.so` with its configuration stamped into it; no sidecar files.
- Editors are embedded with XEmbed, which Wine >= 9.22 supports natively. The host also tells Wine
  the window's real screen position, so clicks and popup menus land where they should.
- Stock Wine and Proton lack `IDXGIOutput::WaitForVBlank`, which freezes JUCE plugin GUIs after one
  frame. The host supplies it at runtime, so no patched Wine build is needed.

## Runners

Any Wine works: the system one, Proton builds from Steam/ProtonPlus, builds under `/opt/*/bin/wine`.
Pick a default in the UI and override it per prefix. It is per prefix rather than per plugin because
a prefix can only be served by one Wine version at a time. Switching a prefix to a different Wine
makes that Wine migrate the prefix on next load.

`winplug update-runners` (the "Update Proton" button) runs ProtonPlus's updater, unless Wine is in
use. `make autoupdate` installs a weekly systemd user timer for it.

## Testing

    make test PLUGIN=~/.vst/winplug/Foo.so       # load, play a note, round-trip state
    build/testhost Foo.so --gui 10 --managed     # also open the editor for 10 s

Host and Wine output goes to `~/.cache/winplug/winplug.log`. Run a DAW with `WINEDEBUG=...` set to
get Wine traces in there.

## Not done

32-bit plugins, sysex, VST2 shell plugins, host-driven editor resizing, sharing one Wine process
between instances. See the `ponytail:` comments for the smaller shortcuts.
