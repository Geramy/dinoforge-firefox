#!/usr/bin/env python3
"""
Boots DinoForgeOS in QEMU (aarch64 or x86_64) in an isolated work directory
(`target/gecko-ipc-work/qemu-{arch}`), stages `/bin/test_gecko_ipc_cubeb`,
`/apps/gecko-content/{app,manifest.toml}`, `/apps/gecko-prompt/{app,manifest.toml}`,
and shared libraries (`ld-dino.so`, `libc.so`, `libnspr4.so`, `libc++.so.1`,
`libc++abi.so.1`, `libunwind.so.1`), executes `test_gecko_ipc_cubeb`, and
verifies `GECKO_IPC_CUBEB_SANDBOX_VERIFIED`.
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


CONTENT_MANIFEST = """[app]
id = "gecko-content"
name = "Gecko Content Process"

[sandbox]
allow_paths = ["apps/gecko-content/", "lib/"]
allow_net = false
allow_devices = []
max_vmo_mib = 16
"""

PROMPT_MANIFEST = """[app]
id = "gecko-prompt"
name = "Gecko Consent Probe"

[sandbox]
allow_paths = ["apps/gecko-prompt/", "lib/"]
allow_net = false
allow_devices = []
max_vmo_mib = 4
"""


def stage_rootfs(repo: str, arch: str, rootfs_dst: str) -> None:
    test_bin = os.path.join(repo, "target", "gecko-ipc-tests", arch, "bin", "test_gecko_ipc_cubeb")
    if not os.path.isfile(test_bin):
        raise FileNotFoundError(f"Missing built test binary: {test_bin}. Run build-tests.sh first.")

    sysroot_lib = os.path.join(repo, "runtime", "sdk", "sysroot", arch, "lib")

    os.makedirs(os.path.join(rootfs_dst, "bin"), exist_ok=True)
    os.makedirs(os.path.join(rootfs_dst, "lib"), exist_ok=True)
    os.makedirs(os.path.join(rootfs_dst, "apps", "gecko-content"), exist_ok=True)
    os.makedirs(os.path.join(rootfs_dst, "apps", "gecko-prompt"), exist_ok=True)

    shutil.copy2(test_bin, os.path.join(rootfs_dst, "bin", "test_gecko_ipc_cubeb"))
    shutil.copy2(test_bin, os.path.join(rootfs_dst, "apps", "gecko-content", "app"))
    shutil.copy2(test_bin, os.path.join(rootfs_dst, "apps", "gecko-prompt", "app"))

    with open(os.path.join(rootfs_dst, "apps", "gecko-content", "manifest.toml"), "w", encoding="utf-8") as f:
        f.write(CONTENT_MANIFEST)
    with open(os.path.join(rootfs_dst, "apps", "gecko-prompt", "manifest.toml"), "w", encoding="utf-8") as f:
        f.write(PROMPT_MANIFEST)

    lib_map = {
        "ld-dino.so": "ld-dino.so",
        "libc.so": "libc.so",
        "libnspr4.so": "libnspr4.so",
        "libc++.so.1": "libc++.so.1.0",
        "libc++abi.so.1": "libc++abi.so.1.0",
        "libunwind.so.1": "libunwind.so.1.0",
    }
    for dst_name, src_name in lib_map.items():
        src_path = os.path.join(sysroot_lib, src_name)
        if not os.path.isfile(src_path):
            src_path = os.path.join(sysroot_lib, dst_name)
        shutil.copy2(src_path, os.path.join(rootfs_dst, "lib", dst_name))


def launch_isolated_qemu(repo: str, args: argparse.Namespace) -> list[str]:
    forge_dir = os.path.join(repo, "target", "forge", f"qemu-{args.arch}")
    work_dir = os.path.join(repo, "target", "gecko-ipc-work", f"qemu-{args.arch}")
    os.makedirs(work_dir, exist_ok=True)

    esp_src = os.path.join(forge_dir, "esp")
    esp_dst = os.path.join(work_dir, "esp")
    if os.path.exists(esp_dst):
        shutil.rmtree(esp_dst)
    shutil.copytree(esp_src, esp_dst)

    rootfs_src = os.path.join(forge_dir, "rootfs")
    rootfs_dst = os.path.join(work_dir, "rootfs")
    if os.path.exists(rootfs_dst):
        shutil.rmtree(rootfs_dst)
    shutil.copytree(rootfs_src, rootfs_dst, symlinks=True)

    stage_rootfs(repo, args.arch, rootfs_dst)

    disk_img = os.path.join(work_dir, "v1-disk.img")
    xtask_bin = os.path.join(repo, "target", "debug", "xtask")
    mkfs_cmd = [xtask_bin] if os.path.exists(xtask_bin) else ["cargo", "run", "-p", "xtask", "--"]
    mkfs_cmd += ["mkfs", "--out", disk_img, "--disk-mb", str(args.disk_mb), "--rootfs", rootfs_dst]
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
    parser.add_argument("--timeout", type=int, default=45)
    parser.add_argument("--ram", type=int, default=2048)
    parser.add_argument("--disk-mb", type=int, default=512)
    args = parser.parse_args()

    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../.."))
    launch_cmd = launch_isolated_qemu(repo, args)

    master, slave = pty.openpty()
    proc = subprocess.Popen(
        launch_cmd,
        cwd=repo,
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
        while time.monotonic() - start < float(args.timeout):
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
                        os.write(master, b"test_gecko_ipc_cubeb\n")
                        sent_cmd = True
                else:
                    if "GECKO_IPC_CUBEB_SANDBOX_VERIFIED" in text:
                        verified = True
                        os.write(master, b"exit\n")
                        break
                    if (
                        "Assertion failed" in text
                        or "assertion failed" in text
                        or "WaitChildProcess(" in text
                        or "spawn test_gecko_ipc_cubeb failed" in text
                        or "PANIC" in text
                        or "[FAULT]" in text
                        or "[abort]" in text
                    ):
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
