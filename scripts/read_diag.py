# -*- coding: utf-8 -*-
"""
WX50 RITUAL OS — 只读运行日志与配置诊断脚本
"""

import os
import socket
import sys
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'Sony-PMCA-RE'))

from pmca.commands.usb import updaterShellCommand
from pmca.platform.backend.usb import UsbPlatformBackend


def run_shell(backend, cmds):
    s1, s2 = socket.socketpair()
    out = bytearray()

    def feeder():
        try:
            s2.sendall(cmds.encode('utf-8'))
            s2.settimeout(20.0)
            while True:
                try:
                    c = s2.recv(4096)
                except socket.timeout:
                    break
                if not c:
                    break
                out.extend(c)
        finally:
            try:
                s2.close()
            except Exception:
                pass

    t = threading.Thread(target=feeder, daemon=True)
    t.start()
    try:
        backend.interactiveShell(s1)
    finally:
        try:
            s1.close()
        except Exception:
            pass
    t.join(timeout=5)
    return out.decode('latin1', errors='replace')


def on_complete(device):
    backend = UsbPlatformBackend(device)
    backend.start()
    try:
        cmds = (
            'echo "=== /setting/ritual_hook.log ==="\n'
            'if [ -f /setting/ritual_hook.log ]; then cat /setting/ritual_hook.log; else echo "(none)"; fi\n'
            'echo "=== /setting/ritual_ui.cfg ==="\n'
            'if [ -f /setting/ritual_ui.cfg ]; then cat /setting/ritual_ui.cfg; else echo "(none)"; fi\n'
            'echo "=== /proc/cpuinfo ==="\n'
            'cat /proc/cpuinfo\n'
            'exit\n'
        )
        print(run_shell(backend, cmds), flush=True)
    finally:
        backend.stop()


if __name__ == '__main__':
    fdat_path = os.path.join(ROOT, 'DSC-WX50_updatershell.fdat')
    if not os.path.exists(fdat_path):
        print(f'ERROR: 未找到 {fdat_path}')
        sys.exit(1)
    with open(fdat_path, 'rb') as f:
        updaterShellCommand(model=None, fdatFile=f, driverName='native', complete=on_complete)
