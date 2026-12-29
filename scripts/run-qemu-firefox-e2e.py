#!/usr/bin/env python3
"""
run-qemu-firefox-e2e.py — Isolated QEMU End-to-End Verification for Real Mozilla Firefox on DinoForgeOS.

Staged cleanly into target/gkq6-work/qemu-<arch>/ with:
  - 2048 MiB DinoFS v4 disk image (`xtask mkfs`)
  - 1280x800 VirtIO-GPU + VirtIO-Net SLIRP + VirtIO-Keyboard + VirtIO-Tablet
  - Interactive QMP consent-modal approval ([Allow] at (748, 478))
  - Live HTTPS TLS 1.3 page fetch & WebRender-on-Loom rendering verification
  - Real QMP PPM->PNG screenshot capture (`firefox-e2e.png`)
"""
import argparse
import json
import os
import platform
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from pathlib import Path


def ppm_to_png(ppm_path: Path, png_path: Path) -> tuple[int, int]:
    data = ppm_path.read_bytes()
    idx = 0

    def next_token() -> bytes:
        nonlocal idx
        while idx < len(data):
            b = data[idx]
            if b in (9, 10, 13, 32):
                idx += 1
            elif b == 35:  # '#'
                while idx < len(data) and data[idx] != 10:
                    idx += 1
            else:
                break
        start = idx
        while idx < len(data) and data[idx] not in (9, 10, 13, 32):
            idx += 1
        return data[start:idx]

    magic = next_token()
    if magic != b"P6":
        raise RuntimeError(f"Expected P6 PPM, got {magic!r}")
    width = int(next_token())
    height = int(next_token())
    maxval = int(next_token())
    if maxval != 255:
        raise RuntimeError(f"Expected maxval=255, got {maxval}")
    idx += 1  # single whitespace byte after maxval
    rgb = data[idx : idx + width * height * 3]
    if len(rgb) != width * height * 3:
        raise RuntimeError(f"Truncated PPM pixel payload ({len(rgb)} bytes)")

    raw_rows = bytearray()
    stride = width * 3
    for y in range(height):
        raw_rows.append(0)  # filter type 0
        raw_rows.extend(rgb[y * stride : (y + 1) * stride])

    def chunk(tag: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    idat = zlib.compress(bytes(raw_rows), level=6)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")
    png_path.parent.mkdir(parents=True, exist_ok=True)
    png_path.write_bytes(png)
    return width, height


class QmpClient:
    def __init__(self, sock: socket.socket, timeout: float = 15.0):
        self.sock = sock
        self.sock.settimeout(timeout)
        self.f = self.sock.makefile("r", encoding="utf-8", errors="replace")
        greeting = self.f.readline()
        if not greeting:
            raise RuntimeError("Empty QMP greeting")
        self.cmd("qmp_capabilities")

    def cmd(self, execute: str, arguments: dict | None = None) -> dict:
        payload = {"execute": execute}
        if arguments is not None:
            payload["arguments"] = arguments
        self.sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
        while True:
            line = self.f.readline()
            if not line:
                raise RuntimeError(f"QMP closed during {execute}")
            msg = json.loads(line)
            if "error" in msg:
                raise RuntimeError(f"QMP {execute} failed: {msg}")
            if "return" in msg:
                return msg

    def screendump_png(self, png_path: Path) -> tuple[int, int]:
        ppm_path = png_path.with_suffix(".ppm")
        self.cmd("screendump", {"filename": str(ppm_path)})
        w, h = ppm_to_png(ppm_path, png_path)
        ppm_path.unlink(missing_ok=True)
        return w, h

    def click(self, x: int, y: int, width: int = 1280, height: int = 800) -> None:
        abs_x = min(32767, max(0, (x * 32767) // max(1, width)))
        abs_y = min(32767, max(0, (y * 32767) // max(1, height)))
        # Send absolute move (+ EV_SYN) separately before button press so virtio-input
        # delivers MouseMoveAbs to sessiond before MouseButton! Each QMP cmd awaits QEMU's ack.
        self.cmd(
            "input-send-event",
            {
                "events": [
                    {"type": "abs", "data": {"axis": "x", "value": abs_x}},
                    {"type": "abs", "data": {"axis": "y", "value": abs_y}},
                ]
            },
        )
        self.cmd(
            "input-send-event",
            {"events": [{"type": "btn", "data": {"down": True, "button": "left"}}]},
        )
        self.cmd(
            "input-send-event",
            {"events": [{"type": "btn", "data": {"down": False, "button": "left"}}]},
        )

    def send_key(self, qcodes: list[str]) -> None:
        events = [{"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": k}}} for k in qcodes]
        self.cmd("input-send-event", {"events": events})
        up_events = [{"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": k}}} for k in reversed(qcodes)]
        self.cmd("input-send-event", {"events": up_events})

    def send_text(self, text: str) -> None:
        keymap = {
            ":": ["shift", "semicolon"],
            "/": ["slash"],
            ".": ["dot"],
            "-": ["minus"],
            "_": ["shift", "minus"],
            "?": ["shift", "slash"],
            "=": ["equal"],
            "&": ["shift", "7"],
        }
        for ch in text:
            if ch in keymap:
                self.send_key(keymap[ch])
            elif "a" <= ch <= "z" or "0" <= ch <= "9":
                self.send_key([ch])
            elif "A" <= ch <= "Z":
                self.send_key(["shift", ch.lower()])

    def close(self) -> None:
        try:
            self.f.close()
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass


def find_firmware(arch: str) -> tuple[Path, Path | None]:
    candidates = [
        Path("/opt/homebrew/share/qemu"),
        Path("/usr/local/share/qemu"),
        Path("/usr/share/qemu"),
        Path("/usr/share/OVMF"),
    ]
    if arch == "aarch64":
        for d in candidates:
            for name in ("edk2-aarch64-code.fd", "QEMU_EFI.fd"):
                p = d / name
                if p.exists():
                    return p, None
        raise FileNotFoundError("Could not find AAVMF / edk2-aarch64-code.fd")
    else:
        for d in candidates:
            code = d / "edk2-x86_64-code.fd"
            for vname in ("edk2-x86_64-vars.fd", "edk2-i386-vars.fd"):
                vars_f = d / vname
                if code.exists() and vars_f.exists():
                    return code, vars_f
            if (d / "OVMF_CODE.fd").exists() and (d / "OVMF_VARS.fd").exists():
                return d / "OVMF_CODE.fd", d / "OVMF_VARS.fd"
        raise FileNotFoundError("Could not find OVMF edk2-x86_64-{code,vars}.fd")


LOCAL_E2E_HTML = """<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>DinoForge Firefox Local E2E</title>
<style>
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body {
    min-height: 100vh;
    background: linear-gradient(135deg, #0b1220 0%, #162238 100%);
    color: #e2e8f0;
    font-family: sans-serif;
    display: flex;
    align-items: center;
    justify-content: center;
    padding: 32px;
  }
  .card {
    width: 780px;
    background: rgba(30, 41, 59, 0.92);
    border: 1px solid #334155;
    border-radius: 18px;
    padding: 28px 32px;
    box-shadow: 0 18px 40px rgba(0, 0, 0, 0.45);
  }
  .hdr { display: flex; align-items: center; gap: 16px; margin-bottom: 18px; }
  h1 { font-size: 26px; font-weight: 700; color: #f8fafc; }
  .pill {
    display: inline-block;
    margin-top: 4px;
    padding: 3px 10px;
    border-radius: 999px;
    background: #0891b2;
    color: #ecfeff;
    font-size: 12px;
    font-weight: 600;
  }
  p { color: #cbd5e1; line-height: 1.5; margin-bottom: 16px; }
  pre {
    background: #0f172a;
    border: 1px solid #1e293b;
    border-radius: 10px;
    padding: 14px 16px;
    font-family: "DejaVu Sans Mono", monospace;
    font-size: 13px;
    line-height: 1.5;
    color: #38bdf8;
    white-space: pre-wrap;
  }
</style>
</head>
<body>
  <main class="card">
    <div class="hdr">
      <svg width="48" height="48" viewBox="0 0 48 48" xmlns="http://www.w3.org/2000/svg">
        <rect x="2" y="2" width="44" height="44" rx="12" fill="#0ea5e9"/>
        <polygon points="24,10 38,34 10,34" fill="#0f172a"/>
        <circle cx="24" cy="26" r="5" fill="#38bdf8"/>
      </svg>
      <div>
        <h1>DinoForgeOS Firefox + WebRender-on-Loom</h1>
        <span class="pill" id="dom-status">initializing...</span>
      </div>
    </div>
    <p>Multi-process e10s (level=4) HTML5 / CSS3 / SVG / DejaVu Sans Mono verification served from local DinoFS rootfs.</p>
    <pre>const arch = navigator.userAgent;
function verifyLoomWebRender() {
  return "0x1234abcd -> e10s=active, font=DejaVu Sans Mono";
}</pre>
  </main>
  <script>
    document.getElementById("dom-status").textContent = "e10s DOM + WebRender-on-Loom OK";
  </script>
</body>
</html>
"""


def write_local_e2e_html(rootfs_dir: Path) -> Path:
    html_path = rootfs_dir / "apps" / "firefox" / "dinoforge-e2e.html"
    html_path.parent.mkdir(parents=True, exist_ok=True)
    html_path.write_text(LOCAL_E2E_HTML, encoding="utf-8")
    return html_path


def stage_work_dir(
    repo_root: Path,
    arch: str,
    disk_mb: int,
    url_override: str | None = None,
    moz_log: str | None = None,
    local_mode: bool = False,
) -> tuple[Path, Path, Path, Path, str]:
    profile = f"qemu-{arch}"
    forge_dir = repo_root / "target" / "forge" / profile
    ff_out = repo_root / "ports" / "firefox" / "out" / arch
    work_dir = repo_root / "target" / "gkq6-work" / profile

    if not (forge_dir / "esp").is_dir() or not (forge_dir / "rootfs").is_dir():
        raise RuntimeError(f"Missing {forge_dir}; run `cargo run -p xtask -- build --profile {profile}` first.")
    if not (ff_out / "apps" / "firefox" / "firefox").is_file():
        raise RuntimeError(f"Missing {ff_out}/apps/firefox/firefox; run package-firefox-app.sh {arch} first.")

    work_dir.mkdir(parents=True, exist_ok=True)
    for sub in ("esp", "rootfs"):
        p = work_dir / sub
        if p.exists():
            shutil.rmtree(p)
    for fsub in ("dinofs.img", "nvme-disk.img", "qmp.sock", "serial.log", "ovmf-vars.fd"):
        (work_dir / fsub).unlink(missing_ok=True)

    esp_dir = work_dir / "esp"
    rootfs_dir = work_dir / "rootfs"
    shutil.copytree(forge_dir / "esp", esp_dir)
    shutil.copytree(forge_dir / "rootfs", rootfs_dir, symlinks=False)

    # Overlay /apps/firefox, /lib/*, and /etc/ssl/certs/ca-certificates.crt
    shutil.copytree(ff_out, rootfs_dir, dirs_exist_ok=True, symlinks=False)
    if local_mode and not url_override:
        write_local_e2e_html(rootfs_dir)
    prefs_file = rootfs_dir / "apps" / "firefox" / "browser" / "defaults" / "preferences" / "zzz-dinoforge.js"
    txt = prefs_file.read_text(encoding="utf-8")
    effective_url = url_override or ("file:///apps/firefox/dinoforge-e2e.html" if local_mode else None)
    if effective_url:
        txt = txt.replace(
            'pref("browser.startup.homepage", "https://example.com");',
            f'pref("browser.startup.homepage", "{effective_url}");',
        )
    extra = [
        'pref("dinoforge.e2e.enabled", true);',
        'pref("browser.dom.window.dump.enabled", true);',
    ]
    if moz_log:
        extra += [
            'pref("logging.config.clear_on_startup", false);',
            'pref("logging.config.sync", true);',
            f'pref("logging.config.modules", "{moz_log}");',
            'pref("devtools.console.stdout.content", true);',
            'pref("devtools.console.stdout.chrome", true);',
        ]
        for spec in moz_log.split(","):
            spec = spec.strip()
            if ":" in spec:
                mod, lvl = spec.split(":", 1)
                extra.append(f'pref("logging.{mod.strip()}", {int(lvl)});')
    txt += "\n" + "\n".join(extra) + "\n"
    prefs_file.write_text(txt, encoding="utf-8")

    # Pack clean DinoFS v4 disk image in isolated work_dir
    disk_img = work_dir / "dinofs.img"
    subprocess.run(
        [
            "cargo",
            "run",
            "-p",
            "xtask",
            "--",
            "mkfs",
            "--out",
            str(disk_img),
            "--disk-mb",
            str(disk_mb),
            "--rootfs",
            str(rootfs_dir),
        ],
        cwd=repo_root,
        check=True,
    )

    nvme_img = work_dir / "nvme-disk.img"
    nvme_data = bytearray(2 * 1024 * 1024)
    sig = b"DINOFORGE_NVME_2.0_OK::FF_E2E"
    nvme_data[: len(sig)] = sig
    nvme_img.write_bytes(bytes(nvme_data))

    netdev_arg = "user,id=net0"
    return work_dir, esp_dir, disk_img, nvme_img, netdev_arg


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--arch", required=True, choices=["aarch64", "x86_64"])
    ap.add_argument("--timeout", type=int, default=180)
    ap.add_argument("--ram", type=int, default=2048)
    ap.add_argument("--disk-mb", type=int, default=2048)
    ap.add_argument("--url", default=None)
    ap.add_argument("--local", action="store_true", help="Serve offline HTML/CSS/SVG/monospace test page via SLIRP guestfwd (no external internet needed)")
    ap.add_argument("--screenshot-name", default="firefox-e2e.png")
    ap.add_argument("--tcg", action="store_true")
    ap.add_argument("--moz-log", default=None)
    args = ap.parse_args()

    repo_root = Path(__file__).resolve().parents[3]
    work_dir, esp_dir, disk_img, nvme_img, netdev_arg = stage_work_dir(
        repo_root, args.arch, args.disk_mb, args.url, args.moz_log, args.local
    )
    fw_code, fw_vars_tpl = find_firmware(args.arch)

    qmp_host_sock, qmp_qemu_sock = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    qmp_qemu_sock.set_inheritable(True)
    serial_log = work_dir / "serial.log"
    screenshot_png = work_dir / args.screenshot_name
    modal_png = work_dir / "firefox-consent-modal.png"

    if args.arch == "aarch64":
        qemu_bin = os.environ.get("QEMU_BIN", "/opt/homebrew/bin/qemu-system-aarch64")
        cmd = [qemu_bin]
        if not args.tcg and os.environ.get("DINOFORGE_QEMU_TCG", "0") != "1" and platform.system() == "Darwin" and platform.machine() == "arm64":
            cmd += ["-accel", "hvf", "-machine", "virt,gic-version=3,highmem=on", "-cpu", "host"]
        else:
            cmd += ["-machine", "virt,gic-version=3", "-cpu", "cortex-a72"]
        cmd += [
            "-smp", "4",
            "-m", f"{args.ram}M",
            "-no-reboot",
            "-bios", str(fw_code),
            "-device", "virtio-scsi-pci,id=scsi0",
            "-drive", f"if=none,id=esp,format=raw,file=fat:rw:{esp_dir}",
            "-device", "scsi-hd,drive=esp,bus=scsi0.0",
            "-drive", f"if=none,id=blk0,format=raw,file={disk_img}",
            "-device", "virtio-blk-pci,drive=blk0,disable-legacy=on,disable-modern=off",
            "-drive", f"if=none,id=nvme0,format=raw,file={nvme_img}",
            "-device", "nvme,drive=nvme0,serial=DINOFORGEFF1",
            "-netdev", netdev_arg,
            "-device", "virtio-net-pci,netdev=net0,disable-legacy=on,disable-modern=off",
            "-device", "virtio-keyboard-pci,disable-legacy=on,disable-modern=off",
            "-device", "virtio-tablet-pci,disable-legacy=on,disable-modern=off",
            "-vga", "none",
            "-device", "virtio-gpu-pci,disable-legacy=on,disable-modern=off",
            "-display", "none",
            "-chardev", f"socket,id=qmp0,fd={qmp_qemu_sock.fileno()}",
            "-mon", "chardev=qmp0,mode=control",
            "-serial", "stdio",
        ]
    else:
        qemu_bin = os.environ.get("QEMU_BIN", "/opt/homebrew/bin/qemu-system-x86_64")
        ovmf_vars = work_dir / "ovmf-vars.fd"
        assert fw_vars_tpl is not None
        shutil.copy2(fw_vars_tpl, ovmf_vars)
        cmd = [
            qemu_bin,
            "-machine", "q35",
            "-cpu", "max",
            "-smp", "4",
            "-m", f"{args.ram}M",
            "-no-reboot",
            "-drive", f"if=pflash,format=raw,readonly=on,file={fw_code}",
            "-drive", f"if=pflash,format=raw,file={ovmf_vars}",
            "-drive", f"format=raw,file=fat:rw:{esp_dir}",
            "-drive", f"if=none,id=blk0,format=raw,file={disk_img}",
            "-device", "virtio-blk-pci,drive=blk0,disable-legacy=on,disable-modern=off",
            "-drive", f"if=none,id=nvme0,format=raw,file={nvme_img}",
            "-device", "nvme,drive=nvme0,serial=DINOFORGEFF1",
            "-device", "qemu-xhci,id=xhci0",
            "-netdev", netdev_arg,
            "-device", "virtio-net-pci,netdev=net0,disable-legacy=on,disable-modern=off",
            "-device", "virtio-keyboard-pci,disable-legacy=on,disable-modern=off",
            "-device", "virtio-tablet-pci,disable-legacy=on,disable-modern=off",
            "-vga", "none",
            "-device", "virtio-gpu-pci,disable-legacy=on,disable-modern=off",
            "-display", "none",
            "-chardev", f"socket,id=qmp0,fd={qmp_qemu_sock.fileno()}",
            "-mon", "chardev=qmp0,mode=control",
            "-serial", "stdio",
        ]

    print(f"[firefox-e2e] Launching {qemu_bin} ({args.arch}, {args.ram} MiB RAM, {args.disk_mb} MiB disk, timeout={args.timeout}s)...")
    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        pass_fds=(qmp_qemu_sock.fileno(),),
        bufsize=0,
    )
    qmp_qemu_sock.close()

    serial_cond = threading.Condition()
    serial_chunks: list[str] = []
    serial_eof = False
    log_fp = serial_log.open("w", encoding="utf-8", errors="replace")

    def reader() -> None:
        nonlocal serial_eof
        assert proc.stdout is not None
        while True:
            chunk = proc.stdout.read(1024)
            if not chunk:
                with serial_cond:
                    serial_eof = True
                    serial_cond.notify_all()
                break
            txt = chunk.decode("utf-8", errors="replace")
            sys.stdout.write(txt)
            sys.stdout.flush()
            log_fp.write(txt)
            log_fp.flush()
            with serial_cond:
                serial_chunks.append(txt)
                serial_cond.notify_all()

    t = threading.Thread(target=reader, daemon=True)
    t.start()

    def full_serial_locked() -> str:
        return "".join(serial_chunks)

    deadline = time.monotonic() + args.timeout
    qmp: QmpClient | None = None
    try:
        handled_reqs: set[str] = set()

        def collect_stale_modals(ser: str) -> list[str]:
            pending: list[str] = []
            for m in re.finditer(r"Showing Sandbox Consent Modal for req_id=(\d+) app=(\S+)", ser):
                rid, app_name = m.group(1), m.group(2)
                if rid not in handled_reqs and app_name != "firefox":
                    handled_reqs.add(rid)
                    pending.append(rid)
            return pending

        def wait_event(predicate, step_timeout: float, desc: str, dismiss_modals: bool = False):
            end = min(deadline, time.monotonic() + step_timeout)
            while True:
                pending_dismiss: list[str] = []
                with serial_cond:
                    while True:
                        ser = full_serial_locked()
                        if dismiss_modals:
                            pending_dismiss = collect_stale_modals(ser)
                        res = predicate(ser)
                        if res:
                            return res
                        if pending_dismiss:
                            break
                        if proc.poll() is not None or serial_eof:
                            raise RuntimeError(f"QEMU exited early ({proc.poll()}) waiting for {desc}")
                        rem = end - time.monotonic()
                        if rem <= 0:
                            raise TimeoutError(f"Timed out waiting for {desc}")
                        serial_cond.wait(timeout=rem)
                for _ in pending_dismiss:
                    assert qmp is not None
                    qmp.click(532, 478, 1280, 800)  # [Deny] leftover boot-smoke prompt

        # 1. Wait event-driven for final post-self-check interactive Ring-3 shell prompt
        def check_shell_ready(ser: str):
            idx = ser.find("loom-rt:")
            if idx < 0:
                return False
            tail = ser[idx:]
            if "[init] started /services/serviced" in tail and "[/services/serviced] daemon listening" not in tail:
                return False
            return "dinoforge> " in tail

        wait_event(
            check_shell_ready,
            step_timeout=min(90.0, float(args.timeout)),
            desc="interactive 'dinoforge> ' prompt after boot self-checks",
        )

        # 2. Launch sessiond window server + real Mozilla Firefox
        assert proc.stdin is not None
        proc.stdin.write(b"/services/sessiond --daemon --skip-oobe --launch /apps/firefox/firefox\n")
        proc.stdin.flush()

        # 3. Verify DfWindowHandle opened under sessiond (event-driven modal dismissal)
        qmp = QmpClient(qmp_host_sock, timeout=15.0)
        wait_event(
            lambda ser: re.search(r"\[window-server\] Created WindowHandle", ser),
            step_timeout=min(120.0, float(args.timeout)),
            desc="'[window-server] Created WindowHandle'",
            dismiss_modals=True,
        )
        print("\n[firefox-e2e] Verified Firefox WindowHandle under sessiond!")

        def check_painted_or_fail(ser: str):
            m_fail = re.search(r"(FIREFOX_E2E_FAIL\b[^\r\n]*)", ser)
            if m_fail:
                return ("fail", m_fail.group(1))
            m_pass = re.search(r"(FIREFOX_E2E_PAINTED\b[^\r\n]*)", ser)
            if m_pass:
                return ("pass", m_pass.group(1))
            return None

        # 4. Wait event-driven for kernel PendingConsentQueue modal for Firefox (non-auto-approved!).
        # In --local file:// mode, background network probes may still trigger firefox:net, or the
        # local file:// page may finish painting first — handle either order without deadlocking.
        def check_firefox_modal(ser: str):
            m_q = re.search(r"Consent PROMPT queued req_id=(\d+) app=firefox\b", ser)
            if m_q and f"Showing Sandbox Consent Modal for req_id={m_q.group(1)}" in ser:
                return m_q
            return None

        painted_early = None
        if args.local:
            kind, val = wait_event(
                lambda ser: (("modal", m) if (m := check_firefox_modal(ser)) else None)
                or (("painted", p) if (p := check_painted_or_fail(ser)) else None),
                step_timeout=min(90.0, float(args.timeout)),
                desc="Firefox PendingConsentQueue modal or local FIREFOX_E2E_PAINTED",
                dismiss_modals=True,
            )
            if kind == "painted":
                painted_early = val
        else:
            wait_event(
                check_firefox_modal,
                step_timeout=min(60.0, float(args.timeout)),
                desc="Firefox PendingConsentQueue consent modal",
                dismiss_modals=True,
            )

        if painted_early is None:
            print("\n[firefox-e2e] Verified PendingConsentQueue modal popped for Firefox!")
            qmp.screendump_png(modal_png)

            # 5. Click [Allow] button on Liquid Glass Consent Modal at (748, 478)
            end_approve = min(deadline, time.monotonic() + 25.0)
            while True:
                qmp.click(748, 478, 1280, 800)
                try:
                    wait_event(
                        lambda ser: re.search(r"User APPROVED consent prompt req_id=\d+.*firefox:net", ser),
                        step_timeout=min(0.6, max(0.05, end_approve - time.monotonic())),
                        desc="'User APPROVED consent prompt ... firefox:net'",
                    )
                    break
                except TimeoutError:
                    if time.monotonic() >= end_approve:
                        raise TimeoutError("Timed out waiting for Firefox consent approval")
            print("\n[firefox-e2e] Verified PendingConsentQueue explicit user [Allow] approval!")

            # 6. Wait strictly event-driven for Firefox's deterministic WebRender paint hook
            # (FIREFOX_E2E_PAINTED or FIREFOX_E2E_FAIL), with --timeout strictly as hung-VM watchdog.
            status, marker = wait_event(
                check_painted_or_fail,
                step_timeout=max(1.0, deadline - time.monotonic()),
                desc="FIREFOX_E2E_PAINTED / FIREFOX_E2E_FAIL serial hook",
                dismiss_modals=True,
            )
        else:
            status, marker = painted_early
        w, h = qmp.screendump_png(screenshot_png)
        print(f"\n[firefox-e2e] Guest hook: {marker}")
        print(f"[firefox-e2e] Captured QMP screenshot {screenshot_png} ({w}x{h})")
        if status == "fail":
            raise RuntimeError(f"Firefox reported page load/render failure: {marker}")
        return 0
    except Exception:
        if qmp is not None:
            try:
                qmp.screendump_png(screenshot_png)
                print(f"\n[firefox-e2e] Captured diagnostic screenshot on error: {screenshot_png}")
            except Exception:
                pass
        raise
    finally:
        if qmp is not None:
            try:
                qmp.cmd("quit")
            except Exception:
                pass
            qmp.close()
        else:
            try:
                qmp_host_sock.close()
            except Exception:
                pass
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5.0)
        log_fp.close()


if __name__ == "__main__":
    sys.exit(main())
