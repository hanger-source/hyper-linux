# SPDX-License-Identifier: MIT
"""Retain only graphics counters and the EGL test results from the isolated run."""
from pathlib import Path
import re
import sys

log = Path(sys.argv[1]).read_text()
if "METAL readback complete" not in log or "X11 离屏测试 已退出，退出码 0" not in log:
    raise SystemExit("Guest did not complete")
if any(f"HL pack {route} " in log for route in ("unavailable","noPack","noMap","noRead")) or "METAL pixel comparison" not in log:
    raise SystemExit("Buffer mapping or pixel comparison failed")
# The WebGL invalid-format case must go to the original entry point.
if "HL pack direct 1" in log:
    if ("HL pack direct 2" in log or
            not re.search(r"METAL WebGL case=2 [^\n]*\nHL pack direct 1\nMETAL WebGL case=3 error=500/500 ",log)):
        raise SystemExit("Unexpected direct read")
for route in ("rgba","bgra","application","allocated","released","clipped","es2","noerror","output","requested","webgl"):
    if f"HL pack {route} " not in log:
        raise SystemExit(f"Missing {route} exercise")
for version in (2,3):
    for no_error in (0,1):
        if f"METAL alternate {version} noerror={no_error}" not in log:
            raise SystemExit("Missing alternate context")
if "METAL WebGL pixels and validation matched" not in log or "HL pack requested 2" not in log:
    raise SystemExit("Missing restricted or optional extension check")
for line in log.splitlines():
    if line.startswith(("METAL ", "HL pack ", "X11 离屏测试 已退出")):
        print(line)
runs = re.findall(r"METAL OSR round=(\d+) mode=(\d+) n=(\d+) wall_us=(\d+) cpu_us=(\d+)",log)
samples = {(int(r),int(m)): (int(n), int(wall),int(cpu)) for r,m,n,wall,cpu in runs}
for r,target in enumerate(("pbuffer","RGBA8 framebuffer")):
    for m,fmt in enumerate(("RGBA","BGRA"),1):
        n,wall,cpu=samples[r,m]
        n2,wall2,cpu2=samples[r,m+2]
        if n!=n2 or not n:
            raise SystemExit("Unequal workload")
        print(f"{target} {fmt} CPU {cpu} -> {cpu2} us, elapsed {wall} -> {wall2} us")
