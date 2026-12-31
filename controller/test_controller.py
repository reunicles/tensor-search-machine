#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Tests of the board controller's program on a simulated board, through its console. Run
controller/setup.sh first, and sim/build.sh for the chip's programs. A word picks the tests with
that word in the name."""
import os, shutil, struct, subprocess, sys, tempfile, time, traceback

here = os.path.dirname(os.path.abspath(__file__)) + "/"
sys.path[:0] = [here, here + "../sim"]
import control
from control import Failed, program
import test_boot                                        # the simulated card, to start what was written

work = here + "../work/controller/"
SUPPLIES = {"core": (800, 60000), "link": (900, 10000), "ddr": (1100, 8000), "io": (1800, 2000)}
PLACES = control.PLACES
good = test_boot.good

class Board:
    def __init__(self, chip=b"\xff" * len(good)):
        self.folder = tempfile.mkdtemp() + "/"
        with open(self.folder + "chip.bin", "wb") as f: f.write(chip)
        self.process = subprocess.Popen([work + "sim/zephyr/zephyr.exe", f"--flash@0={self.folder}own.bin",
                                         f"--flash@10000000={self.folder}chip.bin"], stdout=subprocess.PIPE, text=True)
        self.console = control.Controller(self.process.stdout.readline().split()[-1])
        self.ask, self.write = self.console.ask, self.console.write
    def __enter__(self):
        self.until("chip runs")
        return self
    def __exit__(self, kind, *_):
        try:
            if not kind: assert "wrong 0" in self.ask("sim referee"), self.ask("sim referee")
        finally:
            self.process.kill(); self.process.wait()
            self.console.close(); shutil.rmtree(self.folder)
    def status(self): return "\n".join(self.ask("status"))
    def until(self, text, seconds=20):
        end = time.time() + seconds
        while text not in self.status():
            assert time.time() < end, f"waited for {text}, got:\n{self.status()}"
            time.sleep(0.05)
    def log(self):
        return [(int(l.split(" ms  ")[0]), l.split(" ms  ")[1]) for l in self.ask("log")]
    def flash(self): return open(self.folder + "chip.bin", "rb").read()

def fails(text, call, *arguments):
    try: call(*arguments)
    except Failed as e: assert text in e.args[0], e
    else: raise AssertionError("no error, expected: " + text)

UP = ["core on", "link on", "ddr on", "io on", "chip runs"]
DOWN = ["chip in reset", "io off", "ddr off", "link off", "core off"]

def test_random_boards():
    """power.c alone, see test_power.c."""
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined", here + "test_power.c",
                    here + "src/power.c", "-o", work + "test_power"], check=True)
    print("       ", subprocess.run([work + "test_power"], check=True, capture_output=True, text=True).stdout.strip())

def test_starts_in_order():
    with Board() as board:
        log = [(ms, text) for ms, text in board.log() if text in UP]
        assert [text for _, text in log] == UP, log
        assert log[-1][0] <= 50, log
        board.ask("off")
        assert [text for _, text in board.log()][-5:] == DOWN, board.log()
        assert "waits for the command `on`" in board.status()
        board.ask("on"); board.until("chip runs")

def test_each_supply_too_high_low_or_loaded():
    with Board() as board:
        for name, (mv, ma) in SUPPLIES.items():
            for fault, reason in ((f"voltage {name} {mv * 107 // 100}", "voltage too high"), (f"voltage {name} {mv * 93 // 100}", "voltage too low"),
                                  (f"current {name} {ma + 100}", "too much current")):
                board.ask("sim " + fault)
                board.until("supplies off")
                assert f"{reason}, {name}. Read then" in board.status(), board.status()
                time.sleep(0.1)
                assert "supplies off" in board.status()          # does not try again by itself
                fails(reason, board.ask, "on")
                board.ask(f"sim {fault.split()[0]} {name} normal")
                board.ask("on"); board.until("chip runs")

def test_supply_that_never_comes():
    for name in SUPPLIES:
        with Board() as board:
            board.ask("off"); board.ask(f"sim voltage {name} 0")
            fails("voltage too low", board.ask, "on")
            later = list(SUPPLIES)[list(SUPPLIES).index(name) + 1:]
            since = [text for _, text in board.log()]
            since = since[len(since) - since[::-1].index("core on"):]
            assert not any(f"{s} on" in since for s in later), board.log()

def test_one_wrong_reading_does_no_harm():
    with Board() as board:
        board.ask("sim glitch 2"); time.sleep(0.1)
        assert "chip runs" in board.status() and "last stop" not in board.status()
        board.ask("sim glitch 3"); board.until("supplies off")

def test_heat():
    with Board() as board:
        for sensor in "board", "memory":
            board.ask(f"sim temperature {sensor} 74"); time.sleep(0.4)
            assert "warning pin 0" in board.ask("sim referee")
            board.ask(f"sim temperature {sensor} 76"); board.until("temperature warning")
            assert "warning pin 1" in board.ask("sim referee")
            board.ask(f"sim temperature {sensor} 72"); time.sleep(0.4)
            assert "warning pin 1" in board.ask("sim referee")
            board.ask(f"sim temperature {sensor} 69"); time.sleep(0.4)
            assert "warning pin 0" in board.ask("sim referee")
            board.ask(f"sim temperature {sensor} 91"); board.until("supplies off")
            assert f"too hot, {sensor}" in board.status()
            fails("not yet", board.ask, "on")
            assert "waits for a temperature" in board.status()
            board.ask(f"sim temperature {sensor} 40"); board.until("chip runs")

def test_silent_sensor():
    with Board() as board:
        board.ask("sim temperature memory silent")
        board.until("temperature warning"); assert "chip runs" in board.status()
        board.until("supplies off")
        assert "sensor does not answer, memory" in board.status()
        log = dict((text, ms) for ms, text in board.log())
        assert 3900 < log["stop: sensor does not answer memory"] - log["temperature warning on"] < 4100, log

def test_input():
    with Board() as board:
        time.sleep(1)
        board.ask("sim input 9500"); board.until("supplies off")
        assert "waits for 12 V" in board.status()
        board.ask("sim input 12000"); board.until("chip runs")          # by itself, as when a server starts
        board.ask("sim input 9500"); board.until("supplies off")        # so soon again: the card's own fault
        board.ask("sim input 12000"); time.sleep(0.2)
        assert "waits for the command `on`" in board.status()
        board.ask("on"); board.until("chip runs")

def test_readings_for_server_and_chip():
    with Board() as board:
        board.ask("sim temperature board 41"); board.ask("sim temperature memory silent"); time.sleep(1.5)
        for bus in 0, 1:
            data = bytes.fromhex(board.ask(f"sim health {bus}")[0])
            version, state, reason, which, runs, warning, stops, seconds, t0, t1, volts, low, high, _ = struct.unpack_from("<6BHIhhHHHH", data)
            assert (version, state, reason, which, runs, warning, stops) == (1, 2, 0, 255, 1, 1, 0), data.hex()
            assert seconds < 60 and t0 == 410 and t1 == -32768 and abs(volts - 12000) < 20, data.hex()
            supplies = struct.unpack_from("<8H", data, 24)
            for i, (mv, ma) in enumerate(SUPPLIES.values()):
                assert abs(supplies[2 * i] - mv) < 5 and abs(supplies[2 * i + 1] - ma / 4) < 50, supplies
            watts = sum(supplies[i] * supplies[i + 1] for i in range(0, 8, 2)) / 1e6
            assert abs((low + (high << 16)) / 1e3 - watts) < 0.01, (low, high, watts)

def test_written_programs_start():
    """An empty flash is filled, and then the simulated card starts from it."""
    with Board() as board:
        fails("held", board.write, "main", program("main", good))
        board.ask("hold"); assert "chip in reset" in board.status()
        for target in PLACES:
            fails("no good header", board.ask, "check " + target)
            board.write(target, program(target, good))
            assert "is good" in board.ask("check " + target)[0]
        board.ask("release"); assert "chip runs" in board.status()
        flash = board.flash()
    assert flash == good
    assert test_boot.boots(flash) == "main" and test_boot.boots(flash, typed=b"m") == "monitor"

def test_the_last_good_copy_is_safe():
    main = program("main", good)
    with Board(test_boot.damaged(PLACES["backup"] + 100, PLACES["backup"] + 10000)) as board:
        board.ask("hold")
        fails("last good copy", board.write, "main", main)
        board.ask(f"write backup {len(main)}")
        for at in range(0, 6144, 96): board.ask(f"data {at} {main[at:at + 96].hex()}")
        fails("bytes are missing", board.ask, "done 0")                  # stopped half-way
        fails("is damaged", board.ask, "check backup")
        fails("last good copy", board.write, "main", main)
        assert test_boot.boots(board.flash()) == "main"
        board.write("backup", main); board.write("main", main)

def test_wrong_files_change_nothing():
    main = program("main", good)
    with Board(good) as board:
        board.ask("hold")
        fails("not a program", board.write, "main", bytes(5000))
        fails("not a program", board.write, "main", main + bytes(5000))
        fails("not a program for this", board.write, "controller", main)
        fails("wrong size", board.write, "main", bytes(0x80001))
        fails("too large", board.write, "main", large())
        fails("the target is", board.ask, "write everything 100")
        fails("nothing is being written", board.ask, "data 0 00")
        assert board.flash() == good

def large():
    import zlib
    body = bytes(40000)
    header = b"TSFW" + struct.pack("<IIII40x", 1, len(body), len(body), zlib.crc32(body))
    return header + struct.pack("<I", zlib.crc32(header)) + body

def test_lines_that_get_lost():
    main = program("main", good)
    with Board(good) as board:
        board.ask("hold"); board.ask(f"write main {len(main)}")
        for at in range(0, len(main), 96):
            line = f"data {at} {main[at:at + 96].hex()}"
            board.ask(line)
            if at % 960 == 0: board.ask(line)                           # its answer was lost
        fails("not the next bytes", board.ask, "data 0 00")
        import zlib
        board.ask(f"done {zlib.crc32(main):x}")
        damaged = bytearray(main); damaged[5000] ^= 1                   # a bit that changed on the way
        board.ask(f"write main {len(main)}")
        for at in range(0, len(main), 96): board.ask(f"data {at} {damaged[at:at + 96].hex()}")
        fails("does not hold what was sent", board.ask, f"done {zlib.crc32(main):x}")

def test_power_fails_while_writing():
    main = program("backup", good)
    with Board(good) as board:
        board.ask("hold"); board.ask(f"write backup {len(main)}")
        for at in range(0, 4800, 96): board.ask(f"data {at} {main[at:at + 96].hex()}")
        board.ask("off")
        try:
            for at in range(4800, len(main), 96): board.ask(f"data {at} {main[at:at + 96].hex()}")
        except Failed as e: assert "on and held" in e.args[0], e
        else: raise AssertionError("written without power")
        assert test_boot.boots(board.flash()) == "main"
        board.ask("on"); board.write("backup", main)

def test_controller_update():
    """Up to the restart. MCUboot, which then swaps the two programs, does not run in the simulator."""
    new = open(work + "stm32/controller/zephyr/zephyr.signed.bin", "rb").read()
    with Board() as board:
        board.write("controller", new)
        assert "chip runs" in board.status()                            # the card worked on
        own = open(board.folder + "own.bin", "rb").read()
        slot = own[0x75000:0x75000 + 0x69000]
        assert slot[:len(new)] == new
        assert slot[-16:].hex() == "77c295f360d2ef7f3552500f2cb67980"      # MCUboot's mark: try this one
        fails("first turn the supplies off", board.ask, "restart")

if __name__ == "__main__":
    failed = 0
    for name, test in list(globals().items()):
        if name.startswith("test_") and callable(test) and all(w in name for w in sys.argv[1:]):
            begin = time.time()
            try: test(); print(f"ok      {name}  {time.time() - begin:.0f} s", flush=True)
            except Exception: failed += 1; print("FAILED ", name); traceback.print_exc()
    sys.exit(bool(failed))
