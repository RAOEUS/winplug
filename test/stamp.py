#!/usr/bin/env python3
"""stamp.py FORMAT PLUGIN OUT.so: bridge one plugin file by hand, for tests.

Uses this repo's build, the first Wine prefix and the configured runner, like `winplug sync` would."""
import importlib.machinery, importlib.util, os, sys
here = os.path.dirname(os.path.abspath(__file__))
loader = importlib.machinery.SourceFileLoader("winplug", os.path.join(here, "..", "winplug"))
wp = importlib.util.module_from_spec(importlib.util.spec_from_loader("winplug", loader))
loader.exec_module(wp)

fmt, plugin, out = sys.argv[1:4]
cfg = wp.load_config()
prefix = wp.prefixes(cfg)[0]
avail = wp.runners()
wine = avail[wp.runner_for(cfg, prefix, avail)]
data = wp.stamped_shim((wp.LIB / "libwinplug.so").read_bytes(), os.path.basename(plugin), fmt, 0, os.path.abspath(plugin), prefix, wine)
with open(out, "wb") as f:
    f.write(data)
