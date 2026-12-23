"""Read-only slot checks and dry runs on real hardware. No pin activation."""
import argparse
import time

import serial


def exercise(board):
    def check(command, expected):
        board.write(("/lua " + command + "\n").encode())
        end = time.monotonic() + 5
        while time.monotonic() < end:
            line = board.readline().decode(errors="replace").strip()
            if line.startswith("[lua] "):
                print(line)
                if expected not in line:
                    raise RuntimeError(f"{command}: expected {expected}")
                return
        raise TimeoutError(command)

    check("test 0 while true do end", "instruction limit")
    check("test 0 local t={} for i=1,33 do t[i]=0 end i2c(t,0)", "TX exceeds 32")
    check("test 0 spi({})", "empty transfer")
    check("test 0 i2c({},33)", "out of range")
    check("test 0 i2c({1,2},0)", "no hardware accessed")
    check("test 0 wait_ms(1)", "invalid delay")
    check("test 0 while true do wait_ms(100) end", "no hardware accessed")
    for slot in range(3):
        check(f"status {slot}", f"slot={slot} ")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    args = parser.parse_args()
    board = serial.Serial(None, 115200, timeout=.25)
    board.dtr = board.rts = False
    board.port = args.port
    with board:
        exercise(board)
