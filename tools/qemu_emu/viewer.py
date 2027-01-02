#!/usr/bin/env python3
"""
Nugget OS Full-System QEMU Emulator Controller & Web Viewer (Innioasis Y1 & Y2)

Boots the real Nugget 6.18.56 Linux kernel + PID 1 initramfs + MicroSD/eMMC
storage under qemu-system-arm (-M virt), with:
  - Live Innioasis Y1 (MT6572, 2C, 512M) <-> Y2 (MT6582, 4C, 1024M) switcher
  - Built-in RFB 3.8 (VNC) client streaming virtio-gpu-pci (480x360) to <canvas>
  - Browser Web Audio streaming from virtio-sound-pci (-audiodev wav FIFO)
  - QMP input-send-event bridge, VM pause/resume, reboot, poweroff
  - Live battery/charging/USB/headphones/backlight state + per-device hardware toggles
  - Live kernel & init serial console (/dev/ttyAMA0)
"""

import argparse
import collections
import http.server
import json
import os
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent

FB_W = 480
FB_H = 360
FB_BYTES = FB_W * FB_H * 4

# Map Linux/UI keycodes -> QEMU QKeyCode names (all handled by inni_input_map_keycode)
KEYCODE_TO_QCODE = {
    103: "up",       # KEY_UP        -> INNI_BTN_SCROLL_BACK
    108: "down",     # KEY_DOWN      -> INNI_BTN_SCROLL_FWD
    232: "ret",      # KEY_ENTER     -> INNI_BTN_SELECT
    28:  "ret",      # KEY_ENTER     -> INNI_BTN_SELECT
    158: "menu",     # KEY_MENU      -> INNI_BTN_MENU
    139: "menu",     # KEY_MENU      -> INNI_BTN_MENU
    105: "left",     # KEY_LEFT      -> INNI_BTN_LEFT
    106: "right",    # KEY_RIGHT     -> INNI_BTN_RIGHT
    164: "pause",    # KEY_PAUSE     -> INNI_BTN_PLAY
    119: "pause",    # KEY_PAUSE     -> INNI_BTN_PLAY
    116: "power",    # KEY_POWER     -> INNI_BTN_POWER (Y2)
}

DEVICE_PROFILES = {
    "y1": {
        "id": "y1",
        "name": "Innioasis Y1",
        "soc": "MT6572",
        "cpus": 2,
        "ram_mb": 512,
        "has_power_btn": False,
        "has_internal": False,
        "kernel_rel": "kernels/out/y1-qemu/zImage",
    },
    "y2": {
        "id": "y2",
        "name": "Innioasis Y2",
        "soc": "MT6582",
        "cpus": 4,
        "ram_mb": 1024,
        "has_power_btn": True,
        "has_internal": True,
        "kernel_rel": "kernels/out/y2-qemu/zImage",
    },
}


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("EOF from socket")
        buf.extend(chunk)
    return bytes(buf)


class AudioFifoReader:
    """Reads S16LE 44.1kHz stereo PCM from QEMU -audiodev wav FIFO for browser playback."""

    def __init__(self, fifo_path: Path):
        self.fifo_path = fifo_path
        self._lock = threading.Lock()
        self._chunks = collections.deque(maxlen=64)
        self._stop = threading.Event()
        self._skip_header = 44
        self._thread = None

    def reset_stream(self) -> None:
        with self._lock:
            self._chunks.clear()
            self._skip_header = 44

    def start(self) -> None:
        if not self.fifo_path.exists():
            os.mkfifo(self.fifo_path)
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._thread:
            self._thread.join(timeout=1.0)
            self._thread = None

    def pop_pcm(self) -> bytes:
        with self._lock:
            if not self._chunks:
                return b""
            data = b"".join(self._chunks)
            self._chunks.clear()
            return data

    def _run(self) -> None:
        fd = -1
        try:
            # Open O_RDWR|O_NONBLOCK so QEMU's wav writer never blocks on open()
            fd = os.open(str(self.fifo_path), os.O_RDWR | os.O_NONBLOCK)
            while not self._stop.is_set():
                r, _, _ = select.select([fd], [], [], 0.2)
                if not r:
                    continue
                try:
                    data = os.read(fd, 8192)
                except BlockingIOError:
                    continue
                if not data:
                    time.sleep(0.05)
                    continue
                with self._lock:
                    if self._skip_header > 0:
                        if data.startswith(b"RIFF"):
                            skip = min(len(data), 44)
                            data = data[skip:]
                            self._skip_header = 44 - skip
                        else:
                            skip = min(len(data), self._skip_header)
                            data = data[skip:]
                            self._skip_header -= skip
                    if data:
                        self._chunks.append(data)
        except OSError:
            pass
        finally:
            if fd >= 0:
                try:
                    os.close(fd)
                except OSError:
                    pass


