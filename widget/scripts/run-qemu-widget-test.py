#!/usr/bin/env python3
"""
Boots DinoForgeOS in QEMU (aarch64 or x86_64) in an isolated work directory
(`target/gkq4-work/qemu-{arch}`), stages `/bin/test_widget_qemu` and shared
libraries (`ld-dino.so`, `libc.so`, `libc++.so.1`, `libc++abi.so.1`, `libunwind.so.1`),
launches `/services/sessiond --daemon --skip-oobe --launch /bin/test_widget_qemu`,
injects live QMP HID mouse click, keyboard typing, and maximize/resize click,
captures QMP `screendump`, and verifies `WIDGET_QEMU_VERIFIED` + non-zero rendered pixels.
"""

import argparse
import json
import os
import pty
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
import zlib


QEMU_KEY_MAP = {
    "a": "a", "b": "b", "c": "c", "d": "d", "e": "e", "f": "f", "g": "g",
    "h": "h", "i": "i", "j": "j", "k": "k", "l": "l", "m": "m", "n": "n",
    "o": "o", "p": "p", "q": "q", "r": "r", "s": "s", "t": "t", "u": "u",
    "v": "v", "w": "w", "x": "x", "y": "y", "z": "z",
    ".": "dot", "/": "slash", "-": "minus",
}


class QmpClient:
    def __init__(self, sock_path: str, timeout: float = 10.0) -> None:
        deadline = time.monotonic() + timeout
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.settimeout(timeout)
                self.sock.connect(sock_path)
                break
            except OSError:
                self.sock.close()
                rem = deadline - time.monotonic()
                if rem <= 0:
                    raise
                select.select([], [], [], min(0.05, rem))
        self.rfile = self.sock.makefile("r", encoding="utf-8", errors="replace")
        # Greeting + capabilities negotiation
        self.rfile.readline()
        self.execute("qmp_capabilities")

    def execute(self, cmd: str, arguments: dict | None = None) -> dict:
        payload: dict = {"execute": cmd}
        if arguments is not None:
            payload["arguments"] = arguments
        self.sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
        while True:
            line = self.rfile.readline()
            if not line:
                raise RuntimeError(f"QMP closed while waiting for {cmd}")
            msg = json.loads(line)
            if "error" in msg:
                raise RuntimeError(f"QMP error on {cmd}: {msg}")
            if "return" in msg:
                return msg

    def click(self, x: int, y: int, screen_w: int = 1280, screen_h: int = 800) -> None:
        abs_x = min(32767, max(0, (x * 32767) // max(1, screen_w)))
        abs_y = min(32767, max(0, (y * 32767) // max(1, screen_h)))
        # Send absolute move (+ EV_SYN) separately before button press so virtio-input
        # delivers MouseMoveAbs to sessiond before MouseButton! Each execute() awaits QMP ack.
        self.execute("input-send-event", {
            "events": [
                {"type": "abs", "data": {"axis": "x", "value": abs_x}},
                {"type": "abs", "data": {"axis": "y", "value": abs_y}},
            ]
        })
        self.execute("input-send-event", {
            "events": [
                {"type": "btn", "data": {"down": True, "button": "left"}},
            ]
        })
        self.execute("input-send-event", {
            "events": [
                {"type": "btn", "data": {"down": False, "button": "left"}},
            ]
        })

    def type_text(self, text: str) -> None:
        for ch in text:
            qkey = QEMU_KEY_MAP.get(ch)
            if not qkey:
                continue
            self.execute("input-send-event", {
                "events": [{"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": qkey}}}]
            })
            self.execute("input-send-event", {
                "events": [{"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": qkey}}}]
            })

    def screendump(self, ppm_path: str) -> None:
        self.execute("screendump", {"filename": ppm_path})

    def close(self) -> None:
        try:
            self.rfile.close()
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass


def verify_and_convert_ppm(ppm_path: str, png_path: str) -> tuple[int, int, int]:
    with open(ppm_path, "rb") as f:
        data = f.read()
    tokens: list[str] = []
    i = 0
    n = len(data)
    while len(tokens) < 4 and i < n:
        while i < n and chr(data[i]).isspace():
            i += 1
        if i < n and data[i] == ord("#"):
            while i < n and data[i] != ord("\n"):
                i += 1
            continue
        j = i
        while j < n and not chr(data[j]).isspace():
            j += 1
        if j > i:
            tokens.append(data[i:j].decode("ascii"))
        i = j
    if len(tokens) < 4 or tokens[0] != "P6":
        raise RuntimeError(f"Invalid PPM header in {ppm_path}")
    w, h = int(tokens[1]), int(tokens[2])
    raw = data[i + 1:]
    if len(raw) < w * h * 3:
        raise RuntimeError(f"Truncated PPM data in {ppm_path}")

    # Verify non-zero rendered framebuffer CRC32
    nonzero = sum(1 for b in raw[: min(len(raw), 262144)] if b != 0)
    if nonzero == 0:
        raise RuntimeError("Screendump framebuffer is completely black/zero!")
    pix_crc = zlib.crc32(raw) & 0xFFFFFFFF

    stride = w * 3
    rows = bytearray()
    for y in range(h):
        rows.append(0)
        rows.extend(raw[y * stride : (y + 1) * stride])

    def chunk(tag: bytes, payload: bytes) -> bytes:
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b"")
    with open(png_path, "wb") as out:
        out.write(png)
    return w, h, pix_crc


