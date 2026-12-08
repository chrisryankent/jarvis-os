#!/usr/bin/env python3
"""Drives a headless Kryzen OS test VM through its QEMU monitor socket.

The VM is started with:
    -monitor unix:$KVM_MON,server,nowait  -serial file:$KVM_DIR/serial.log
(KVM_MON defaults to /tmp/jt-tm.sock: AF_UNIX paths must stay under 108 bytes;
KVM_DIR defaults to the current directory). Usage:

    drive.py key ret ctrl-alt-t        send keys (QEMU sendkey names)
    drive.py type 'apt update\\n'       type text (\\n = Enter)
    drive.py shot NAME                 screenshot -> $KVM_DIR/NAME.png
    drive.py wait TEXT SECONDS [OFF]   wait until TEXT is in serial.log (after byte OFF)
    drive.py size                      serial.log size (an OFF for wait)
    drive.py mon COMMAND               any monitor command (quit ...)
"""
import os
import socket
import subprocess
import sys
import time

MON = os.environ.get("KVM_MON", "/tmp/jt-tm.sock")
DIR = os.environ.get("KVM_DIR", os.getcwd())
LOG = os.path.join(DIR, "serial.log")

KEYS = {' ': 'spc', '-': 'minus', '=': 'equal', '/': 'slash', '.': 'dot', ',': 'comma', ':': 'shift-semicolon',
        ';': 'semicolon', '\n': 'ret', '_': 'shift-minus', '"': 'shift-apostrophe', "'": 'apostrophe',
        '>': 'shift-dot', '<': 'shift-comma', '|': 'shift-backslash', '&': 'shift-7', '*': 'shift-8',
        '%': 'shift-5', '(': 'shift-9', ')': 'shift-0', '+': 'shift-equal', '?': 'shift-slash',
        '~': 'shift-grave_accent', '$': 'shift-4', '#': 'shift-3', '!': 'shift-1', '@': 'shift-2',
        '[': 'bracket_left', ']': 'bracket_right', '\\': 'backslash'}


def mon(cmd):
    s = socket.socket(socket.AF_UNIX)
    s.connect(MON)
    s.settimeout(2)
    try:
        s.recv(4096)
    except OSError:
        pass
    s.sendall((cmd + '\n').encode())
    time.sleep(0.3)
    try:
        out = s.recv(65536).decode(errors='replace')
    except OSError:
        out = ''
    s.close()
    return out


def type_text(t):
    for c in t:
        k = KEYS.get(c)
        if k is None:
            k = ('shift-' + c.lower()) if c.isupper() else c
        mon('sendkey ' + k)
        time.sleep(0.04)


def shot(name):
    ppm = os.path.join(DIR, name + '.ppm')
    png = os.path.join(DIR, name + '.png')
    mon('screendump ' + ppm)
    time.sleep(1)
    subprocess.run(['convert', ppm, png], check=False)
    if os.path.exists(ppm):
        os.remove(ppm)
    print(png)


def wait(text, timeout, after=0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with open(LOG, errors='replace') as f:
                if text in f.read()[after:]:
                    print('found', text)
                    return
        except FileNotFoundError:
            pass
        time.sleep(2)
    print('TIMEOUT waiting for', text)


def main(a):
    if a[0] == 'mon':
        print(mon(' '.join(a[1:])))
    elif a[0] == 'key':
        for k in a[1:]:
            mon('sendkey ' + k)
            time.sleep(0.2)
    elif a[0] == 'type':
        type_text(a[1].replace('\\n', '\n'))
    elif a[0] == 'shot':
        shot(a[1])
    elif a[0] == 'wait':
        wait(a[1], int(a[2]), int(a[3]) if len(a) > 3 else 0)
    elif a[0] == 'size':
        print(os.path.getsize(LOG))


if __name__ == '__main__':
    main(sys.argv[1:])