class VncFramebufferClient:
    """Minimal pure-Python RFB 3.8 client reading 32-bit BGRA frames from QEMU."""

    def __init__(self, host: str, port: int):
        self.host = host
        self.port = port
        self._lock = threading.Lock()
        self._fb = bytearray(FB_BYTES)
        self._fb_w = FB_W
        self._fb_h = FB_H
        self._connected = False
        self._stop = threading.Event()
        self._thread = None

    def start(self) -> None:
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._thread:
            self._thread.join(timeout=1.5)
            self._thread = None
        with self._lock:
            self._connected = False
            self._fb[:] = b"\x00" * len(self._fb)

    def clear(self) -> None:
        with self._lock:
            self._fb[:] = b"\x00" * len(self._fb)

    def get_frame(self) -> bytes:
        with self._lock:
            if self._fb_w == FB_W and self._fb_h == FB_H:
                return bytes(self._fb[:FB_BYTES])
            out = bytearray(FB_BYTES)
            copy_w = min(self._fb_w, FB_W) * 4
            copy_h = min(self._fb_h, FB_H)
            src_stride = self._fb_w * 4
            dst_stride = FB_W * 4
            for y in range(copy_h):
                s = y * src_stride
                d = y * dst_stride
                out[d : d + copy_w] = self._fb[s : s + copy_w]
            return bytes(out)

    @property
    def connected(self) -> bool:
        with self._lock:
            return self._connected

    def _run(self) -> None:
        while not self._stop.is_set():
            sock = None
            try:
                sock = socket.create_connection((self.host, self.port), timeout=2.0)
                sock.settimeout(2.0)

                ver = recv_exact(sock, 12)
                if not ver.startswith(b"RFB "):
                    raise ConnectionError(f"Bad RFB banner: {ver!r}")
                sock.sendall(b"RFB 003.008\n")

                (n_sec,) = struct.unpack("!B", recv_exact(sock, 1))
                if n_sec == 0:
                    raise ConnectionError("VNC server rejected connection")
                sec_types = recv_exact(sock, n_sec)
                if 1 not in sec_types:
                    raise ConnectionError(f"VNC None auth unavailable: {list(sec_types)}")
                sock.sendall(b"\x01")
                (sec_res,) = struct.unpack("!I", recv_exact(sock, 4))
                if sec_res != 0:
                    raise ConnectionError("VNC auth failed")

                sock.sendall(b"\x01")
                srv_init = recv_exact(sock, 24)
                w, h = struct.unpack("!HH", srv_init[:4])
                (name_len,) = struct.unpack("!I", srv_init[20:24])
                if name_len:
                    recv_exact(sock, name_len)

                with self._lock:
                    self._fb_w = w
                    self._fb_h = h
                    if w * h * 4 != len(self._fb):
                        self._fb = bytearray(max(FB_BYTES, w * h * 4))
                    self._connected = True

                set_pf = struct.pack(
                    "!BBBBBBBBHHHBBBxxx",
                    0, 0, 0, 0,
                    32, 24, 0, 1,
                    255, 255, 255,
                    16, 8, 0,
                )
                sock.sendall(set_pf)

                set_enc = struct.pack("!BBHii", 2, 0, 2, 0, -223)
                sock.sendall(set_enc)
                sock.sendall(struct.pack("!BBHHHH", 3, 0, 0, 0, w, h))

                while not self._stop.is_set():
                    try:
                        hdr = recv_exact(sock, 1)
                    except socket.timeout:
                        sock.sendall(struct.pack("!BBHHHH", 3, 1, 0, 0, self._fb_w, self._fb_h))
                        continue

                    msg_type = hdr[0]
                    if msg_type == 0:
                        _, n_rects = struct.unpack("!BH", recv_exact(sock, 3))
                        for _ in range(n_rects):
                            rx, ry, rw, rh, enc = struct.unpack("!HHHHi", recv_exact(sock, 12))
                            if enc == 0:
                                raw = recv_exact(sock, rw * rh * 4)
                                with self._lock:
                                    stride = self._fb_w * 4
                                    row_bytes = rw * 4
                                    if rx == 0 and rw == self._fb_w and ry + rh <= self._fb_h:
                                        start = ry * stride
                                        self._fb[start : start + len(raw)] = raw
                                    else:
                                        for row in range(rh):
                                            yy = ry + row
                                            if 0 <= yy < self._fb_h:
                                                dst = yy * stride + rx * 4
                                                src = row * row_bytes
                                                self._fb[dst : dst + row_bytes] = raw[src : src + row_bytes]
                            elif enc == -223:
                                with self._lock:
                                    self._fb_w = rw
                                    self._fb_h = rh
                                    self._fb = bytearray(max(FB_BYTES, rw * rh * 4))
                            else:
                                raise ConnectionError(f"Unsupported RFB encoding {enc}")

                        time.sleep(0.03)
                        sock.sendall(struct.pack("!BBHHHH", 3, 1, 0, 0, self._fb_w, self._fb_h))

                    elif msg_type == 1:
                        _, _, n_colors = struct.unpack("!BHH", recv_exact(sock, 5))
                        recv_exact(sock, n_colors * 6)
                    elif msg_type == 2:
                        pass
                    elif msg_type == 3:
                        _, length = struct.unpack("!3sI", recv_exact(sock, 7))
                        if length:
                            recv_exact(sock, length)
                    else:
                        raise ConnectionError(f"Unknown RFB message {msg_type}")

            except Exception:
                with self._lock:
                    self._connected = False
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass
                self._stop.wait(0.35)