def stage_rootfs(repo: str, arch: str, rootfs_dst: str) -> None:
    test_bin = os.path.join(repo, "target", "gkq4-widget-tests", arch, "bin", "test_widget_qemu")
    if not os.path.isfile(test_bin):
        raise FileNotFoundError(f"Missing built test binary: {test_bin}. Run build-widget-tests.sh first.")

    sysroot_lib = os.path.join(repo, "runtime", "sdk", "sysroot", arch, "lib")
    os.makedirs(os.path.join(rootfs_dst, "bin"), exist_ok=True)
    os.makedirs(os.path.join(rootfs_dst, "lib"), exist_ok=True)
    shutil.copy2(test_bin, os.path.join(rootfs_dst, "bin", "test_widget_qemu"))

    lib_map = {
        "ld-dino.so": "ld-dino.so",
        "libc.so": "libc.so",
        "libc++.so.1": "libc++.so.1.0",
        "libc++abi.so.1": "libc++abi.so.1.0",
        "libunwind.so.1": "libunwind.so.1.0",
    }
    for dst_name, src_name in lib_map.items():
        src_path = os.path.join(sysroot_lib, src_name)
        if not os.path.isfile(src_path):
            src_path = os.path.join(sysroot_lib, dst_name)
        shutil.copy2(src_path, os.path.join(rootfs_dst, "lib", dst_name))


def launch_isolated_qemu(repo: str, args: argparse.Namespace, qmp_sock: str) -> list[str]:
    forge_dir = os.path.join(repo, "target", "forge", f"qemu-{args.arch}")
    work_dir = os.path.join(repo, "target", "gkq4-work", f"qemu-{args.arch}")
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

    qemu_bin = os.environ.get("QEMU_BIN") or f"/opt/homebrew/bin/qemu-system-{args.arch}"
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
            "-device", "virtio-keyboard-pci,disable-legacy=on,disable-modern=off",
            "-device", "virtio-tablet-pci,disable-legacy=on,disable-modern=off",
            "-vga", "none",
            "-device", "virtio-gpu-pci,disable-legacy=on,disable-modern=off",
            "-display", "none",
            "-qmp", f"unix:{qmp_sock},server=on,wait=off",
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
            "-device", "virtio-keyboard-pci,disable-legacy=on,disable-modern=off",
            "-device", "virtio-tablet-pci,disable-legacy=on,disable-modern=off",
            "-vga", "none",
            "-device", "virtio-gpu-pci,disable-legacy=on,disable-modern=off",
            "-display", "none",
            "-qmp", f"unix:{qmp_sock},server=on,wait=off",
            "-serial", "stdio",
        ]
    return cmd


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", choices=["aarch64", "x86_64"], default="aarch64")
    parser.add_argument("--timeout", type=int, default=90)
    parser.add_argument("--ram", type=int, default=2048)
    parser.add_argument("--disk-mb", type=int, default=512)
    args = parser.parse_args()

    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../.."))
    work_dir = os.path.join(repo, "target", "gkq4-work", f"qemu-{args.arch}")
    os.makedirs(work_dir, exist_ok=True)
    qmp_sock = os.path.join(work_dir, f"qmp-{os.getpid()}.sock")
    if os.path.exists(qmp_sock):
        os.remove(qmp_sock)

    launch_cmd = launch_isolated_qemu(repo, args, qmp_sock)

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
    sent_launch = False
    consent_clicks = 0
    sent_qmp = False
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

                if not sent_launch:
                    idx = text.find("dinoforge> accel")
                    if idx != -1 and "dinoforge> " in text[idx + 16 :]:
                        os.write(master, b"/services/sessiond --daemon --skip-oobe --launch /bin/test_widget_qemu\n")
                        sent_launch = True
                elif sent_launch and not sent_qmp:
                    modals_shown = text.count("[ui/perm] Showing Sandbox Consent Modal")
                    modals_decided = text.count("[ui/perm] User decision")
                    if modals_shown > consent_clicks:
                        qmp = QmpClient(qmp_sock)
                        try:
                            # Explicitly click [Deny] button on kernel PendingConsentQueue modal (532, 478)
                            qmp.click(532, 478)
                        finally:
                            qmp.close()
                        consent_clicks += 1
                    elif "[widget-qemu] READY wid=" in text and modals_shown == modals_decided:
                        qmp = QmpClient(qmp_sock)
                        try:
                            # 1. Click inside window body (wx=56, wy=48, body starts at x=70, y=92)
                            qmp.click(250, 220)
                            # 2. Type physical keyboard characters (auto-suppresses OSK!)
                            qmp.type_text("dinoforge.os")
                            # 3. Click green '+' maximize traffic light (x=56+51+9=116, y=48+10+9=67) for WIN_EV_RESIZE
                            qmp.click(116, 67)
                        finally:
                            qmp.close()
                        sent_qmp = True
                elif sent_qmp and "WIDGET_QEMU_VERIFIED" in text:
                    verified = True
                    ppm_path = os.path.join(work_dir, "screendump.ppm")
                    png_path = os.path.join(work_dir, "screendump.png")
                    qmp = QmpClient(qmp_sock)
                    try:
                        qmp.screendump(ppm_path)
                    finally:
                        qmp.close()
                    sw, sh, scrc = verify_and_convert_ppm(ppm_path, png_path)
                    print(f"\n[run-qemu-widget-test:{args.arch}] Screendump verified: {sw}x{sh} crc32=0x{scrc:08X} -> {png_path}")
                    break

                if (
                    "Assertion failed" in text
                    or "assertion failed" in text
                    or "FAIL: win.Create()" in text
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
        if os.path.exists(qmp_sock):
            try:
                os.remove(qmp_sock)
            except OSError:
                pass

    return 0 if verified else 1


if __name__ == "__main__":
    sys.exit(main())
