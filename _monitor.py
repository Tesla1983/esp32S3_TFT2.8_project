import serial, time, sys

s = serial.Serial('COM3', 115200, timeout=0.2)

# ---- 复位芯片（模拟 esptool hard_reset，RTS=EN, DTR=GPIO0）----
try:
    s.setDTR(False); s.setRTS(True)           # EN 低（复位态）
    time.sleep(0.15)
    s.setRTS(False)                            # EN 高（重新运行）
    time.sleep(0.05)
    s.setRTS(True); s.setDTR(True)
    time.sleep(0.15)
    s.setDTR(False); s.setRTS(False)           # EN 高 -> 启动
    time.sleep(0.2)
except Exception as e:
    print("reset warn:", e, flush=True)

end = time.time() + 16
print("=== capture start (reset) ===", flush=True)
try:
    while time.time() < end:
        data = s.read(4096)
        if data:
            sys.stdout.write(data.decode('utf-8', errors='replace'))
            sys.stdout.flush()
except serial.SerialException as e:
    print("Serial error:", e, flush=True)
finally:
    s.close()
    print("\n=== capture done ===", flush=True)