#!/usr/bin/env python3
"""抓取 ESP32-P4 串口日志（非交互，适合 AI/脚本使用）。
用法: python scripts/p4log.py [秒数，默认 25] [--reset] [--cmd "free"]
  --reset  先复位板子，抓完整启动日志；不加则不复位
  --cmd    先向设备串口控制台发送一条命令
"""
import argparse, glob, re, sys, time
import serial

a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
a.add_argument("seconds", nargs="?", type=float, default=25)
a.add_argument("--reset", action="store_true")
a.add_argument("--cmd")
o = a.parse_args()
ports = glob.glob("/dev/serial/by-id/usb-1a86_USB_Single_Serial_*")
if not ports:
    sys.exit("未找到 CH343 串口，检查 USB 线")
s = serial.Serial()
s.port, s.baudrate, s.timeout = ports[0], 115200, 0.2
# 复位电路: DTR 释放且 RTS 有效时 EN 拉低。先放 RTS 再放 DTR，避免打开串口时误复位
s.rts, s.dtr = False, True
s.open()
s.dtr = False
if o.reset:
    s.rts = True; time.sleep(0.1); s.rts = False
if o.cmd:
    s.write(o.cmd.encode() + b"\r\n")
end = time.time() + o.seconds
buf = b""
def emit(line):
    print(re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", line.decode("utf-8", "replace")).replace("\r", ""), flush=True)
while time.time() < end:
    buf += s.read(4096)
    *lines, buf = buf.split(b"\n")
    for l in lines:
        emit(l)
if buf:
    emit(buf)
