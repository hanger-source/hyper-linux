# SPDX-License-Identifier: MIT
import re
from pathlib import Path
import sys

log=Path(sys.argv[1]).read_text()
clients=re.findall(r"METAL software xid=(\d+) color=\d",log)
if len(clients)!=2 or len(set(clients))!=2 or "METAL software done" not in log or "退出码 0" not in log:
    raise SystemExit("Missing X11 clients or failed guest")
if "HL surface Metal error" in log:
    raise SystemExit("Metal error")
counts=[]
for xid,expected in zip(clients,(28,18)):
    rows=re.findall(rf"result xid={xid} frame=(\d+) value=(\d+) damage=(\S+) errors=(\d+)",log)
    if not rows or int(rows[-1][1])!=expected or any(int(e) for _,_,_,e in rows):
        raise SystemExit("Missing last frame or pixel differences")
    if rows[0][2]!="834x1582+0+0" or not any(d=="830x1575+2+4" for _,_,d,_ in rows):
        raise SystemExit("Missing full or partial paint")
    if any(int(f)!=i for i,(f,*_) in enumerate(rows,1)):
        raise SystemExit("Discontinuous presentation count")
    counts.append(len(rows))
for line in log.splitlines():
    if line.startswith(("METAL software","Xpra Mac 客户端 HL surface","X11 离屏测试 已退出")):
        print(line)
print("Metal checked",*counts,"frames, no pixel differences")
