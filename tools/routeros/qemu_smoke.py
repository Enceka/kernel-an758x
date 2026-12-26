#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Boot a disposable ARM64 RAMBoot image and capture the RouterOS console."""

import argparse
import os
import pty
import re
import secrets
import select
import subprocess
import time
import tty

COMMANDS = (
    # The ARM64 image starts with identity arm64. Relogin under the test name.
    '/system/identity/set name=MikroTik',
    '/quit',
    '/system/resource/print',
    '/system/license/print',
    '/interface/ethernet/print',
    '/system/shell cmd="lsmod; uname -a; df -h"',
)
LINK_PROBE = (
    '/system/shell cmd="ip link set eth0 up; ip addr add 10.0.2.15/24 dev eth0; '
    'ip link show eth0; ping -c 2 10.0.2.2"'
)
ANSI = re.compile(rb'\x1b\[[0-?]*[ -/]*[@-~]')
PROMPT = rb'\[admin@[^\]]+\]\s*(?:/[^>]*?)?>\s*$'


def run_console(proc, master, log, timeout, probe_link):
    deadline = time.monotonic() + timeout
    pending = b''
    commands = list(COMMANDS)
    if probe_link:
        commands.insert(-1, LINK_PROBE)
    previous = None
    logged_in = False
    password_set = False
    password = secrets.token_urlsafe(18).encode() + b'7aA'
    while time.monotonic() < deadline:
        if not select.select([master], [], [], 1)[0]:
            if proc.poll() is not None:
                break
            continue
        try:
            data = os.read(master, 8192)
        except OSError:
            if proc.poll() is None:
                raise
            break
        if not data:
            break
        log.write(data)
        pending = (pending + data)[-8192:]
        screen = ANSI.sub(b'', pending).rstrip()
        if b'Kernel panic' in screen:
            raise RuntimeError('kernel panic')
        if screen.endswith(b'Login:'):
            logged_in = screen.endswith(b'MikroTik Login:')
            reply = b'admin'
        elif re.search(rb'(?:new|repeat|confirm).*password.*:$', screen, re.I):
            password_set = True
            reply = password
        elif screen.endswith(b'Password:'):
            reply = password if password_set else b''
        elif b'press "Enter" to continue' in screen:
            reply = b''
        elif re.search(rb'(?:license|software license).*\[Y/n\].*$', screen, re.I):
            reply = b'n'
        elif re.search(PROMPT, screen):
            # RouterOS repaints the prompt while echoing each command.
            if select.select([master], [], [], 0.5)[0]:
                continue
            if previous == LINK_PROBE and b'2 packets received' not in screen:
                raise RuntimeError('QEMU gateway probe failed')
            if previous == '/interface/ethernet/print' and b'MAC-ADDRESS' not in screen:
                print('WARNING: no RouterOS Ethernet rows reported')
            if not commands:
                if not logged_in:
                    raise RuntimeError('MikroTik login prompt missing')
                if b'Linux ' not in pending or b'Filesystem' not in pending:
                    raise RuntimeError('missing uname or df output')
                return
            previous = commands.pop(0)
            reply = previous.encode()
        else:
            continue
        os.write(master, reply + b'\r')
        pending = b''
    raise RuntimeError('console closed or timed out before all commands completed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', required=True)
    parser.add_argument('--initrd', required=True)
    parser.add_argument('--log', required=True)
    parser.add_argument('--probe-link', action='store_true',
                        help='Configure eth0 in the guest and ping the QEMU user gateway')
    parser.add_argument('--timeout', type=int, default=180)
    args = parser.parse_args()
    qemu = [
        'qemu-system-aarch64', '-M', 'virt', '-cpu', 'cortex-a53',
        '-m', '512M', '-smp', '4', '-nographic', '-monitor', 'none',
        '-no-reboot', '-kernel', args.kernel, '-initrd', args.initrd,
        '-append', 'console=ttyAMA0 brd.max_part=8 ignore_loglevel',
        '-netdev', 'user,id=n0', '-device', 'virtio-net-pci,netdev=n0',
    ]
    master, slave = pty.openpty()
    tty.setraw(slave)
    with open(args.log, 'wb', buffering=0) as log:
        proc = subprocess.Popen(qemu, stdin=slave, stdout=slave, stderr=slave)
        os.close(slave)
        try:
            run_console(proc, master, log, args.timeout, args.probe_link)
        finally:
            proc.terminate()
            proc.wait()
            os.close(master)


if __name__ == '__main__':
    main()
