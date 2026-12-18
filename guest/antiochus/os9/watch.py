#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Launch on an isolated test clone. Exit 124 on stalled progress, never stop a VM."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import time

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from agent_retry import agent_run


def progress(data, token):
    if token:
        m = re.fullmatch(rb'A9 ' + token.encode() + rb' (\d+) ([a-z0-9-]+)', data.strip())
        return (int(m[1]), m[2].decode()) if m else None
    rows = re.findall(rb'^# (?:begin (\d+) ([a-z0-9-]+)|end n=(\d+) .*?)$', data, re.M)
    if rows:
        n, name, end = rows[-1]
        return (int(end), 'done') if end else (int(n), name.decode())
    return None


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('socket')
    p.add_argument('app', help='OS 9 HFS path, or absolute Tiger path in a fresh install folder')
    p.add_argument('--agent', type=Path, default=Path(__file__).resolve().parents[3] / 'tools/agentctl.py')
    kind = p.add_mutually_exclusive_group(required=True)
    kind.add_argument('--token', help='one-use OS 9 token from macbin.py --watch')
    kind.add_argument('--classic', action='store_true')
    p.add_argument('--capture', action='store_true', help='acknowledge witness frames on Tiger')
    args = p.parse_args()
    if args.capture and not args.classic:
        p.error('capture requires Classic and a witness profile')
    if not args.classic and not re.fullmatch('[0-9a-f]{16}', args.token):
        p.error('expected a fresh 16-digit hexadecimal token')
    ctl = [sys.executable, str(args.agent), '--socket', args.socket, '--timeout', '4', '--']
    if args.classic:
        result = str(Path(args.app).parent / 'Antiochus 0001' / 'result.txt')
        if not args.app.startswith('/'):
            p.error('use an absolute path in Tiger')
        check = agent_run(ctl + ['/bin/test', '!', '-e', result], timeout=10)
        if check.returncode:
            p.error('need an empty run folder and a working Tiger agent')
        probe = ['/usr/bin/tail', '-n', '20', result]
        launch = ['/usr/bin/open', args.app]
    else:
        probe = ['/usr/bin/pbpaste']
        stale = agent_run(ctl + probe, capture_output=True, timeout=10)
        if stale.returncode == 0 and progress(stale.stdout, args.token):
            p.error('stale marker: use a fresh install on a clean clone')
        launch = ['/Ptolemy/launch', args.app]
    agent_run(ctl + launch, check=True, timeout=12)
    deadline = time.monotonic() + (100 if args.classic else 35)
    last = -1
    held = set()
    while time.monotonic() < deadline:
        time.sleep(.2)
        try:
            r = agent_run(ctl + probe, capture_output=True,
                               timeout=max(.1, min(7, deadline - time.monotonic())))
        except subprocess.TimeoutExpired:
            continue
        if args.capture and not r.returncode:
            for tag in re.findall(rb'^# hold ([0-9]{4}-[01]) x=-?\d+ y=-?\d+$',r.stdout,re.M):
                if tag in held:
                    continue
                held.add(tag)
                stem = str(Path(result).parent / tag.decode('ascii'))
                grab = agent_run(ctl + ['/usr/sbin/screencapture','-x','-t','png',stem+'.png'],timeout=8)
                if grab.returncode == 0:
                    agent_run(ctl + ['/usr/bin/touch',stem+'.ok'],check=True,timeout=8)
                else:
                    print('capture failed',stem,flush=True)
        item = progress(r.stdout, args.token) if not r.returncode else None
        if not item:
            continue
        n, name = item
        if name == 'done' and n >= last:
            print('completed', n, 'cases; check result.txt')
            return 0
        if n > last:
            print(n, name, flush=True)
            last = n
            deadline = time.monotonic() + 25
    print('last observed marker', last, 'may lag; inspect result.txt for the active case', file=sys.stderr)
    return 124


if __name__ == '__main__':
    raise SystemExit(main())
