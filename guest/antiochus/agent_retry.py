# SPDX-License-Identifier: GPL-2.0-or-later
"""Retry only the agent's pre-dispatch refusal. A lost reply never means retry."""
import subprocess
import sys
import time

BUSY=b'another command is active; disconnect its client to cancel\n'
REJECT=b'Ptolemy agent rejected/aborted command.\n'


def agent_run(argv,*,timeout,check=False,capture_output=False,log=None):
    deadline=time.monotonic()+timeout
    for attempt in range(16):
        left=deadline-time.monotonic()
        if left<=0: raise subprocess.TimeoutExpired(argv,timeout)
        p=subprocess.run(argv,timeout=left,capture_output=True)
        if log is not None: log.write(p.stdout+p.stderr)
        if (p.returncode!=125 or p.stdout!=BUSY or p.stderr!=REJECT or
                attempt==15 or deadline-time.monotonic()<=2):
            break
        time.sleep(2)
    if not capture_output and log is None:
        sys.stdout.buffer.write(p.stdout)
        sys.stderr.buffer.write(p.stderr)
    if check: p.check_returncode()
    return p
