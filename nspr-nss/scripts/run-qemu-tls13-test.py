#!/usr/bin/env python3
"""
Boots DinoForgeOS in QEMU (aarch64 or x86_64) via `xtask run`, waits for the
interactive shell prompt, runs `/bin/nss_tls13_test`, verifies live TLS 1.3
X.509 handshake & HTTPS response from https://example.com, and cleanly exits.
"""

import argparse
import os
import pty
import select
import shutil
import signal
import subprocess
import sys
import time


def launch_direct_qemu(repo: str, args: argparse.Namespace) -> subprocess.Popen:
    forge_dir = os.path.join(repo, "target", "forge", f"qemu-{args.arch}")
    work_dir = os.path.join(repo, "target", "nspr-nss-work", f"qemu-{args.arch}")
    os.makedirs(work_dir, exist_ok=True)

    esp_src = os.path.join(forge_dir, "esp")
    esp_dst = os.path.join(work_dir, "esp")
    if os.path.exists(esp_dst):
        shutil.rmtree(esp_dst)
    shutil.copytree(esp_src, esp_dst)

    rootfs_src = os.path.join(forge_dir, "rootfs")
    disk_img = os.path.join(work_dir, "v1-disk.img")
    xtask_bin = os.path.join(repo, "target", "debug", "xtask")
    mkfs_cmd = [xtask_bin] if os.path.exists(xtask_bin) else ["cargo", "run", "-p", "xtask", "--"]
    mkfs_cmd += ["mkfs", "--out", disk_img, "--disk-mb", str(args.disk_mb), "--rootfs", rootfs_src]
    subprocess.run(mkfs_cmd, cwd=repo, check=True)

    nvme_src = os.path.join(forge_dir, "nvme-disk.img")
    nvme_dst = os.path.join(work_dir, "nvme-disk.img")
    if not os.path.exists(nvme_dst):
        if os.path.exists(nvme_src):
            shutil.copy2(nvme_src, nvme_dst)
        else:
            with open(nvme_dst, "wb") as f:
                f.write(b"DINOFORGE_NVME_2.0_OK" + b"\x00" * (2 * 1024 * 1024 - 19))

    qemu_bin = f"/opt/homebrew/bin/qemu-system-{args.arch}"
    if not os.path.exists(qemu_bin):
        qemu_bin = f"qemu-system-{args.arch}"

    if args.arch == "aarch64":
        bios = "/opt/homebrew/share/qemu/edk2-aarch64-code.fd"
        cmd = [
            qemu_bin,
            "-accel", "hvf",
            "-machine", "virt,gic-version=3,highmem=on",
            "-cpu", "host",
            "-smp", "4",
            "-m", f"{args.ram}M",
            "-no-reboot",
            "-bios", bios,
            "-device", "virtio-scsi-pci,id=scsi0",
            "-drive", f"if=none,id=esp,format=raw,file=fat:rw:{esp_dst}",
            "-device", "scsi-hd,drive=esp,bus=scsi0.0",
            "-drive", f"if=none,id=blk0,driver=raw,snapshot=on,file.driver=file,file.filename={disk_img},file.locking=off",
            "-device", "virtio-blk-pci,drive=blk0,disable-legacy=on,disable-modern=off",
            "-drive", f"if=none,id=nvme0,driver=raw,snapshot=on,file.driver=file,file.filename={nvme_dst},file.locking=off",
            "-device", "nvme,drive=nvme0,serial=DINOFORGEARM1",
            "-netdev", "user,id=net0",
            "-device", "virtio-net-pci,netdev=net0,disable-legacy=on,disable-modern=off",
            "-display", "none",
            "-serial", "stdio",
        ]
    else:
        ovmf_code = "/opt/homebrew/share/qemu/edk2-x86_64-code.fd"
        ovmf_vars_src = os.path.join(forge_dir, "ovmf-vars.fd")
        if not os.path.exists(ovmf_vars_src):
            ovmf_vars_src = "/opt/homebrew/share/qemu/edk2-i386-vars.fd"
        ovmf_vars = os.path.join(work_dir, "ovmf-vars.fd")
        shutil.copy2(ovmf_vars_src, ovmf_vars)
        cmd = [
            qemu_bin,
            "-machine", "q35",
            "-cpu", "max",
            "-smp", "4",
            "-m", f"{args.ram}M",
            "-no-reboot",
            "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_code}",
            "-drive", f"if=pflash,format=raw,file={ovmf_vars}",
            "-drive", f"format=raw,file=fat:rw:{esp_dst}",
            "-drive", f"if=none,id=blk0,driver=raw,snapshot=on,file.driver=file,file.filename={disk_img},file.locking=off",
            "-device", "virtio-blk-pci,drive=blk0,disable-legacy=on,disable-modern=off",
            "-drive", f"if=none,id=nvme0,driver=raw,snapshot=on,file.driver=file,file.filename={nvme_dst},file.locking=off",
            "-device", "nvme,drive=nvme0,serial=DINOFORGE001",
            "-netdev", "user,id=net0",
            "-device", "virtio-net-pci,netdev=net0,disable-legacy=on,disable-modern=off",
            "-display", "none",
            "-serial", "stdio",
        ]
    return cmd


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", choices=["aarch64", "x86_64"], default="aarch64")
    parser.add_argument("--host", default="example.com")
    parser.add_argument("--port", default="443")
    parser.add_argument("--timeout", type=int, default=60)
    parser.add_argument("--ram", type=int, default=2048)
    parser.add_argument("--disk-mb", type=int, default=512)
    parser.add_argument("--via-xtask", action="store_true")
    args = parser.parse_args()

    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../.."))
    profile = f"qemu-{args.arch}"
    qemu_bin = f"/opt/homebrew/bin/qemu-system-{args.arch}"
    env = os.environ.copy()
    if os.path.exists(qemu_bin):
        env["QEMU_BIN"] = qemu_bin

    esp_ready = os.path.isdir(os.path.join(repo, "target", "forge", profile, "esp"))
    if esp_ready and not args.via_xtask:
        launch_cmd = launch_direct_qemu(repo, args)
    else:
        launch_cmd = [
            "cargo", "run", "-p", "xtask", "--", "run",
            "--profile", profile,
            "--headless",
            "--ram", str(args.ram),
            "--disk-mb", str(args.disk_mb),
            "--timeout", str(args.timeout),
        ]

    master, slave = pty.openpty()
    proc = subprocess.Popen(
        launch_cmd,
        cwd=repo,
        env=env,
        stdin=slave,
        stdout=slave,
        stderr=subprocess.STDOUT,
        preexec_fn=os.setsid,
    )
    os.close(slave)

    buf = bytearray()
    sent_cmd = False
    verified = False
    start = time.monotonic()

    try:
        while time.monotonic() - start < float(args.timeout + 10):
            r, _, _ = select.select([master], [], [], 0.2)
            if r:
                try:
                    chunk = os.read(master, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                buf.extend(chunk)
                text = buf.decode("utf-8", errors="replace")

                if not sent_cmd:
                    idx = text.find("dinoforge> accel")
                    if idx != -1 and "dinoforge> " in text[idx + 16:]:
                        cmd = f"nss_tls13_test {args.host} {args.port}\n".encode("utf-8")
                        os.write(master, cmd)
                        sent_cmd = True
                else:
                    if "TLS13_HTTPS_EXAMPLE_COM_VERIFIED" in text:
                        verified = True
                        os.write(master, b"exit\n")
                        break
                    if "[nss_tls13_test] ERROR:" in text or "spawn nss_tls13_test failed" in text or "PANIC" in text or "[FAULT]" in text:
                        drain_end = time.monotonic() + 0.8
                        while time.monotonic() < drain_end:
                            dr, _, _ = select.select([master], [], [], 0.1)
                            if dr:
                                try:
                                    dchunk = os.read(master, 4096)
                                except OSError:
                                    break
                                if dchunk:
                                    sys.stdout.buffer.write(dchunk)
                                    sys.stdout.buffer.flush()
                                    buf.extend(dchunk)
                        break
            if proc.poll() is not None:
                break
    finally:
        try:
            os.close(master)
        except OSError:
            pass
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
        except ProcessLookupError:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait()

    return 0 if verified else 1


if __name__ == "__main__":
    sys.exit(main())
