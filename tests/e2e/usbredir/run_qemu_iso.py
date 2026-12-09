#!/usr/bin/env python3
"""QEMU usb-redir 等时传输 e2e。

链路：本项目的虚拟 ISO 设备 → usbredir（TCP）→ QEMU usb-redir 虚拟设备
→ QEMU xHCI → Alpine guest → 静态 usbfs 客户端。

用法：
    python3 tests/e2e/usbredir/run_qemu_iso.py [--build-dir build_wsl2] [--iso tmp/...iso]

前置条件：WSL 里装了 qemu-system-x86_64、xorriso、cc。脚本只负责验证
usbredir ISO 流，不注册进 ctest。
"""
import argparse
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

import pexpect

PROJECT_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_ISO = PROJECT_ROOT / "tmp" / "alpine-virt-3.25.0-x86_64.iso"


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def build_guest_iso(work_dir: Path) -> Path:
    client_src = Path(__file__).resolve().parent / "guest" / "iso_client.c"
    client_bin = work_dir / "iso_client"
    subprocess.run(
        ["cc", "-O2", "-static", "-o", str(client_bin), str(client_src)],
        check=True,
    )
    iso_path = work_dir / "guest.iso"
    if iso_path.exists():
        iso_path.unlink()
    subprocess.run(
        ["xorriso", "-as", "mkisofs", "-quiet", "-o", str(iso_path), str(client_bin)],
        check=True,
    )
    return iso_path


def wait_server_ready(server: subprocess.Popen) -> None:
    deadline = time.monotonic() + 10
    assert server.stdout is not None
    while time.monotonic() < deadline:
        line = server.stdout.readline()
        if not line:
            if server.poll() is not None:
                raise RuntimeError("usbredir e2e device exited before listening")
            continue
        if line.startswith("LISTENING"):
            return
    raise RuntimeError("usbredir e2e device did not report LISTENING")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", default="build_wsl2")
    parser.add_argument("--iso", default=str(DEFAULT_ISO))
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()

    iso_path = Path(args.iso).resolve()
    if not iso_path.exists():
        print(f"missing Alpine ISO: {iso_path}", file=sys.stderr)
        return 2
    for tool in ("qemu-system-x86_64", "xorriso", "cc"):
        if shutil.which(tool) is None:
            print(f"missing host tool: {tool}", file=sys.stderr)
            return 2

    server_bin = PROJECT_ROOT / args.build_dir / "e2e_qemu_iso_device"
    if not server_bin.exists():
        print(f"missing device binary: {server_bin}\n"
              f"build it with: cmake --build {args.build_dir} --target e2e_qemu_iso_device",
              file=sys.stderr)
        return 2

    work_dir = PROJECT_ROOT / "tmp" / "qemu_iso_e2e"
    work_dir.mkdir(parents=True, exist_ok=True)
    guest_iso = build_guest_iso(work_dir)
    print(f"guest image: {guest_iso}")

    port = free_port()
    qemu_log_path = work_dir / "qemu.log"
    qemu_log = open(qemu_log_path, "w", encoding="utf-8")

    server = subprocess.Popen(
        [str(server_bin), str(port)],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    child = None
    ok = False
    try:
        wait_server_ready(server)
        print(f"usbredir device listening on 127.0.0.1:{port}")

        qemu_args = [
            "-accel", "tcg",
            "-m", "512",
            "-nographic",
            "-no-reboot",
            "-cdrom", str(iso_path),
            "-boot", "d",
            "-drive", f"file={guest_iso},media=cdrom,index=1,readonly=on",
            "-device", "qemu-xhci",
            "-device", "usb-redir,chardev=redir",
            "-chardev", f"socket,id=redir,host=127.0.0.1,port={port}",
        ]
        child = pexpect.spawn(
            "qemu-system-x86_64",
            qemu_args,
            encoding="utf-8",
            timeout=args.timeout,
            logfile=qemu_log,
        )

        child.expect("login:")
        child.sendline("root")
        child.expect(["localhost:~#", "# "])

        # guest ISO 可能落在任意一个光驱上，逐个尝试；boot ISO 挂载失败就跳过
        child.sendline(
            "mkdir -p /mnt; "
            "for d in /dev/sr1 /dev/sr2 /dev/sr0; do "
            "  mount -t iso9660 $d /mnt 2>/dev/null; "
            "  [ -x /mnt/iso_client ] && break; "
            "  umount /mnt 2>/dev/null; "
            "done; "
            "ls -l /mnt/iso_client; /mnt/iso_client; echo QEMU_ISO_EXIT:$?"
        )
        child.expect("QEMU_ISO_E2E_OK", timeout=90)
        child.expect("QEMU_ISO_EXIT:(\\d+)", timeout=30)
        exit_code = int(child.match.group(1))
        ok = exit_code == 0
        if not ok:
            print(f"guest iso client failed with exit code {exit_code}", file=sys.stderr)
        child.sendline("poweroff -f")
        child.expect(pexpect.EOF, timeout=60)
    except Exception as exc:  # noqa: BLE001 - 脚本级失败统一报告日志
        print(f"QEMU ISO e2e failed: {exc}", file=sys.stderr)
        if child is not None:
            child.close(force=True)
    finally:
        qemu_log.close()
        if server.poll() is None:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
        if server.stdout is not None:
            server_output = server.stdout.read()
            if server_output:
                print("---- usbredir device output ----")
                print(server_output)
                print("------------------------------")

    if ok:
        print("QEMU ISO e2e passed")
        return 0
    print(f"---- qemu log tail ({qemu_log_path}) ----", file=sys.stderr)
    try:
        lines = qemu_log_path.read_text(encoding="utf-8", errors="replace").splitlines()
        print("\n".join(lines[-80:]), file=sys.stderr)
    except OSError:
        pass
    return 1


if __name__ == "__main__":
    sys.exit(main())
