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
    winplug run setup.exe   # run an installer or program with the same Wine the plugins use
    winplug vcrun      # give prefixes Microsoft's real C++ runtime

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
- They also lack composition swap chains, DirectComposition and Direct2D layers, which JUCE 8 GUIs
  are drawn with: without them such an editor stays blank, or shows only its moving parts. The
  host stands in for all three (`src/d2d.cpp`), again at runtime and only where they are missing.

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

## Installing Windows software

Run installers and Windows programs with `winplug run` instead of plain `wine`:

    winplug run ./SomePluginSetup.exe

It uses the prefix and the Wine build your plugins use. That matters because a prefix belongs to
whichever Wine build is running in it, and installers love to leave a background service behind.

### Microsoft's C++ runtime

Wine ships its own `msvcp140.dll`, and it is missing functions that real plugins call. The symptom is
a plugin that dies on load with a line like this in `~/.cache/winplug/winplug.log`:

    wine: Call from ... to unimplemented function msvcp140.dll.??4?$basic_istream@..., aborting

Running Microsoft's installer does not fix it: it skips the files it thinks are already new enough.
`winplug vcrun` downloads the runtime from Microsoft, unpacks it and puts the real DLLs into each
prefix that still has Wine's stand-ins (replaced files are kept in `<prefix>/winplug-vcrun-backup`).
The installer does this for you, and the web UI shows an "Install it" button on prefixes that need
it. It needs `bsdtar`, `7z` or `cabextract` to unpack. `./install.sh --no-vcrun` skips it.

### Native Instruments (Native Access, Kontakt)

Works, with three things to know. Checked with Native Access 2, Kontakt 8 and a 12 GB library.

1. Install Native Access, then let winplug set up its launcher:

       winplug run ./Native-Access_2.exe
       ./install.sh          # or just: make native-access

   That installs a `native-access` command and registers it for `native-access://` links. Signing in
   happens in your normal browser, which then opens such a link to hand the login back to the app.
   Without the handler nothing happens after you sign in. Two details the launcher takes care of:
   the app has to be started by its Windows path or the running instance never receives the link,
   and its output has to go to a file because it dies ("open EISDIR") when stderr is `/dev/null`,
   which is what it gets when a browser starts it. Its log is `~/.cache/native-access.log`.

2. Start it with `native-access`, sign in, install Kontakt and your libraries. Libraries go to
   `C:\users\Public\Documents` inside the prefix unless you change that in Native Access, so make
   sure the prefix is on a disk with room.

3. Kontakt needs Microsoft's C++ runtime (see above). Without it you get "Kontakt 8 has encountered
   a major problem and has been terminated".

Kontakt then shows up in `~/.vst/winplug` by itself within half a minute; rescan in your DAW.

Native Access leaves a service running (`NTKDaemon.exe`) after you close it. It is harmless as long
as everything in the prefix uses the same Wine build, which `winplug run` and `native-access` make
sure of. If it is in the way, the web UI names it and has a "Stop it" button.

## Testing

    make test PLUGIN=~/.vst/winplug/Foo.so       # load, play a note, round-trip state
    build/testhost Foo.so --gui 10 --managed     # also open the editor for 10 s
    build/testhost Foo.so --twice --block 20000  # second instance, oversized blocks; see --hold, --reopen
    build/testhost Foo.so --gui 40 --note-at 30  # play a note while the editor is open (load a patch by hand first)
    make test-midi                               # MIDI in and out through every backend

Host and Wine output goes to `~/.cache/winplug/winplug.log`. Run a DAW with `WINEDEBUG=...` set to
get Wine traces in there.

## Not done

32-bit plugins, sysex, VST2 shell plugins, host-driven editor resizing, sharing one Wine process
between instances. See the `ponytail:` comments for the smaller shortcuts.
