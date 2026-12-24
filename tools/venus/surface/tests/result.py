# SPDX-License-Identifier: MIT
"""Check actual guest, GPU worker and Xpra observations from the private run."""
import re
import sys
from pathlib import Path

data = Path(sys.argv[1]).read_text()

def require(ok, reason):
    if not ok:
        raise SystemExit(reason)

for message in (
    "HL surface complete checks=44 failed=0",
    "HL surface composite x=160 errors=0",
    "HL surface composite x=-32 errors=0",
    "HL surface attached 32",
    "METAL sent=39 X_changed=0",
    "METAL peer exited without EGL teardown, X window remains",
    "METAL owner releasing peer XID",
    "METAL EGL terminated",
    "退出码 0",
):
    require(message in data, "Missing " + message)
require("image-to-buffer" not in data, "Unexpected readback")
require(data.count("verified=1") == 15 and "verified=0" not in data, "Unverified import")
require(data.count("marker(row4,row235)=1,0") == 2, "Composite orientation mismatch")
require(data.count("METAL GLES renderer=ANGLE (Apple, Vulkan") == 2, "Expected two ANGLE clients")
require(re.search(r"layout chain=3 .*hidden=1.*layout chain=3 .*hidden=0", data, re.S), "Unmap or remap missing")
owners = dict(re.findall(r"METAL scene (?:child|peer)=(\d+) parent=(\d+)", data))
require(len(owners) == 4 and len(set(owners.values())) == 3, "Wrong X11 scene")
observed = re.findall(r"check chain=(\d+) xid=(\d+) parent=(\d+) view=(\d+) size=(\d+x\d+)", data)
for chain, child, parent, view, size in observed:
    require(owners.get(child) == parent == view, "Frame routed to wrong NSView")
require(len({(chain, child) for chain, child, *_ in observed}) == 5, "Chain ownership failed")
require({s for *_, s in observed} == {"320x192", "272x160"}, "Resize missing")
counts = re.findall(r"retired chain=\d+ frames=(\d+) remaining=(\d+)", data)
require(sorted(int(n) for n,_ in counts) == [5,8,8,11,12] and counts[-1][1] == "0", "Retirement mismatch")
require(data.find("frames=5 remaining=") < data.index("owner releasing peer XID"), "Stale peer layer")
for line in data.splitlines():
    if line.startswith(("GPU HL surface ", "Xpra Mac 客户端 HL surface ", "METAL ", "X11 离屏测试 已退出")):
        print(line)
print("verified 44 presentations, 2 composites, 5 retired chains, 0 recorded readback regions")
