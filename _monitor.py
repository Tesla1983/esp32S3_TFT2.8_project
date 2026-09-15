"""串口日志抓取（复位芯片后原样按字节写入文件，避免中文乱码）。

用法:
    python _monitor.py [端口] [采集秒数] [输出文件]
默认:
    python _monitor.py COM3 200 benchmark_log.txt

说明:
    - 通过 DTR/RTS 模拟 esptool 的 hard-reset，因此能抓到从 rst:0x.. 开始的完整启动日志；
    - 直接写原始字节（不经 PowerShell 重新编码），所以日志里中文可读；
    - LVGL benchmark 全流程约 75 秒（自检约 3 秒 + 16 个场景），默认 200 秒足够。
"""
import io
import os
import sys
import time

import serial

port = sys.argv[1] if len(sys.argv) > 1 else 'COM3'
dur = float(sys.argv[2]) if len(sys.argv) > 2 else 200.0
outfile = sys.argv[3] if len(sys.argv) > 3 else 'benchmark_log.txt'

s = serial.Serial(port, 115200, timeout=0.2)
f = io.open(outfile, 'wb', buffering=0)

# hard reset like esptool: RTS=EN, DTR=GPIO0
try:
    s.setDTR(False); s.setRTS(True)
    time.sleep(0.15)
    s.setRTS(False)
    time.sleep(0.05)
    s.setRTS(True); s.setDTR(True)
    time.sleep(0.15)
    s.setDTR(False); s.setRTS(False)
    time.sleep(0.2)
except Exception as e:
    f.write(("reset warn: %s\n" % e).encode('utf-8'))

f.write(("=== capture start (reset), %s for %.0fs ===\n" % (port, dur)).encode('utf-8'))

try:
    end = time.time() + dur
    while time.time() < end:
        data = s.read(4096)
        if data:
            f.write(data)
except serial.SerialException as e:
    f.write(("Serial error: %s\n" % e).encode('utf-8'))
finally:
    f.write(b"\n=== capture done ===\n")
    f.close()
    s.close()

print("captured %s (%d bytes)" % (outfile, os.path.getsize(outfile)))
