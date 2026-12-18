#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""One invocation per fresh drive, after the owner has started the guest."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import time

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from agent_retry import agent_run

p=argparse.ArgumentParser()
p.add_argument('socket',type=Path)
p.add_argument('out',type=Path)
p.add_argument('--agent',type=Path,default=Path(__file__).resolve().parents[3]/'tools/agentctl.py')
a=p.parse_args()
a.out.mkdir(parents=True,exist_ok=True)
log=(a.out/'agent.txt').open('xb')


def run(seconds,*args):
    cmd=[sys.executable,a.agent,'--socket',a.socket,'--timeout',str(seconds),'--',*args]
    try: return agent_run(cmd,timeout=min(600,seconds+50),log=log).returncode
    except subprocess.TimeoutExpired:
        log.write(b'agent timeout; command outcome unknown\n')
        return 125


vol='/Volumes/AC1'
for _ in range(30):
    if run(5,'/bin/test','-x',vol+'/antiochus-cpu')==0: break
    time.sleep(1)
else: sys.exit('MISSING AC1 executable or guest agent')
start=time.monotonic()
code=run(540,'/bin/sh','-c',
         'cd /Volumes/AC1 && test ! -e state.bin && set -C && exec ./antiochus-cpu >state.bin')
elapsed=time.monotonic()-start
flush=run(30,'/bin/sync')
detach=run(45,'/usr/sbin/diskutil','unmount',vol)
log.close()
result={'exit':code,'seconds':elapsed,'sync':flush,'detach':detach}
(a.out/'watch.json').write_text(json.dumps(result)+'\n')
print(result)
sys.exit(int(bool(code or flush or detach)))