class QmpClient:
    """Thread-safe QMP client over Unix domain socket for input & VM control."""

    def __init__(self, sock_path: Path):
        self.sock_path = sock_path
        self._lock = threading.Lock()
        self._sock = None
        self._rfile = None

    def close(self) -> None:
        with self._lock:
            self._close_unlocked()

    def _close_unlocked(self) -> None:
        if self._rfile is not None:
            try:
                self._rfile.close()
            except OSError:
                pass
            self._rfile = None
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def _ensure_connected_unlocked(self) -> bool:
        if self._sock is not None:
            return True
        if not self.sock_path.exists():
            return False
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(1.5)
            s.connect(str(self.sock_path))
            rf = s.makefile("r", encoding="utf-8", errors="replace")
            rf.readline()
            s.sendall(b'{"execute":"qmp_capabilities"}\n')
            rf.readline()
            self._sock = s
            self._rfile = rf
            return True
        except OSError:
            self._close_unlocked()
            return False

    def execute(self, cmd: str, arguments: dict | None = None) -> bool:
        with self._lock:
            if not self._ensure_connected_unlocked():
                return False
            payload = {"execute": cmd}
            if arguments is not None:
                payload["arguments"] = arguments
            try:
                self._sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
                for _ in range(8):
                    line = self._rfile.readline()
                    if not line:
                        self._close_unlocked()
                        return False
                    obj = json.loads(line)
                    if "return" in obj:
                        return True
                    if "error" in obj:
                        return False
                return True
            except OSError:
                self._close_unlocked()
                return False

    def send_key_event(self, qcode: str, down: bool) -> bool:
        return self.execute(
            "input-send-event",
            {
                "events": [
                    {
                        "type": "key",
                        "data": {
                            "down": bool(down),
                            "key": {"type": "qcode", "data": qcode},
                        },
                    }
                ]
            },
        )


