# winplug

Use Windows VST2, VST3 and CLAP plugins in Linux DAWs. A small, from-scratch plugin bridge.

    ./install.sh

That checks the build tools (it tells you what to install if something is missing), builds, installs
into `~/.local`, bridges every plugin it finds and starts two small background helpers. Re-run it to
update. `make uninstall` removes everything again.

Plugins end up in `~/.vst/winplug/`, one native plugin per Windows plugin: rescan in your DAW and they
are there. Found automatically: 64-bit plugins in your Wine prefixes (`~/.wine*`, the usual
`Common Files/VST3`, `CLAP` and `VstPlugins` folders) plus any folder you add in the UI.

    winplug            # web UI: choose plugins, pick Wine or a Proton build
    winplug sync       # scan and rewrite now
    winplug list       # show what was found

You rarely need `sync`: the `winplug-watch` service notices installed, updated or removed plugins
within half a minute. `./install.sh --no-services` skips the helpers.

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

Before a runner change is accepted, winplug checks that the runner can actually start the bridge in
that prefix; if it can't, the change is undone and the reason shown. A failed check never removes
plugins that are already bridged.

A prefix belongs to one Wine build for as long as anything is running in it, and an invisible
Windows background service is enough. If a different build than the chosen one is already running
there, winplug and the plugins use that build for the time being instead of failing; the UI says so
and offers to stop it.

Proton runs as a Windows user called `steamuser`. In a prefix made by ordinary Wine, winplug links
`users/steamuser` to your existing profile so licences, presets and settings are shared. If both
exist as real folders it stops and asks you to move one.

`winplug update-runners` (the "Update Proton" button) runs ProtonPlus's updater, unless Wine is in
use. The installer schedules it weekly.

## Testing

    make test PLUGIN=~/.vst/winplug/Foo.so       # load, play a note, round-trip state
    build/testhost Foo.so --gui 10 --managed     # also open the editor for 10 s
    build/testhost Foo.so --twice --block 20000  # second instance, oversized blocks; see --hold, --reopen

Host and Wine output goes to `~/.cache/winplug/winplug.log`. Run a DAW with `WINEDEBUG=...` set to
get Wine traces in there.

## Not done

32-bit plugins, sysex, VST2 shell plugins, host-driven editor resizing, sharing one Wine process
between instances. See the `ponytail:` comments for the smaller shortcuts.
