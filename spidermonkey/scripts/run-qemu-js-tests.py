#!/usr/bin/env python3
"""Boot isolated DinoForgeOS QEMU instances (aarch64 / x86_64) and run live
SpiderMonkey (`js`) ES2024+ICU, Ion JIT W^X, and Wasm/Wasm-trap verification.
"""

from __future__ import annotations

import argparse
import os
import platform
import select
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path


def find_ovmf_code() -> Path:
    for p in (
        "/opt/homebrew/share/qemu/edk2-x86_64-code.fd",
        "/usr/local/share/qemu/edk2-x86_64-code.fd",
        "/usr/share/edk2/ovmf/OVMF_CODE.fd",
        "/usr/share/OVMF/OVMF_CODE.fd",
    ):
        if os.path.exists(p):
            return Path(p)
    raise FileNotFoundError("Could not locate OVMF/edk2-x86_64-code.fd")


def find_aavmf_code() -> Path:
    for p in (
        "/opt/homebrew/share/qemu/edk2-aarch64-code.fd",
        "/usr/local/share/qemu/edk2-aarch64-code.fd",
        "/usr/share/AAVMF/AAVMF_CODE.fd",
        "/usr/share/qemu-efi-aarch64/QEMU_EFI.fd",
    ):
        if os.path.exists(p):
            return Path(p)
    raise FileNotFoundError("Could not locate AAVMF/edk2-aarch64-code.fd")


def sync_file(src: Path, dst: Path, mode: int | None = None) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)
    if mode is not None:
        os.chmod(dst, mode)


def prepare_work_dir(repo: Path, arch: str, disk_mb: int) -> Path:
    forge_dir = repo / "target" / "forge" / f"qemu-{arch}"
    if not (forge_dir / "esp").is_dir() or not (forge_dir / "rootfs").is_dir():
        raise FileNotFoundError(
            f"Missing base profile artifacts in {forge_dir}; run `cargo run -p xtask -- build --profile qemu-{arch}` first."
        )

    js_bin = repo / "ports" / "firefox" / "spidermonkey" / "out" / arch / "js"
    if not js_bin.is_file():
        raise FileNotFoundError(f"Missing SpiderMonkey binary at {js_bin}")

    work_dir = repo / "target" / "gkq2-work" / f"qemu-{arch}"
    work_dir.mkdir(parents=True, exist_ok=True)

    # Refresh rootfs cleanly in isolated work directory.
    rootfs = work_dir / "rootfs"
    if rootfs.exists():
        shutil.rmtree(rootfs)
    shutil.copytree(forge_dir / "rootfs", rootfs, symlinks=True)

    # Copy ESP cleanly if missing.
    esp_dst = work_dir / "esp"
    if esp_dst.exists():
        shutil.rmtree(esp_dst)
    shutil.copytree(forge_dir / "esp", esp_dst, symlinks=True)

    for fname in ("ovmf-vars.fd", "nvme-disk.img"):
        src = forge_dir / fname
        if src.is_file():
            sync_file(src, work_dir / fname)

    # Sync C/C++ runtime dynamic libraries from sysroot into rootfs/lib.
    sysroot_lib = repo / "runtime" / "sdk" / "sysroot" / arch / "lib"
    lib_dst = rootfs / "lib"
    sync_file(sysroot_lib / "ld-dino.so", lib_dst / "ld-dino.so", 0o755)
    sync_file(sysroot_lib / "libc.so", lib_dst / "libc.so", 0o755)
    sync_file(sysroot_lib / "libc++.so.1.0", lib_dst / "libc++.so.1", 0o755)
    sync_file(sysroot_lib / "libc++abi.so.1.0", lib_dst / "libc++abi.so.1", 0o755)
    sync_file(sysroot_lib / "libunwind.so.1.0", lib_dst / "libunwind.so.1", 0o755)

    # Stage SpiderMonkey shell and JS tests.
    sync_file(js_bin, rootfs / "bin" / "js", 0o755)
    tests_src = repo / "ports" / "firefox" / "js-tests"
    tests_dst = rootfs / "tests"
    tests_dst.mkdir(parents=True, exist_ok=True)
    for test_file in sorted(tests_src.glob("*.js")):
        sync_file(test_file, tests_dst / test_file.name, 0o644)

    disk_img = work_dir / "v1-disk.img"
    subprocess.run(
        [
            "cargo",
            "run",
            "-p",
            "xtask",
            "--",
            "mkfs",
            "--rootfs",
            str(rootfs),
            "--out",
            str(disk_img),
            "--disk-mb",
            str(disk_mb),
        ],
        cwd=repo,
        check=True,
    )
    return work_dir