class QemuSystemManager:
    """Lifecycle manager for full-system qemu-system-arm with live Y1/Y2 & HW control."""

    def __init__(self, args: argparse.Namespace):
        self.root_dir = Path(args.root_dir).resolve()
        self.emu_dir = Path(args.emu_dir).resolve()
        self.emu_dir.mkdir(parents=True, exist_ok=True)
        self.hw_dir = self.emu_dir / "hw_state"
        self.hw_dir.mkdir(parents=True, exist_ok=True)

        self.initrd_path = Path(args.initrd).resolve()
        self.vnc_display = args.vnc_display
        self.vnc_port = 5900 + self.vnc_display
        self.audio_driver = args.audio
        self.audio_fifo = self.emu_dir / "audio_fifo"
        self.sd_overrides = {
            "y1": Path(args.y1_sd).resolve() if args.y1_sd else self.emu_dir / "y1_sdcard.img",
            "y2": Path(args.y2_sd).resolve() if args.y2_sd else self.emu_dir / "y2_sdcard.img",
        }
        self.kernel_overrides = {
            "y1": Path(args.y1_kernel).resolve() if args.y1_kernel else None,
            "y2": Path(args.y2_kernel).resolve() if args.y2_kernel else None,
        }
        self.qmp_sock = self.emu_dir / "qmp.sock"

        self._lock = threading.Lock()
        self.device = args.device
        self.status = "stopped"
        self.paused = False
        self.error_msg = ""
        self._proc = None
        self._console_lines = collections.deque(maxlen=400)
        self._console_lock = threading.Lock()

        # Live simulated hardware state (mirrored to hw_state/ and 9p share)
        self.hw_state = {
            "bat": 85,
            "chg": 0,
            "usb": 0,
            "hp": 1,
            "bl": 165,
        }
        # Toggleable QEMU virtual hardware devices (applied on Apply & Restart)
        self.hw_devices = {
            "sdcard": True,
            "emmc": True,
            "sound": True,
            "input": True,
            "net": True,
            "rng": True,
            "share9p": True,
        }
        # Optional CPU/RAM overrides (0 = use device profile default)
        self.cpu_override = 0
        self.ram_override = 0

        self._flush_hw_state_files()
        self.vnc = VncFramebufferClient("127.0.0.1", self.vnc_port)
        self.qmp = QmpClient(self.qmp_sock)
        self.audio = AudioFifoReader(self.audio_fifo)
        if self.audio_driver == "wav":
            self.audio.start()

    def _flush_hw_state_files(self) -> None:
        bat = max(0, min(100, int(self.hw_state["bat"])))
        chg = 1 if self.hw_state["chg"] else 0
        usb = 1 if self.hw_state["usb"] else 0
        hp = 1 if self.hw_state["hp"] else 0
        bl = max(0, min(255, int(self.hw_state["bl"])))
        volt_uv = 3400000 + bat * 8000
        status_str = "Full" if (chg and bat >= 100) else ("Charging" if chg else "Discharging")
        curr_ua = 450000 if (chg and bat < 100) else -120000

        files = {
            "bat_cap": str(bat),
            "bat_status": status_str,
            "bat_volt": str(volt_uv),
            "bat_curr": str(curr_ua),
            "usb_online": str(usb),
            "h2w_state": str(hp),
            "bl_brightness": str(bl),
            "state.json": json.dumps(
                {"hw_state": self.hw_state, "hw_devices": self.hw_devices, "device": self.device}
            ),
        }
        for name, val in files.items():
            try:
                (self.hw_dir / name).write_text(val + "\n", encoding="utf-8")
            except OSError:
                pass

    def update_hw_state(self, params: dict) -> dict:
        with self._lock:
            if "bat" in params:
                self.hw_state["bat"] = max(0, min(100, int(params["bat"])))
            if "chg" in params:
                self.hw_state["chg"] = 1 if int(params["chg"]) else 0
            if "usb" in params:
                self.hw_state["usb"] = 1 if int(params["usb"]) else 0
            if "hp" in params:
                self.hw_state["hp"] = 1 if int(params["hp"]) else 0
            if "bl" in params:
                self.hw_state["bl"] = max(0, min(255, int(params["bl"])))
            self._flush_hw_state_files()
            return self.get_state_unlocked()

    def update_hw_devices(self, cfg: dict, restart: bool = True) -> dict:
        with self._lock:
            for k in list(self.hw_devices.keys()):
                if k in cfg:
                    self.hw_devices[k] = bool(cfg[k])
            if "cpus" in cfg:
                c = int(cfg["cpus"])
                self.cpu_override = c if c in (0, 1, 2, 4) else 0
            if "ram_mb" in cfg:
                r = int(cfg["ram_mb"])
                self.ram_override = r if r in (0, 256, 512, 1024) else 0
            self._flush_hw_state_files()
            dev = self.device
        if restart:
            return self.start_device(dev)
        return self.get_state()

    def _log_console(self, line: str) -> None:
        with self._console_lock:
            self._console_lines.append(line)

    def get_console(self) -> str:
        with self._console_lock:
            return "".join(self._console_lines)

    def _kernel_path_for(self, dev: str) -> Path:
        if self.kernel_overrides.get(dev):
            return self.kernel_overrides[dev]
        return self.root_dir / DEVICE_PROFILES[dev]["kernel_rel"]

    def _ensure_blank_img(self, path: Path, size_mb: int) -> Path:
        if not path.exists():
            with open(path, "wb") as f:
                f.truncate(size_mb * 1024 * 1024)
        return path

    def _ensure_pow2_sd_img(self, path: Path) -> None:
        sz = path.stat().st_size
        if sz <= 0:
            return
        if (sz & (sz - 1)) != 0:
            pow2 = 1 << sz.bit_length()
            with open(path, "r+b") as f:
                f.truncate(pow2)

    def _console_reader(self, proc: subprocess.Popen) -> None:
        try:
            assert proc.stdout is not None
            for line in proc.stdout:
                sys.stdout.write(line)
                sys.stdout.flush()
                self._log_console(line)
        except Exception:
            pass
        finally:
            rc = proc.poll()
            with self._lock:
                if self._proc is proc:
                    if self.status not in ("stopping", "switching"):
                        self.status = "stopped"
                        self.paused = False
                        if rc is not None and rc != 0:
                            self.error_msg = f"QEMU exited with code {rc}"

    def start_device(self, dev: str) -> dict:
        if dev not in DEVICE_PROFILES:
            return {"ok": False, "error": f"Unknown device: {dev}"}

        with self._lock:
            self.status = "switching"
            self.paused = False
            self.error_msg = ""
            self._stop_unlocked()
            self.device = dev
            self._flush_hw_state_files()

            prof = DEVICE_PROFILES[dev]
            cpus = self.cpu_override or prof["cpus"]
            ram_mb = self.ram_override or prof["ram_mb"]

            kernel_path = self._kernel_path_for(dev)
            if not kernel_path.is_file():
                self.status = "missing_kernel"
                self.error_msg = (
                    f"Nugget {dev.upper()} QEMU kernel not found at {kernel_path}. "
                    f"Build it with: ./kernels/build_kernel.sh --device {dev} --qemu"
                )
                self._log_console(f"\n[emu] {self.error_msg}\n")
                return self.get_state_unlocked()

            if not self.initrd_path.is_file():
                self.status = "error"
                self.error_msg = f"Initramfs not found: {self.initrd_path}"
                return self.get_state_unlocked()

            sd_img = self.sd_overrides[dev]
            if not sd_img.is_file():
                alt = self.sd_overrides["y1"]
                if alt.is_file():
                    sd_img = alt
                elif self.hw_devices["sdcard"]:
                    self.status = "error"
                    self.error_msg = f"SD card image not found: {sd_img}"
                    return self.get_state_unlocked()

            if self.hw_devices["sdcard"] and sd_img.is_file():
                self._ensure_pow2_sd_img(sd_img)

            emmc_img = self._ensure_blank_img(
                self.emu_dir / (f"{dev}_internal.img" if prof["has_internal"] else "y1_emmc_dummy.img"),
                64 if prof["has_internal"] else 8,
            )

            try:
                if self.qmp_sock.exists():
                    self.qmp_sock.unlink()
            except OSError:
                pass

            cmdline = (
                f"console=ttyAMA0,115200 earlycon=pl011,0x09000000 rdinit=/init "
                f"vt.global_cursor_default=0 nugget.device={dev} loglevel=6"
            )

            qemu_cmd = [
                "qemu-system-arm",
                "-M", "virt,highmem=off",
                "-cpu", "cortex-a7",
                "-smp", str(cpus),
                "-m", f"{ram_mb}M",
                "-kernel", str(kernel_path),
                "-initrd", str(self.initrd_path),
                "-append", cmdline,
            ]

            # mmcblk0: internal eMMC
            if self.hw_devices["emmc"]:
                qemu_cmd += [
                    "-device", "sdhci-pci,id=sdhci0",
                    "-drive", f"if=none,id=emmc0,file={emmc_img},format=raw",
                    "-device", "sd-card,drive=emmc0",
                ]

            # mmcblk1: physical MicroSD card
            if self.hw_devices["sdcard"]:
                qemu_cmd += [
                    "-device", "sdhci-pci,id=sdhci1",
                    "-drive", f"if=none,id=sd1,file={sd_img},format=raw",
                    "-device", "sd-card,drive=sd1",
                ]

            # Display (always attached)
            qemu_cmd += ["-device", f"virtio-gpu-pci,xres={FB_W},yres={FB_H}"]

            # Input (clickwheel / buttons)
            if self.hw_devices["input"]:
                qemu_cmd += ["-device", "virtio-keyboard-pci"]

            # Sound (VirtIO Sound -> browser WAV FIFO or host audio)
            if self.hw_devices["sound"]:
                if self.audio_driver == "wav":
                    self.audio.reset_stream()
                    qemu_cmd += [
                        "-audiodev",
                        f"wav,id=snd0,path={self.audio_fifo},out.frequency=44100,out.channels=2,out.format=s16",
                    ]
                else:
                    qemu_cmd += ["-audiodev", f"{self.audio_driver},id=snd0"]
                qemu_cmd += ["-device", "virtio-sound-pci,audiodev=snd0"]

            # Network (VirtIO Net)
            if self.hw_devices["net"]:
                qemu_cmd += [
                    "-netdev", "user,id=net0",
                    "-device", "virtio-net-pci,netdev=net0",
                ]

            # RNG
            if self.hw_devices["rng"]:
                qemu_cmd += ["-device", "virtio-rng-pci"]

            # Host hw_state 9p share
            if self.hw_devices["share9p"]:
                qemu_cmd += [
                    "-fsdev", f"local,id=hwfs,path={self.hw_dir},security_model=none",
                    "-device", "virtio-9p-pci,fsdev=hwfs,mount_tag=nugget_hw",
                ]

            qemu_cmd += [
                "-vnc", f"127.0.0.1:{self.vnc_display}",
                "-qmp", f"unix:{self.qmp_sock},server=on,wait=off",
                "-serial", "stdio",
                "-monitor", "none",
            ]

            self._log_console(
                f"\n=== Booting {prof['name']} ({prof['soc']}, {cpus}C, {ram_mb}M) ===\n"
                f"[emu] Kernel : {kernel_path}\n"
                f"[emu] Initrd : {self.initrd_path}\n"
                f"[emu] SDCard : {sd_img if self.hw_devices['sdcard'] else 'DISABLED'}\n"
            )

            self.vnc.clear()
            self._proc = subprocess.Popen(
                qemu_cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                bufsize=1,
            )
            self.status = "running"
            threading.Thread(target=self._console_reader, args=(self._proc,), daemon=True).start()
            self.vnc.start()
            return self.get_state_unlocked()

    def _stop_unlocked(self) -> None:
        self.vnc.stop()
        self.qmp.close()
        if self._proc is not None:
            proc = self._proc
            self._proc = None
            if proc.poll() is None:
                try:
                    proc.terminate()
                    proc.wait(timeout=3.0)
                except Exception:
                    try:
                        proc.kill()
                        proc.wait(timeout=2.0)
                    except Exception:
                        pass

    def stop(self) -> None:
        with self._lock:
            self.status = "stopping"
            self.paused = False
            self._stop_unlocked()
            self.status = "stopped"
        self.audio.stop()

    def toggle_pause(self) -> dict:
        with self._lock:
            if self.status != "running":
                return self.get_state_unlocked()
            cmd = "cont" if self.paused else "stop"
            if self.qmp.execute(cmd):
                self.paused = not self.paused
                self._log_console(f"\n[emu] VM {'paused' if self.paused else 'resumed'}\n")
            return self.get_state_unlocked()

    def reboot(self) -> bool:
        with self._lock:
            self.paused = False
        if self.qmp.execute("system_reset"):
            self._log_console("\n[emu] Sent QMP system_reset\n")
            return True
        self.start_device(self.device)
        return True

    def poweroff(self) -> bool:
        if self.qmp.execute("system_powerdown"):
            self._log_console("\n[emu] Sent QMP system_powerdown\n")
            return True
        self.stop()
        return True

    def send_key(self, code: int, val: int | None) -> None:
        qcode = KEYCODE_TO_QCODE.get(code)
        if not qcode:
            return
        if val is None:
            self.qmp.send_key_event(qcode, True)
            time.sleep(0.03)
            self.qmp.send_key_event(qcode, False)
        else:
            self.qmp.send_key_event(qcode, bool(val))

    def get_state_unlocked(self) -> dict:
        prof = DEVICE_PROFILES[self.device]
        return {
            "ok": self.status == "running",
            "device": self.device,
            "name": prof["name"],
            "soc": prof["soc"],
            "cpus": self.cpu_override or prof["cpus"],
            "ram_mb": self.ram_override or prof["ram_mb"],
            "cpu_override": self.cpu_override,
            "ram_override": self.ram_override,
            "has_power_btn": prof["has_power_btn"],
            "status": self.status,
            "paused": self.paused,
            "vnc_connected": self.vnc.connected,
            "error": self.error_msg,
            "hw_state": dict(self.hw_state),
            "hw_devices": dict(self.hw_devices),
            "kernels": {
                d: self._kernel_path_for(d).is_file() for d in ("y1", "y2")
            },
        }

    def get_state(self) -> dict:
        with self._lock:
            return self.get_state_unlocked()


