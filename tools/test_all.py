#!/usr/bin/env python3
"""EthBridge 一键全流程测试脚本（仅依赖 Python 标准库）。

覆盖：编译 -> 模块加载 -> scan -> attach/ls/sysfs -> xfer -> apply
     -> RS-485 (termios / TIOCGRS485 / 数据回环)
     -> SocketCAN (Classic / FD / 数据回环)
     -> 重启重连配置重放 (可选) -> detach / rmmod / dmesg 检查
"""

from __future__ import annotations

import argparse
import datetime
import fcntl
import json
import os
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import time
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
ALIAS_LINK = Path("/dev/ethbridge/selftest_rs485")

TIOCGRS485 = 0x542E
TIOCSRS485 = 0x542F
SER_RS485_ENABLED = 1 << 0

SOL_CAN_RAW = 101
CAN_RAW_LOOPBACK = 3
CAN_RAW_FD_FRAMES = 5
CANFD_BRS = 0x01

MAC_RE = re.compile(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}")
CH_RE = re.compile(r"^\s+ch\s+(\d+)\s+(\S+)\s+->\s*(\S*)$")


class TestRunner:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.ebctl = Path(os.environ.get("EBCTL", str(ROOT_DIR / "build/ebctl")))
        self.ko_path = Path(os.environ.get("KO_PATH", str(ROOT_DIR / "build/driver/ethbridge.ko")))
        self.mac: str = args.mac or ""
        self.passed = 0
        self.failed = 0
        self.skipped = 0
        self.loaded_by_script = False
        self.attached_by_script = False
        self.can_up_list: list[str] = []
        self.tmp_dir = Path(tempfile.mkdtemp(prefix="ethbridge-test."))
        self.dmesg_since = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")

    def ok(self, msg: str) -> None:
        self.passed += 1
        print(f"\033[32m[PASS]\033[0m {msg}")

    def err(self, msg: str) -> None:
        self.failed += 1
        print(f"\033[31m[FAIL]\033[0m {msg}")

    def skip(self, msg: str) -> None:
        self.skipped += 1
        print(f"\033[33m[SKIP]\033[0m {msg}")

    def info(self, msg: str) -> None:
        print(f"\033[36m[INFO]\033[0m {msg}")

    @staticmethod
    def run(cmd: list[str], check: bool = False) -> subprocess.CompletedProcess[str]:
        return subprocess.run(cmd, text=True, capture_output=True, check=check)

    def ebctl_cmd(self, *args: str) -> subprocess.CompletedProcess[str]:
        return self.run([str(self.ebctl), *args])

    def xfer_json(self, ch: str, ctrl: str) -> tuple[bool, dict | None, str]:
        cp = self.ebctl_cmd("xfer", self.mac, ch, ctrl)
        out = (cp.stdout + cp.stderr).strip()
        if cp.returncode != 0 or "STATUS_OK" not in cp.stdout:
            return False, None, out
        lines = [ln.strip() for ln in cp.stdout.splitlines() if ln.strip()]
        body = "\n".join(lines[1:]) if len(lines) > 1 else ""
        if not body:
            return True, {}, out
        try:
            return True, json.loads(body), out
        except json.JSONDecodeError:
            return True, None, out

    @staticmethod
    def module_loaded() -> bool:
        cp = subprocess.run(["lsmod"], text=True, capture_output=True)
        return any(ln.split()[0] == "ethbridge" for ln in cp.stdout.splitlines()[1:] if ln.strip())

    def parse_channels(self, ls_out: str) -> dict[str, tuple[str, str, str]]:
        """返回首个 rs485 与首个 can 通道: {'rs485': (id, name, dev), 'can': ...}"""
        found: dict[str, tuple[str, str, str]] = {}
        for line in ls_out.splitlines():
            m = CH_RE.match(line)
            if not m:
                continue
            cid, cname, dname = m.groups()
            if cname.endswith(":rs485") and "rs485" not in found:
                found["rs485"] = (cid, cname, dname)
            elif cname.endswith(":can") and "can" not in found:
                found["can"] = (cid, cname, dname)
        return found

    def set_can_link(self, dev: str, fd: bool, bitrate: int = 1000000, dbitrate: int = 5000000) -> None:
        self.run(["ip", "link", "set", dev, "down"])
        cmd = ["ip", "link", "set", dev, "type", "can", "bitrate", str(bitrate)]
        if fd:
            cmd += ["dbitrate", str(dbitrate), "fd", "on"]
        else:
            cmd += ["fd", "off"]
        self.run(cmd, check=True)
        self.run(["ip", "link", "set", dev, "up"], check=True)
        if dev not in self.can_up_list:
            self.can_up_list.append(dev)

    # ------------------------------------------------------------------
    # 各阶段测试
    # ------------------------------------------------------------------
    def step_build_and_load(self) -> bool:
        if self.args.build or not self.ebctl.is_file() or not self.ko_path.is_file():
            self.info("1. 编译内核模块与 ebctl...")
            cp = self.run(["make", "-C", str(ROOT_DIR), "driver", "host"])
            if cp.returncode != 0:
                self.err(f"make driver host 编译失败:\n{cp.stderr or cp.stdout}")
                return False
            self.ok("make driver host 编译成功")
        else:
            self.info(f"1. 使用已有构建产物 ({self.ko_path}, {self.ebctl})")

        self.info("2. 检查/加载内核模块 ethbridge.ko...")
        if self.args.reload and self.module_loaded():
            cp = self.run(["rmmod", "ethbridge"])
            if cp.returncode != 0:
                self.err(f"rmmod ethbridge 失败: {cp.stderr.strip()}")
                return False

        if self.module_loaded():
            self.ok("ethbridge 模块已加载")
        else:
            cp = self.run(["insmod", str(self.ko_path)])
            if cp.returncode != 0:
                self.err(f"insmod {self.ko_path} 失败: {cp.stderr.strip()}")
                return False
            self.loaded_by_script = True
            self.ok(f"insmod {self.ko_path} 成功")

        cp = self.ebctl_cmd("ls")
        if cp.returncode != 0:
            self.err(f"ebctl ls 失败: {cp.stderr.strip()}")
            return False
        self.ok("Generic Netlink 通信正常 (ebctl ls)")
        return True

    def step_scan_and_attach(self) -> dict[str, tuple[str, str, str]] | None:
        self.info(f"3. 在网卡 {self.args.iface} 上扫描在线节点...")
        cp = self.ebctl_cmd("scan", "-timeout", str(self.args.scan_timeout), self.args.iface)
        scan_out = (cp.stdout + cp.stderr).strip()
        if not self.mac:
            m = MAC_RE.search(cp.stdout)
            if m:
                self.mac = m.group(0)
        if not self.mac:
            self.err(f"ebctl scan 未在 {self.args.iface} 发现节点 (输出: {scan_out})")
            return None
        self.ok(f"ebctl scan 发现节点 MAC={self.mac}")

        self.info(f"4. 挂载节点 {self.mac} 并检查通道设备...")
        ls_before = self.ebctl_cmd("ls").stdout
        if self.mac.lower() in ls_before.lower():
            self.info(f"节点 {self.mac} 已挂载，复用当前挂载状态")
        else:
            cp = self.ebctl_cmd("attach", self.args.iface, self.mac)
            if cp.returncode != 0:
                self.err(f"ebctl attach 失败: {(cp.stdout + cp.stderr).strip()}")
                return None
            self.attached_by_script = True
            self.ok(f"ebctl attach {self.args.iface} {self.mac} 成功")

        time.sleep(0.3)
        ls_out = self.ebctl_cmd("ls").stdout
        if self.mac.lower() in ls_out.lower() and "link=online" in ls_out:
            self.ok("ebctl ls 显示节点 online")
        else:
            self.err(f"ebctl ls 状态异常:\n{ls_out}")

        channels = self.parse_channels(ls_out)
        self.info(f"发现代表通道: {channels}")

        if "rs485" in channels:
            cid, cname, dname = channels["rs485"]
            sys_cid = Path(f"/sys/class/tty/{dname}/ch_id")
            if Path(f"/dev/{dname}").exists() and sys_cid.is_file() and sys_cid.read_text().strip() == cid:
                self.ok(f"TTY 设备 /dev/{dname} 与 sysfs 属性正常")
            else:
                self.err(f"TTY 设备 /dev/{dname} 或 sysfs 属性缺失")
            by_mac = Path(f"/dev/ethbridge/by-mac/{self.mac.lower()}/{cname}")
            if by_mac.is_symlink():
                self.ok(f"udev by-mac 软链存在 ({by_mac})")
            else:
                self.skip("udev by-mac 软链不存在（可能未安装 99-ethbridge.rules）")

        if "can" in channels:
            cid, _, dname = channels["can"]
            sys_cid = Path(f"/sys/class/net/{dname}/ch_id")
            if Path(f"/sys/class/net/{dname}").is_dir() and sys_cid.is_file() and sys_cid.read_text().strip() == cid:
                self.ok(f"SocketCAN 设备 {dname} 与 sysfs 属性正常")
            else:
                self.err(f"SocketCAN 设备 {dname} 或 sysfs 属性缺失")

        return channels

    def step_xfer(self) -> None:
        self.info("5. 测试控制面 ebctl xfer...")
        for name, code in [
            ("NODE_INFO", "0002"),
            ("NODE_DISCOVER", "0001"),
            ("NODE_STATE_GET", "0004"),
            ("NODE_STATS_GET", "0006"),
        ]:
            cp = self.ebctl_cmd("xfer", self.mac, "sys", code)
            if cp.returncode == 0 and "STATUS_OK" in cp.stdout:
                self.ok(f"ebctl xfer {name} (0x{code})")
            else:
                self.err(f"ebctl xfer {name} (0x{code}): {(cp.stdout + cp.stderr).strip()}")

    def step_apply(self, channels: dict[str, tuple[str, str, str]]) -> None:
        self.info("6. 测试 ebctl apply 配置下发...")
        if "rs485" not in channels:
            self.skip("无 RS-485 通道，跳过 ebctl apply")
            return
        _, cname, _ = channels["rs485"]
        cfg = {
            "interface": self.args.iface,
            "ctrl_timeout_ms": 200,
            "ctrl_retries": 3,
            "nodes": [
                {
                    "node_mac": self.mac,
                    "target_state": "run",
                    "heartbeat_interval_ms": 200,
                    "watchdog": {
                        "timeout_ms": 1500,
                        "on_timeout": "safe_stop",
                        "on_link_down": "wait_timeout",
                    },
                    "channels": [
                        {
                            "channel": cname,
                            "device_path": str(ALIAS_LINK),
                            "state": "enabled",
                            "setting": {
                                "baud_rate": 115200,
                                "data_bits": 8,
                                "parity": "none",
                                "stop_bits": 1,
                            },
                        }
                    ],
                }
            ],
        }
        cfg_file = self.tmp_dir / "apply.json"
        cfg_file.write_text(json.dumps(cfg, indent=2))
        cp = self.ebctl_cmd("apply", str(cfg_file))
        if cp.returncode == 0 and ALIAS_LINK.is_symlink():
            self.ok(f"ebctl apply 成功且创建业务别名软链 {ALIAS_LINK}")
        else:
            self.err(f"ebctl apply 失败或别名软链未创建: {(cp.stdout + cp.stderr).strip()}")

    def step_rs485(self, channels: dict[str, tuple[str, str, str]]) -> None:
        self.info("7. 测试 RS-485 TTY 流程...")
        if "rs485" not in channels:
            self.skip("无 RS-485 通道，跳过 TTY 测试")
            return
        cid, _, dname = channels["rs485"]
        dev_path = f"/dev/{dname}"

        # 7.1 stty termios 同步
        self.run(["stty", "-F", dev_path, "57600", "cs8", "parenb", "-parodd", "-cstopb", "raw", "-echo"])
        ok, cfg, raw = self.xfer_json(cid, "0201")
        if ok and cfg and cfg.get("baud_rate") == 57600 and cfg.get("parity") == "even":
            self.ok("stty set_termios (57600 8E1) 已同步到固件")
        else:
            self.err(f"stty set_termios 未正确同步 (固件返回: {raw})")
        self.run(["stty", "-F", dev_path, "115200", "cs8", "-parenb", "-cstopb", "raw", "-echo"])

        # 7.2 TIOCGRS485 / TIOCSRS485 ioctl
        fd = os.open(dev_path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            buf1 = bytearray(32)
            fcntl.ioctl(fd, TIOCGRS485, buf1, True)
            f1 = struct.unpack_from("<I", buf1, 0)[0]
            buf2 = bytearray(32)
            fcntl.ioctl(fd, TIOCSRS485, buf2, True)
            f2 = struct.unpack_from("<I", buf2, 0)[0]
            if (f1 & SER_RS485_ENABLED) and (f2 & SER_RS485_ENABLED):
                self.ok("TIOCGRS485 / TIOCSRS485 返回 SER_RS485_ENABLED")
            else:
                self.err(f"TIOCGRS485/TIOCSRS485 flags 异常: {f1:#x}, {f2:#x}")
        except OSError as exc:
            self.err(f"TIOCGRS485/TIOCSRS485 ioctl 失败: {exc}")
        finally:
            os.close(fd)

        # 7.3 数据面回环
        if self.args.no_loopback:
            return
        if self.args.rs485_pair:
            tx_dev, rx_dev = self.args.rs485_pair.split(",", 1)
            desc = f"物理对 ({tx_dev} -> {rx_dev})"
        else:
            self.ebctl_cmd("xfer", self.mac, cid, "1101", "02000000")
            tx_dev = rx_dev = dev_path
            desc = f"通道回环 ({dev_path})"

        tx_fd = os.open(tx_dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        rx_fd = tx_fd if tx_dev == rx_dev else os.open(rx_dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            termios.tcflush(rx_fd, termios.TCIFLUSH)
            payload = b"ETHBRIDGE_RS485_PING_0123456789"
            os.write(tx_fd, payload)
            termios.tcdrain(tx_fd)
            got = b""
            deadline = time.monotonic() + 1.5
            while time.monotonic() < deadline and payload not in got:
                r, _, _ = select.select([rx_fd], [], [], 0.2)
                if r:
                    got += os.read(rx_fd, 256)
            if payload in got:
                self.ok(f"RS-485 数据面收发与 tcdrain 正常 [{desc}]")
            else:
                self.err(f"RS-485 数据面收发失败 [{desc}]: got={got!r}")
        except OSError as exc:
            self.err(f"RS-485 数据面收发异常 [{desc}]: {exc}")
        finally:
            os.close(tx_fd)
            if rx_fd != tx_fd:
                os.close(rx_fd)
            if not self.args.rs485_pair:
                self.ebctl_cmd("xfer", self.mac, cid, "1101", "01000000")

    def step_can(self, channels: dict[str, tuple[str, str, str]]) -> None:
        self.info("8. 测试 SocketCAN 流程...")
        if "can" not in channels:
            self.skip("无 CAN 通道，跳过 SocketCAN 测试")
            return
        cid, _, cdev = channels["can"]

        # 8.1 Classic CAN 1Mbps
        try:
            self.set_can_link(cdev, fd=False, bitrate=1000000)
            ok, cfg, raw = self.xfer_json(cid, "0201")
            if ok and cfg and cfg.get("bitrate") == 1000000 and cfg.get("fd") is False:
                self.ok(f"SocketCAN Classic 1Mbps 配置同步到固件 ({cdev})")
            else:
                self.err(f"SocketCAN Classic 配置同步失败 (固件返回: {raw})")
        except subprocess.CalledProcessError as exc:
            self.err(f"SocketCAN Classic up 失败: {exc.stderr.strip()}")
            return

        # 8.2 CAN-FD 1Mbps / 5Mbps
        try:
            self.set_can_link(cdev, fd=True, bitrate=1000000, dbitrate=5000000)
            ok, cfg, raw = self.xfer_json(cid, "0201")
            if ok and cfg and cfg.get("fd") is True and cfg.get("data_bitrate") == 5000000:
                self.ok(f"SocketCAN CAN-FD 1M/5M 配置同步到固件 ({cdev})")
            else:
                self.err(f"SocketCAN CAN-FD 配置同步失败 (固件返回: {raw})")
        except subprocess.CalledProcessError as exc:
            self.err(f"SocketCAN CAN-FD up 失败: {exc.stderr.strip()}")
            return

        # 8.3 数据面回环 (Classic + FD)
        if self.args.no_loopback:
            return
        if self.args.can_pair:
            tx_can, rx_can = self.args.can_pair.split(",", 1)
            for dev in (tx_can, rx_can):
                self.set_can_link(dev, fd=True, bitrate=1000000, dbitrate=5000000)
            desc = f"物理对 ({tx_can} -> {rx_can})"
        else:
            self.ebctl_cmd("xfer", self.mac, cid, "1101", "02000000")
            tx_can = rx_can = cdev
            desc = f"通道回环 ({cdev})"

        def open_can(iface: str, disable_local_loopback: bool = False) -> socket.socket:
            s = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
            s.setsockopt(SOL_CAN_RAW, CAN_RAW_FD_FRAMES, 1)
            if disable_local_loopback:
                s.setsockopt(SOL_CAN_RAW, CAN_RAW_LOOPBACK, 0)
            s.bind((iface,))
            return s

        # 同接口回环时关闭内核本地 loopback，确保帧确实经过以太网与固件回环
        tx = open_can(tx_can, disable_local_loopback=(tx_can == rx_can))
        rx = open_can(rx_can)
        try:
            # Classic CAN (16B)
            c_data = b"\x11\x22\x33\x44\x55\x66\x77\x88"
            tx.send(struct.pack("=IBBBB8s", 0x123, 8, 0, 0, 0, c_data))
            r, _, _ = select.select([rx], [], [], 1.0)
            assert r, "Classic CAN RX timeout"
            pkt = rx.recv(72)
            rid, rlen = struct.unpack_from("=IB", pkt, 0)
            assert rid == 0x123 and rlen == 8 and pkt[8:16] == c_data, f"Classic mismatch: {rid:#x} len={rlen}"

            # CAN-FD (72B)
            fd_data = bytes(range(16))
            tx.send(struct.pack("=IBBBB64s", 0x234, 16, CANFD_BRS, 0, 0, fd_data.ljust(64, b"\x00")))
            r, _, _ = select.select([rx], [], [], 1.0)
            assert r, "CAN-FD RX timeout"
            pkt = rx.recv(72)
            fid, flen, _ = struct.unpack_from("=IBB", pkt, 0)
            assert fid == 0x234 and flen == 16 and pkt[8:24] == fd_data, f"FD mismatch: {fid:#x} len={flen}"

            self.ok(f"SocketCAN Classic + CAN-FD 数据面收发正常 [{desc}]")
        except (AssertionError, OSError) as exc:
            self.err(f"SocketCAN 数据面收发失败 [{desc}]: {exc}")
        finally:
            tx.close()
            rx.close()
            if not self.args.can_pair:
                self.ebctl_cmd("xfer", self.mac, cid, "1101", "01000000")

    def step_reboot_reconnect(self, channels: dict[str, tuple[str, str, str]]) -> None:
        if not self.args.test_reboot:
            self.skip("重连与配置重放测试未开启（可加 --test-reboot 启用）")
            return

        self.info("9. 触发下位机重启，验证重连与 TTY/CAN 配置重放...")
        tty_fd: int | None = None
        try:
            if "rs485" in channels:
                _, _, dname = channels["rs485"]
                dev_path = f"/dev/{dname}"
                self.run(["stty", "-F", dev_path, "38400", "cs8", "parenb", "-parodd", "-cstopb", "raw", "-echo"])
                tty_fd = os.open(dev_path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)

            self.ebctl_cmd("xfer", "-no-ack", self.mac, "sys", "1004", "ff525354")

            reconnected = False
            for _ in range(30):
                time.sleep(0.5)
                ls_out = self.ebctl_cmd("ls").stdout
                if self.mac.lower() in ls_out.lower() and "link=online" in ls_out:
                    dm = self.run(["dmesg", "--since", self.dmesg_since]).stdout
                    if "reconnected after reboot" in dm:
                        reconnected = True
                        break

            if not reconnected:
                self.err("等待下位机重启重连超时")
                return

            self.ok("下位机重启后驱动自动重连成功")
            if "rs485" in channels:
                ok, cfg, raw = self.xfer_json(channels["rs485"][0], "0201")
                if ok and cfg and cfg.get("baud_rate") == 38400:
                    self.ok("重连后 TTY termios (38400 8E1) 自动重放成功")
                else:
                    self.err(f"重连后 TTY termios 未重放 (固件返回: {raw})")
            if "can" in channels:
                ok, cfg, raw = self.xfer_json(channels["can"][0], "0201")
                if ok and cfg and cfg.get("fd") is True and cfg.get("data_bitrate") == 5000000:
                    self.ok("重连后 SocketCAN (1M/5M FD) 配置自动重放成功")
                else:
                    self.err(f"重连后 SocketCAN 配置未重放 (固件返回: {raw})")
        finally:
            if tty_fd is not None:
                os.close(tty_fd)

    def step_teardown_and_dmesg(self) -> None:
        self.info("10. 清理并验证 detach / rmmod / dmesg...")
        for dev in self.can_up_list:
            self.run(["ip", "link", "set", dev, "down"])
        self.can_up_list.clear()

        if self.attached_by_script:
            cp = self.ebctl_cmd("detach", self.mac)
            self.attached_by_script = False
            if cp.returncode == 0 and self.mac.lower() not in self.ebctl_cmd("ls").stdout.lower():
                self.ok(f"ebctl detach {self.mac} 成功且通道已注销")
            else:
                self.err(f"ebctl detach {self.mac} 失败: {(cp.stdout + cp.stderr).strip()}")

        if self.loaded_by_script:
            cp = self.run(["rmmod", "ethbridge"])
            self.loaded_by_script = False
            if cp.returncode == 0:
                self.ok("rmmod ethbridge 卸载干净")
            else:
                self.err(f"rmmod ethbridge 失败: {cp.stderr.strip()}")

        dm = self.run(["dmesg", "--since", self.dmesg_since]).stdout
        errs = [
            ln for ln in dm.splitlines()
            if re.search(r"BUG:|WARNING:|KASAN:|Call Trace:|ethbridge.*failed", ln)
        ]
        if errs:
            self.err("dmesg 发现内核告警/错误:\n" + "\n".join(errs))
        else:
            self.ok("dmesg 检查无内核告警或错误")

    def cleanup(self) -> None:
        for dev in self.can_up_list:
            self.run(["ip", "link", "set", dev, "down"])
        if ALIAS_LINK.is_symlink():
            ALIAS_LINK.unlink(missing_ok=True)
        if self.mac and self.attached_by_script and self.ebctl.is_file():
            self.ebctl_cmd("detach", self.mac)
        if self.loaded_by_script:
            self.run(["rmmod", "ethbridge"])
        shutil.rmtree(self.tmp_dir, ignore_errors=True)

    def run_all(self) -> int:
        try:
            if not self.step_build_and_load():
                return 1
            channels = self.step_scan_and_attach()
            if channels is None:
                return 1
            self.step_xfer()
            self.step_apply(channels)
            self.step_rs485(channels)
            self.step_can(channels)
            self.step_reboot_reconnect(channels)
            self.step_teardown_and_dmesg()
        finally:
            self.cleanup()

        print("\n========================================")
        print(f"测试完成: PASS={self.passed}  FAIL={self.failed}  SKIP={self.skipped}")
        print("========================================")
        return 0 if self.failed == 0 else 1


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="EthBridge 一键全流程功能测试脚本",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Examples:\n"
            "  sudo ./tools/test_all.py -i enp0s31f6\n"
            "  sudo ./tools/test_all.py -i enp0s31f6 --build --reload --test-reboot\n"
            "  sudo ./tools/test_all.py -i enp0s31f6 --rs485-pair /dev/ttyEB0,/dev/ttyEB1 --can-pair ebcan0,ebcan1\n"
        ),
    )
    p.add_argument("-i", "--iface", default="enp0s31f6", help="以太网卡名 (默认: enp0s31f6)")
    p.add_argument("-m", "--mac", default="", help="指定下位机 MAC (默认自动通过 ebctl scan 发现)")
    p.add_argument("--scan-timeout", type=int, default=1000, help="scan 超时时间 ms (默认: 1000)")
    p.add_argument("--build", action="store_true", help="测试前重新编译驱动与 ebctl")
    p.add_argument("--reload", action="store_true", help="强制重载 build/driver/ethbridge.ko 并在结束时卸载")
    p.add_argument("--test-reboot", action="store_true", help="触发下位机重启，验证重连与 TTY/CAN 配置重放")
    p.add_argument("--no-loopback", action="store_true", help="跳过数据面回环收发测试")
    p.add_argument("--rs485-pair", default="", help="物理互连 RS-485 设备对 (如 /dev/ttyEB0,/dev/ttyEB1)")
    p.add_argument("--can-pair", default="", help="物理互连 CAN 接口对 (如 ebcan0,ebcan1)")
    return p.parse_args()


def main() -> int:
    args = parse_args()
    if os.geteuid() != 0:
        print("ERROR: 请使用 sudo 运行此脚本（需要 insmod / CAP_NET_RAW / CAP_NET_ADMIN / ip link）", file=sys.stderr)
        return 1
    return TestRunner(args).run_all()


if __name__ == "__main__":
    sys.exit(main())