def launch_qemu(work_dir: Path, arch: str, ram_mb: int) -> subprocess.Popen[bytes]:
    esp_dir = work_dir / "esp"
    disk_img = work_dir / "v1-disk.img"
    nvme_img = work_dir / "nvme-disk.img"

    if arch == "x86_64":
        qemu_bin = (
            os.environ.get("QEMU_BIN")
            or ("/opt/homebrew/bin/qemu-system-x86_64" if os.path.exists("/opt/homebrew/bin/qemu-system-x86_64") else None)
            or shutil.which("qemu-system-x86_64")
        )
        ovmf_code = find_ovmf_code()
        ovmf_vars = work_dir / "ovmf-vars.fd"
        cmd = [
            qemu_bin,
            "-machine", "q35",
            "-cpu", "max",
            "-smp", "2",
            "-m", f"{ram_mb}M",
            "-no-reboot",
            "-display", "none",
            "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_code}",
            "-drive", f"if=pflash,format=raw,file={ovmf_vars}",
            "-drive", f"format=raw,file=fat:rw:{esp_dir}",
            "-drive", f"if=none,id=blk0,format=raw,file={disk_img}",
            "-device", "virtio-blk-pci,drive=blk0,disable-legacy=on,disable-modern=off",
        ]
        if nvme_img.is_file():
            cmd += [
                "-drive", f"if=none,id=nvme0,format=raw,file={nvme_img}",
                "-device", "nvme,drive=nvme0,serial=DINOFORGE001",
            ]
        cmd += [
            "-device", "virtio-keyboard-pci,disable-legacy=on,disable-modern=off",
            "-device", "virtio-tablet-pci,disable-legacy=on,disable-modern=off",
            "-vga", "none",
            "-device", "virtio-gpu-pci,disable-legacy=on,disable-modern=off",
            "-serial", "stdio",
        ]
    elif arch == "aarch64":
        qemu_bin = (
            os.environ.get("QEMU_BIN")
            or ("/opt/homebrew/bin/qemu-system-aarch64" if os.path.exists("/opt/homebrew/bin/qemu-system-aarch64") else None)
            or shutil.which("qemu-system-aarch64")
        )
        aavmf_code = find_aavmf_code()
        is_mac_arm64 = platform.system() == "Darwin" and platform.machine() == "arm64"
        cmd = [qemu_bin]
        if is_mac_arm64:
            cmd += ["-accel", "hvf", "-machine", "virt,gic-version=3,highmem=on", "-cpu", "host"]
        else:
            cmd += ["-machine", "virt,gic-version=3", "-cpu", "cortex-a72"]
        cmd += [
            "-smp", "2",
            "-m", f"{ram_mb}M",
            "-no-reboot",
            "-display", "none",
            "-bios", str(aavmf_code),
            "-device", "virtio-scsi-pci,id=scsi0",
            "-drive", f"if=none,id=esp,format=raw,file=fat:rw:{esp_dir}",
            "-device", "scsi-hd,drive=esp,bus=scsi0.0",
            "-drive", f"if=none,id=blk0,format=raw,file={disk_img}",
            "-device", "virtio-blk-pci,drive=blk0,disable-legacy=on,disable-modern=off",
        ]
        if nvme_img.is_file():
            cmd += [
                "-drive", f"if=none,id=nvme0,format=raw,file={nvme_img}",
                "-device", "nvme,drive=nvme0,serial=DINOFORGEARM1",
            ]
        cmd += [
            "-device", "virtio-keyboard-pci,disable-legacy=on,disable-modern=off",
            "-device", "virtio-tablet-pci,disable-legacy=on,disable-modern=off",
            "-vga", "none",
            "-device", "virtio-gpu-pci,disable-legacy=on,disable-modern=off",
            "-serial", "stdio",
        ]
    else:
        raise ValueError(f"Unsupported arch: {arch}")

    return subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        start_new_session=True,
    )


