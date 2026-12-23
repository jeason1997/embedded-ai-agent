"""Serial acceptance test for a dedicated, idle ESP-IDF board with empty slots.

Requires pyserial. All Lua execution and decisions happen on the board.
No cloud requests, hardware grants, or chat messages.
"""
import argparse
import time

import serial


def exercise(port):
    def send(command, expected):
        port.write(("/lua " + command + "\n").encode())
        end = time.monotonic() + 6
        while time.monotonic() < end:
            line = port.readline().decode(errors="replace").strip()
            if any(x in line for x in ("Guru","panic","assert","Stack","Backtrace","rst:","Brownout","watchdog","abort","failed:","ELF file")):
                print(line)
            if line.startswith(("[lua] pins", "[lua] fault", "[lua] rollback")):
                continue
            if line.startswith("[lua] "):
                print(command.split()[0], line)
                if expected not in line:
                    raise RuntimeError(f"expected {expected}, received {line}")
                return
        raise TimeoutError(command.split()[0])

    def install(slot, code):
        send(f"stage {slot} {code}", "staged")
        send(f"show {slot}", "reviewed")
        send(f"install {slot}", "ok")

    for slot in range(2):
        send(f"status {slot}", f"slot={slot} v=0 running=0")
    try:
        send("stage 0 while true do end", "instruction limit")
        install(0, "while true do publish(23) wait_ms(100) end")
        install(0, "wait_ms(100) missing()")
        time.sleep(.5)
        send("status 0", "v=1 running=1")
        install(1, "local f=0 while true do local t=sample(0,400) "
                   "if not t then f=-1 elseif t>=30 then f=1 elseif t<=25 then f=0 end "
                   "publish(f) wait_ms(50) end")
        for temperature, state in [(23, 0), (32, 1), (27, 1), (24, 0)]:
            install(0, f"while true do publish({temperature}) wait_ms(120) end")
            time.sleep(.2)
            send("status 1", f"value={state}.000")
        install(0, "publish(31) while true do wait_ms(2000) end")
        time.sleep(.65)
        send("status 1", "value=-1.000")
        send("rollback 0", "ok")
        time.sleep(.2)
        send("status 1", "value=0.000")
        send("stop 1", "ok")
        send("status 1", "running=0")
        send("start 1", "ok")
    finally:
        for slot in (1, 0):
            send(f"remove {slot}", "ok")
            send(f"status {slot}", "v=0 running=0")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    args = parser.parse_args()
    board = serial.Serial(None, 115200, timeout=.25)
    board.dtr = board.rts = False
    board.port = args.port
    with board:
        exercise(board)