HTML = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>qemu emu</title>
<style>
  body { background:#000; color:#fff; font-family:system-ui,sans-serif; display:flex; flex-direction:column; align-items:center; margin:16px; }
  canvas { width:480px; height:360px; background:#000; display:block; }
  .wheel button { user-select:none; -webkit-user-select:none; touch-action:none; }
  .switcher button.active { font-weight:bold; text-decoration:underline; }
  .row { margin:4px 0; }
  #errBanner { display:none; color:#f66; font-family:monospace; white-space:pre-wrap; margin:6px 0; }
  #conOut { max-width:680px; max-height:240px; overflow:auto; font-size:12px; white-space:pre-wrap; }
</style>
</head>
<body>
  <div class="switcher row">
    <button id="btnY1" onclick="switchDevice('y1')">Y1</button>
    <button id="btnY2" onclick="switchDevice('y2')">Y2</button>
    <span id="statusPill">Connecting...</span>
    <button id="pauseBtn" onclick="sysAction('pause')">Pause</button>
    <button onclick="sysAction('reboot')">Reboot</button>
    <button onclick="sysAction('poweroff')">Power Off</button>
    <button onclick="switchDevice(curDevice)">Restart</button>
    <button onclick="saveScreenshot()">Screenshot</button>
  </div>
  <div id="errBanner"></div>
  <div class="bezel" id="bezel">
    <canvas id="scr" width="480" height="360"></canvas>
  </div>
  <div class="wheel row">
    <button data-code="103">Wheel -</button>
    <button data-code="158">MENU</button>
    <button data-code="108">Wheel +</button>
    <button data-code="105">Prev</button>
    <button data-code="232">Select</button>
    <button data-code="106">Skip</button>
    <button id="btnPower" data-code="116" style="display:none">Power</button>
    <button data-code="164">Play/pause</button>
    <button id="audBtn" onclick="toggleAudio()">Audio: OFF</button>
    <label>Vol <input type="range" id="vol" min="0" max="100" value="80" oninput="setVol()"></label>
  </div>
  <div class="hw row">
    <label>Battery <input type="range" id="bat" min="0" max="100" value="85" oninput="setHw()"> <span id="batVal">85%</span></label>
    <label><input type="checkbox" id="chg" onchange="setHw()"> Charging</label>
    <label><input type="checkbox" id="usb" onchange="setHw()"> USB</label>
    <label><input type="checkbox" id="hp" checked onchange="setHw()"> Headphones</label>
    <label>BL <input type="range" id="bl" min="0" max="255" value="165" oninput="setHw()"> <b id="blVal">165</b></label>
  </div>
  <details class="row">
    <summary>Hardware &amp; VM Settings (Enable / Disable)</summary>
    <div class="row">
      <label><input type="checkbox" id="dev_sdcard" checked> SD Card (mmcblk1)</label>
      <label><input type="checkbox" id="dev_emmc" checked> eMMC (mmcblk0)</label>
      <label><input type="checkbox" id="dev_sound" checked> Sound</label>
      <label><input type="checkbox" id="dev_input" checked> Input</label>
      <label><input type="checkbox" id="dev_net" checked> Network</label>
      <label><input type="checkbox" id="dev_rng" checked> RNG</label>
      <label><input type="checkbox" id="dev_share9p" checked> 9p HW Share</label>
    </div>
    <div class="row">
      <label>CPUs
        <select id="sel_cpus">
          <option value="0">Default</option>
          <option value="1">1</option>
          <option value="2">2</option>
          <option value="4">4</option>
        </select>
      </label>
      <label>RAM
        <select id="sel_ram">
          <option value="0">Default</option>
          <option value="256">256M</option>
          <option value="512">512M</option>
          <option value="1024">1024M</option>
        </select>
      </label>
      <button onclick="applyHwDevices()">Apply &amp; Restart VM</button>
    </div>
  </details>
  <div class="hint">Keys: Up/Down or Mouse Wheel = Scroll, Enter = Select, Esc/Backspace = Menu, Space = Play, Left/Right = Prev/Next, P = Power (Y2)</div>
  <details class="console row">
    <summary>Serial Console (ttyAMA0)</summary>
    <pre id="conOut"></pre>
  </details>
<script>
const cvs = document.getElementById('scr');
const ctx = cvs.getContext('2d');
const img = ctx.createImageData(480, 360);
let curDevice = 'y1';
let hwInited = false;

async function refreshFb() {
  try {
    const r = await fetch('/fb.bgra', {cache:'no-store'});
    if (r.ok) {
      const buf = new Uint8Array(await r.arrayBuffer());
      if (buf.length === 480 * 360 * 4) {
        const d = img.data;
        for (let i = 0; i < buf.length; i += 4) {
          d[i] = buf[i + 2]; d[i + 1] = buf[i + 1]; d[i + 2] = buf[i]; d[i + 3] = 255;
        }
        ctx.putImageData(img, 0, 0);
      }
    }
  } catch (e) {}
  setTimeout(refreshFb, 33);
}
refreshFb();

function applyState(s) {
  curDevice = s.device;
  document.getElementById('btnY1').classList.toggle('active', s.device === 'y1');
  document.getElementById('btnY2').classList.toggle('active', s.device === 'y2');
  document.getElementById('btnPower').style.display = s.has_power_btn ? '' : 'none';
  document.getElementById('pauseBtn').textContent = s.paused ? 'Resume' : 'Pause';

  const pill = document.getElementById('statusPill');
  if (s.status === 'running' && s.paused) {
    pill.textContent = `${s.name} (${s.cpus}C/${s.ram_mb}M) - Paused`;
  } else if (s.status === 'running' && s.vnc_connected) {
    pill.textContent = `${s.name} (${s.cpus}C/${s.ram_mb}M) - Running`;
  } else if (s.status === 'running') {
    pill.textContent = `${s.name} - Booting...`;
  } else {
    pill.textContent = `${s.name} - ${s.status}`;
  }

  const ban = document.getElementById('errBanner');
  if (s.error) {
    ban.textContent = s.error;
    ban.style.display = 'block';
  } else {
    ban.style.display = 'none';
  }

  if (s.hw_state) {
    document.getElementById('blVal').textContent = s.hw_state.bl;
    cvs.style.opacity = Math.max(0.15, s.hw_state.bl / 255);
  }
  if (!hwInited && s.hw_state && s.hw_devices) {
    hwInited = true;
    document.getElementById('bat').value = s.hw_state.bat;
    document.getElementById('batVal').textContent = s.hw_state.bat + '%';
    document.getElementById('chg').checked = !!s.hw_state.chg;
    document.getElementById('usb').checked = !!s.hw_state.usb;
    document.getElementById('hp').checked = !!s.hw_state.hp;
    document.getElementById('bl').value = s.hw_state.bl;
    for (const [k, v] of Object.entries(s.hw_devices)) {
      const el = document.getElementById('dev_' + k);
      if (el) el.checked = !!v;
    }
    document.getElementById('sel_cpus').value = String(s.cpu_override || 0);
    document.getElementById('sel_ram').value = String(s.ram_override || 0);
  }
}

async function pollState() {
  try {
    const r = await fetch('/api/state', {cache:'no-store'});
    if (r.ok) applyState(await r.json());
  } catch (e) {}
  setTimeout(pollState, 600);
}
pollState();

async function pollConsole() {
  const details = document.querySelector('details.console');
  if (details && details.open) {
    try {
      const r = await fetch('/api/console', {cache:'no-store'});
      if (r.ok) {
        const el = document.getElementById('conOut');
        const atBottom = el.scrollTop + el.clientHeight >= el.scrollHeight - 24;
        el.textContent = await r.text();
        if (atBottom) el.scrollTop = el.scrollHeight;
      }
    } catch (e) {}
  }
  setTimeout(pollConsole, 800);
}
pollConsole();

async function switchDevice(dev) {
  document.getElementById('statusPill').textContent = `Switching to ${dev.toUpperCase()}...`;
  try {
    const r = await fetch(`/api/switch?device=${encodeURIComponent(dev)}`, {method:'POST'});
    if (r.ok) applyState(await r.json());
  } catch (e) {}
}

async function sysAction(act) {
  try {
    const r = await fetch(`/api/${act}`, {method:'POST'});
    if (r.ok) applyState(await r.json());
  } catch (e) {}
}

function setHw() {
  const bat = document.getElementById('bat').value;
  const bl  = document.getElementById('bl').value;
  document.getElementById('batVal').textContent = bat + '%';
  document.getElementById('blVal').textContent = bl;
  cvs.style.opacity = Math.max(0.15, bl / 255);
  const chg = document.getElementById('chg').checked ? 1 : 0;
  const usb = document.getElementById('usb').checked ? 1 : 0;
  const hp  = document.getElementById('hp').checked ? 1 : 0;
  fetch(`/hw?bat=${bat}&chg=${chg}&usb=${usb}&hp=${hp}&bl=${bl}`).catch(()=>{});
}

async function applyHwDevices() {
  const body = {
    sdcard:  document.getElementById('dev_sdcard').checked,
    emmc:    document.getElementById('dev_emmc').checked,
    sound:   document.getElementById('dev_sound').checked,
    input:   document.getElementById('dev_input').checked,
    net:     document.getElementById('dev_net').checked,
    rng:     document.getElementById('dev_rng').checked,
    share9p: document.getElementById('dev_share9p').checked,
    cpus:    Number(document.getElementById('sel_cpus').value),
    ram_mb:  Number(document.getElementById('sel_ram').value),
  };
  document.getElementById('statusPill').textContent = 'Applying hardware & restarting...';
  try {
    const r = await fetch('/api/hw_devices', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify(body),
    });
    if (r.ok) applyState(await r.json());
  } catch (e) {}
}

function saveScreenshot() {
  const a = document.createElement('a');
  a.download = `nugget_${curDevice}_${Date.now()}.png`;
  a.href = cvs.toDataURL('image/png');
  a.click();
}

let audCtx = null, audGain = null, audOn = false, nextTime = 0;
function setVol() {
  if (audGain) audGain.gain.value = Number(document.getElementById('vol').value) / 100.0;
}
function toggleAudio() {
  audOn = !audOn;
  document.getElementById('audBtn').textContent = audOn ? 'Audio: ON' : 'Audio: OFF';
  if (audOn) {
    if (!audCtx) {
      audCtx = new (window.AudioContext || window.webkitAudioContext)({sampleRate: 44100});
      audGain = audCtx.createGain();
      audGain.gain.value = Number(document.getElementById('vol').value) / 100.0;
      audGain.connect(audCtx.destination);
    }
    if (audCtx.state === 'suspended') audCtx.resume();
    nextTime = audCtx.currentTime;
    pumpAudio();
  }
}
async function pumpAudio() {
  if (!audOn) return;
  try {
    const r = await fetch('/audio.pcm', {cache:'no-store'});
    if (r.ok) {
      const ab = await r.arrayBuffer();
      if (ab.byteLength >= 4) {
        const s16 = new Int16Array(ab);
        const frames = Math.floor(s16.length / 2);
        const buf = audCtx.createBuffer(2, frames, 44100);
        const ch0 = buf.getChannelData(0), ch1 = buf.getChannelData(1);
        for (let i = 0; i < frames; i++) {
          ch0[i] = s16[i * 2] / 32768.0;
          ch1[i] = s16[i * 2 + 1] / 32768.0;
        }
        const src = audCtx.createBufferSource();
        src.buffer = buf;
        src.connect(audGain);
        const now = audCtx.currentTime;
        if (nextTime < now) nextTime = now + 0.02;
        src.start(nextTime);
        nextTime += buf.duration;
      }
    }
  } catch (e) {}
  setTimeout(pumpAudio, 40);
}

const heldCodes = new Set();
function tap(code) { fetch('/key?code=' + code).catch(()=>{}); }
function keyDown(code) {
  if (heldCodes.has(code)) return;
  heldCodes.add(code);
  fetch(`/key?code=${code}&val=1`).catch(()=>{});
}
function keyUp(code) {
  if (!heldCodes.has(code)) return;
  heldCodes.delete(code);
  fetch(`/key?code=${code}&val=0`).catch(()=>{});
}
function releaseAll() {
  for (const code of Array.from(heldCodes)) keyUp(code);
}
document.querySelectorAll('.wheel button[data-code]').forEach((btn) => {
  const code = Number(btn.dataset.code);
  btn.addEventListener('pointerdown', (e) => { e.preventDefault(); keyDown(code); });
  btn.addEventListener('pointerup', () => keyUp(code));
  btn.addEventListener('pointerleave', () => keyUp(code));
  btn.addEventListener('pointercancel', () => keyUp(code));
  btn.addEventListener('contextmenu', (e) => e.preventDefault());
});
const keyMap = {
  ArrowUp:103, ArrowDown:108, Enter:232, Escape:158, Backspace:158,
  ' ':164, ArrowLeft:105, ArrowRight:106, p:116, P:116
};
document.addEventListener('keydown', (e) => {
  if (e.target && (e.target.tagName === 'INPUT' || e.target.tagName === 'SELECT')) return;
  if (keyMap[e.key] !== undefined) {
    e.preventDefault();
    if (!e.repeat) keyDown(keyMap[e.key]);
  }
});
document.addEventListener('keyup', (e) => {
  if (e.target && (e.target.tagName === 'INPUT' || e.target.tagName === 'SELECT')) return;
  if (keyMap[e.key] !== undefined) {
    e.preventDefault();
    keyUp(keyMap[e.key]);
  }
});
window.addEventListener('blur', releaseAll);
cvs.addEventListener('wheel', (e) => { e.preventDefault(); tap(e.deltaY > 0 ? 108 : 103); }, {passive:false});
</script>
</body>
</html>
""".encode("utf-8")

MANAGER: QemuSystemManager | None = None


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _send_json(self, obj: dict, code: int = 200) -> None:
        raw = json.dumps(obj).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(raw)

    def do_GET(self):
        assert MANAGER is not None
        parsed = urllib.parse.urlparse(self.path)
        qs = urllib.parse.parse_qs(parsed.query)

        if parsed.path == "/":
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.end_headers()
            self.wfile.write(HTML)
        elif parsed.path == "/fb.bgra":
            data = MANAGER.vnc.get_frame()
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)
        elif parsed.path == "/audio.pcm":
            data = MANAGER.audio.pop_pcm()
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)
        elif parsed.path == "/api/state":
            self._send_json(MANAGER.get_state())
        elif parsed.path == "/api/console":
            data = MANAGER.get_console().encode("utf-8", errors="replace")
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)
        elif parsed.path == "/hw":
            flat = {k: v[0] for k, v in qs.items() if v}
            MANAGER.update_hw_state(flat)
            self.send_response(204)
            self.end_headers()
        elif parsed.path == "/key":
            if "code" in qs:
                code = int(qs["code"][0])
                val = int(qs["val"][0]) if "val" in qs else None
                MANAGER.send_key(code, val)
            self.send_response(204)
            self.end_headers()
        else:
            self.send_response(404)
            self.end_headers()

    def do_POST(self):
        assert MANAGER is not None
        parsed = urllib.parse.urlparse(self.path)
        qs = urllib.parse.parse_qs(parsed.query)

        if parsed.path == "/api/switch":
            dev = (qs.get("device", ["y1"])[0]).lower()
            state = MANAGER.start_device(dev)
            self._send_json(state)
        elif parsed.path == "/api/pause":
            self._send_json(MANAGER.toggle_pause())
        elif parsed.path == "/api/reboot":
            MANAGER.reboot()
            self._send_json(MANAGER.get_state())
        elif parsed.path == "/api/poweroff":
            MANAGER.poweroff()
            self._send_json(MANAGER.get_state())
        elif parsed.path == "/api/hw_devices":
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length) if length > 0 else b"{}"
            try:
                cfg = json.loads(raw.decode("utf-8"))
            except Exception:
                cfg = {}
            state = MANAGER.update_hw_devices(cfg, restart=True)
            self._send_json(state)
        else:
            self.send_response(404)
            self.end_headers()


def main() -> int:
    global MANAGER
    parser = argparse.ArgumentParser(description="Nugget OS Full-System QEMU Emulator")
    parser.add_argument("--root-dir", default=str(SCRIPT_DIR.parent.parent))
    parser.add_argument("--emu-dir", default=os.environ.get("NUGGET_EMU_DIR", "/tmp/nugget_emu"))
    parser.add_argument("--device", choices=["y1", "y2"], default="y1")
    parser.add_argument("--initrd", required=True)
    parser.add_argument("--y1-sd", default="")
    parser.add_argument("--y2-sd", default="")
    parser.add_argument("--y1-kernel", default="")
    parser.add_argument("--y2-kernel", default="")
    parser.add_argument("--port", type=int, default=int(os.environ.get("NUGGET_EMU_PORT", "8765")))
    parser.add_argument("--vnc-display", type=int, default=7)
    parser.add_argument("--audio", default="wav")
    args = parser.parse_args()

    MANAGER = QemuSystemManager(args)

    def handle_sig(signum, frame):
        if MANAGER is not None:
            MANAGER.stop()
        sys.exit(0)

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    MANAGER.start_device(args.device)
    print(f"Nugget OS Full-System Emulator running at http://127.0.0.1:{args.port}", flush=True)
    server = http.server.ThreadingHTTPServer(("0.0.0.0", args.port), Handler)
    try:
        server.serve_forever()
    finally:
        MANAGER.stop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