def kill_proc_group(proc: subprocess.Popen[bytes]) -> None:
    try:
        pgid = os.getpgid(proc.pid)
        os.killpg(pgid, signal.SIGTERM)
        proc.wait(timeout=3)
    except Exception:
        try:
            pgid = os.getpgid(proc.pid)
            os.killpg(pgid, signal.SIGKILL)
        except Exception:
            pass
        try:
            proc.kill()
            proc.wait(timeout=2)
        except Exception:
            pass


def run_arch_tests(repo: Path, arch: str, timeout_s: int, ram_mb: int, disk_mb: int) -> bool:
    print(f"=== Preparing isolated QEMU environment for {arch} ===", flush=True)
    work_dir = prepare_work_dir(repo, arch, disk_mb)

    tests = [
        ("js --version", "SM_VERSION_DONE"),
        ("js /tests/es2024_and_icu.js", "PASS es2024_and_icu"),
        ("js --ion-eager /tests/ion_jit_wx.js", "PASS ion_jit_wx"),
        ("js /tests/wasm_and_traps.js", "PASS wasm_and_traps"),
        ("js --ion-eager /tests/wasm_and_traps.js", "PASS wasm_and_traps"),
    ]

    print(f"=== Booting QEMU ({arch}, timeout={timeout_s}s) ===", flush=True)
    proc = launch_qemu(work_dir, arch, ram_mb)
    assert proc.stdout is not None and proc.stdin is not None
    fd = proc.stdout.fileno()
    buf = bytearray()
    deadline = time.monotonic() + timeout_s
    boot_ready = False
    test_idx = -1
    cmd_start_pos = 0
    all_passed = False

    fatal_markers = ("PANIC", "[FAULT]", "MOZ_CRASH", "Segmentation fault", "Unhandled user fault")

    try:
        while time.monotonic() < deadline:
            remaining = max(0.05, min(0.5, deadline - time.monotonic()))
            rlist, _, _ = select.select([fd], [], [], remaining)
            if rlist:
                chunk = os.read(fd, 4096)
                if not chunk:
                    break
                buf.extend(chunk)
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()

                text = buf.decode("utf-8", errors="replace")

                if not boot_ready:
                    idx = text.find("dinoforge> accel")
                    if idx != -1 and "dinoforge> " in text[idx + 16:]:
                        boot_ready = True
                        test_idx = 0
                        cmd_start_pos = len(text)
                        cmd = tests[test_idx][0] + "\n"
                        proc.stdin.write(cmd.encode("utf-8"))
                        proc.stdin.flush()
                    continue

                segment = text[cmd_start_pos:]
                for bad in fatal_markers:
                    if bad in segment:
                        print(f"\n[ERROR] Fatal marker {bad!r} detected during `{tests[test_idx][0]}`", flush=True)
                        return False

                expected_marker = tests[test_idx][1]
                done_prompt = False
                if test_idx == 0:
                    # Wait for prompt after js --version output.
                    if "dinoforge> " in segment and "JavaScript-C" in segment:
                        done_prompt = True
                    elif "dinoforge> " in segment and "SM_" not in segment and len(segment.strip()) > len(tests[0][0]) + 5:
                        done_prompt = True
                else:
                    marker_pos = segment.find(expected_marker)
                    if marker_pos != -1 and "dinoforge> " in segment[marker_pos:]:
                        done_prompt = True

                if done_prompt:
                    test_idx += 1
                    if test_idx >= len(tests):
                        all_passed = True
                        break
                    cmd_start_pos = len(text)
                    cmd = tests[test_idx][0] + "\n"
                    proc.stdin.write(cmd.encode("utf-8"))
                    proc.stdin.flush()
            elif proc.poll() is not None:
                break
    finally:
        kill_proc_group(proc)

    if not all_passed:
        print(f"\n[ERROR] Timed out or failed on {arch} (boot_ready={boot_ready}, test_idx={test_idx})", flush=True)
    else:
        print(f"\n=== ALL QEMU SPIDERMONKEY TESTS PASSED ON {arch} ===", flush=True)
    return all_passed


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", choices=["aarch64", "x86_64", "both"], default="both")
    parser.add_argument("--timeout", type=int, default=90)
    parser.add_argument("--ram", type=int, default=1024)
    parser.add_argument("--disk-mb", type=int, default=512)
    args = parser.parse_args()

    repo = Path(__file__).resolve().parents[4]
    arches = ["aarch64", "x86_64"] if args.arch == "both" else [args.arch]
    for arch in arches:
        if not run_arch_tests(repo, arch, args.timeout, args.ram, args.disk_mb):
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
