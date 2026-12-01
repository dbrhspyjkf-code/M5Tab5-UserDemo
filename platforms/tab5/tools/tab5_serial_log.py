import subprocess
import sys
import time
import glob

LOG = "/tmp/radio-watch.log"
BAUD = 115200


def find_port() -> str:
    """自动找 Tab5 串口: 以 1301 结尾优先 (旧 1301 / 重编号后 11301 都命中),
    兜底第一个 usbmodem 口。2026-12-01 实锤 USB hub 变化会整体重编号
    (1301→11301, 12401→11401), 硬编码端口会静默打不开。"""
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    if not ports:
        return ""
    pref = [p for p in ports if p.endswith("1301")]
    return (pref or ports)[0]


def one_round(port: str) -> float:
    with open(LOG, "ab", buffering=0) as f:
        f.write(f"\n===== watcher start {time.strftime('%F %T')} ({port}) =====\n".encode())
    p = subprocess.Popen(
        ["python3", "-u", "-c", f"""
import os, serial, sys
try:
    s = serial.Serial('{port}', {BAUD}, timeout=2)
    while True:
        if os.getppid() == 1:
            sys.exit(0)  # 父壳被 pkill 后自己成了孤儿 → 退出让出串口, 否则 app-flash 必败
        b = s.read(4096)
        if not b:
            sys.stdout.flush()
            continue
        sys.stdout.buffer.write(b)
        sys.stdout.buffer.flush()
except Exception as e:
    sys.stderr.write(str(e))
    sys.exit(1)
"""],
        stdout=open(LOG, "ab", buffering=0),
        stderr=subprocess.DEVNULL,
    )
    t0 = time.time()
    while p.poll() is None and time.time() - t0 < 3600 * 6:
        time.sleep(1)   # 1s 轮询: 子进程异常退出即刻进入重连 (崩溃现场窗口最小化)
    p.terminate()
    p.wait()
    return time.time() - t0


if __name__ == "__main__":
    while True:
        port = find_port()
        if not port:
            print("no usbmodem port found, retrying…", file=sys.stderr)
            time.sleep(2)
            continue
        try:
            dur = one_round(port)
            print(f"round ended after {dur:.0f}s, reconnecting…", file=sys.stderr)
        except Exception as e:
            print(f"round error: {e}", file=sys.stderr)
        time.sleep(0.2)   # 重连零延迟 (USB-Serial/JTAG 断连后立刻抢回)
