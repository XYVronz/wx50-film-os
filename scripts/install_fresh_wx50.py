# -*- coding: utf-8 -*-
"""
WX50 RITUAL OS v8.0 — 全新同型号 Sony DSC-WX50 一键零刷机安全部署脚本

使用前请确认：
  1. 已将 Sony-PMCA-RE 克隆到仓库根目录 Sony-PMCA-RE/
  2. 已将 DSC-WX50_updatershell.fdat 放在仓库根目录
  3. 相机开机通过 USB 连接电脑（Mass Storage 大容量存储模式），屏幕弹出确认时按 OK
"""

import io
import os
import socket
import sys
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'Sony-PMCA-RE'))

from pmca.commands.usb import updaterShellCommand
from pmca.platform.backend.usb import UsbPlatformBackend

DMODE_CONTENT = b'3\n'
ENV_CONTENT = b'PATH=/setting/bin:/sbin:/bin:/usr/sbin:/usr/bin\n'
IM_WRAPPER_V2 = (
    b'#!/bin/sh\n'
    b'mount -t tmpfs -o size=16M tmpfs /mnt 2>/dev/null\n'
    b'if [ -f /setting/libritual_hook.so ] && LD_PRELOAD=/setting/libritual_hook.so /bin/true 2>/dev/null; then\n'
    b'    LD_PRELOAD=/setting/libritual_hook.so exec /usr/bin/im.elf "$@"\n'
    b'fi\n'
    b'exec /usr/bin/im.elf "$@"\n'
)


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


def find_hook_so():
    for rel in (os.path.join('build', 'libritual_hook.so'), os.path.join('prebuilt', 'libritual_hook.so')):
        p = os.path.join(ROOT, rel)
        if os.path.exists(p):
            return p
    return None


def on_complete(device):
    print('\n=== FRESH INSTALL: WX50 RITUAL OS v8.0 ===', flush=True)
    backend = UsbPlatformBackend(device)
    backend.start()
    try:
        print(run_shell(backend, 'mkdir -p /setting/mode /setting/bin\nexit\n'), flush=True)

        so_path = find_hook_so()
        if not so_path:
            print('ERROR: 未找到 libritual_hook.so (请检查 prebuilt/ 或 build/ 目录)', flush=True)
            return
        print(f'Uploading {so_path} ({os.path.getsize(so_path)} bytes) -> /setting/libritual_hook.so ...', flush=True)
        with open(so_path, 'rb') as f:
            backend.writeFile('/setting/libritual_hook.so', f)

        pretest = (
            'chmod 755 /setting/libritual_hook.so\n'
            'echo "=== PRETEST LD_PRELOAD on /bin/true ==="\n'
            'LD_PRELOAD=/setting/libritual_hook.so /bin/true\n'
            'echo "PRETEST_EXIT=$?"\n'
            'exit\n'
        )
        res = run_shell(backend, pretest)
        print(res, flush=True)

        if 'PRETEST_EXIT=0' not in res:
            print('PRETEST FAILED! 目标机动态库不兼容，已自动清理并中止，原机零改动！', flush=True)
            run_shell(backend, 'rm -f /setting/libritual_hook.so\nsync\nexit\n')
            return

        backend.writeFile('/setting/mode/dmode', io.BytesIO(DMODE_CONTENT))
        backend.writeFile('/setting/env.txt', io.BytesIO(ENV_CONTENT))
        backend.writeFile('/setting/bin/im.elf', io.BytesIO(IM_WRAPPER_V2))

        verify = (
            'chmod 755 /setting/bin/im.elf\n'
            'sync\n'
            'ls -la /setting/mode/dmode /setting/env.txt /setting/bin/im.elf /setting/libritual_hook.so\n'
            'cat /setting/bin/im.elf\n'
            'exit\n'
        )
        print(run_shell(backend, verify), flush=True)
        print('=== INSTALL COMPLETE & PRETEST PASSED! ===', flush=True)
        print('请将 sdcard_kit\\MFILM 复制到 SD 卡根目录后拔线重启相机！', flush=True)
    finally:
        backend.stop()
        print('Stopped cleanly.', flush=True)


if __name__ == '__main__':
    fdat_path = os.path.join(ROOT, 'DSC-WX50_updatershell.fdat')
    if not os.path.exists(fdat_path):
        print(f'ERROR: 请先使用 Sony-PMCA-RE 生成 {fdat_path}')
        sys.exit(1)
    with open(fdat_path, 'rb') as f:
        updaterShellCommand(model=None, fdatFile=f, driverName='native', complete=on_complete)
