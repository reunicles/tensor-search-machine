#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Tests of the boot ROM and the lab monitor on the simulated card, through its UART. They need
no virtual machine, except the one named "crash in the server". Run sim/build.sh first. A word picks the tests with that word in the name.

The lab's test runner can use Card in the same way, with a real serial port."""
import os, pty, random, select, shutil, struct, subprocess, sys, tempfile, time, traceback

work = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "work", "sim", "")
MAIN, BACKUP, MONITOR, SCRATCH = 0, 0x80000, 0x100000, 0x1ff000
JTAG, BACKUP_MODE = 1, 2                                       # start-up pins
CRASH = 0x1c0000
SRAM, DRAM, WATCHDOG, RESET_CHIP = 0x80000000, 0x1000000000, 0x1000400c, 0x10004008
good = open(work + "flash.bin", "rb").read()
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "")

class Card:
    def __init__(self, flash=good, pins=0, typed=b"", options=()):
        self.folder = tempfile.mkdtemp()
        self.flash = self.folder + "/flash.bin"
        with open(self.flash, "wb") as f: f.write(flash)
        self.uart, other = pty.openpty()
        if typed: os.write(self.uart, typed)
        self.log = ""
        self.process = subprocess.Popen([work + "card", "--rom", work + "rom.elf", "--flash", self.flash,
            "--uart", os.ttyname(other), "--pins", str(pins), "--memory", "64", *options],
            stderr=open(self.folder + "/errors", "w"))
        self.other = other
    def __enter__(self): return self
    def __exit__(self, *_):
        self.process.kill(); self.process.wait()
        os.close(self.uart); os.close(self.other); shutil.rmtree(self.folder)
    def errors(self): return open(self.folder + "/errors").read()
    def until(self, *ends, seconds=60):
        """What the card writes up to the first of these texts."""
        begin, text = time.time(), ""
        while not any(e in text for e in ends):
            assert time.time() - begin < seconds and self.process.poll() is None, f"waited for {ends}, got:\n{text}"
            if select.select([self.uart], [], [], 0.1)[0]: text += os.read(self.uart, 1).decode()
        self.log += text
        return text
    def ask(self, command):
        os.write(self.uart, command.encode() + b"\r")
        return self.until("\n> ")

def monitor(flash=good, options=()):
    card = Card(flash, typed=b"m", options=options)
    card.until("lab monitor", "waiting"); card.until("> ")
    return card

def damaged(*places):
    flash = bytearray(good)
    for at in places: flash[at] ^= 1 << random.randrange(8)
    return bytes(flash)

def boots(flash=good, pins=0, typed=b""):
    """Which program starts: 'main', 'backup', 'monitor' or 'none'."""
    with Card(flash, pins, typed) as card:
        text = card.until("ready:", "waiting for a debugger", "lab monitor")
        if "waiting" in text: return "none"
        if "lab monitor" in text: return "monitor"
        return "backup" if "from the backup copy" in text else "main"

def test_normal_start():
    assert boots() == "main"

def test_pins_choose():
    assert boots(pins=JTAG) == "none"
    assert boots(pins=BACKUP_MODE) == "backup"
    assert boots(pins=3) == "main"

def test_m_starts_the_monitor():
    assert boots(typed=b"m") == "monitor"
    assert boots(damaged(MONITOR + 100), typed=b"m") == "none"
    assert boots(typed=b"x") == "main"

def test_one_damaged_bit_is_found():
    size = 64 + struct.unpack_from("<I", good, 8)[0]
    places = list(range(0, 64, 4)) + [64, size - 1] + [random.randrange(64, size) for _ in range(14)]
    for at in places: assert boots(damaged(at)) == "backup", at

def test_both_copies_damaged():
    assert boots(damaged(MAIN + 1000, BACKUP + 2000)) == "none"
    assert boots(damaged(BACKUP + 2000)) == "main"
    assert boots(damaged(BACKUP + 2000), pins=BACKUP_MODE) == "none"

def test_empty_flash():
    assert boots(b"\xff" * len(good)) == "none"
    assert boots(bytes(len(good))) == "none"

def test_header_that_lies():
    """Sizes that would overwrite the ROM's stack, with a correct checksum."""
    import zlib
    for size, memory in ((0x40001, 0x40001), (0xffffffff, 0xffffffff), (100, 99), (0, 100), (100, 0x40001)):
        header = b"TSFW" + struct.pack("<IIII40x", 1, size, memory, 0)
        header += struct.pack("<I", zlib.crc32(header))
        assert boots(header + good[64:]) == "backup", (size, memory)

def test_pcie_starts_in_time():
    """20 ms after a reset. This adds up what is known: 10 ns for an instruction at 100 MHz, 320 ns
    for a byte from the flash at 25 MHz, and 87 us for a character if the UART neither queues it
    nor sends it while the flash is read. A real core needs more than one cycle for some instructions, so there has to be room left."""
    for flash in (good, damaged(MAIN + 10)):
        with Card(flash) as card:
            card.until("ready:")
            line, = [l for l in card.errors().split("\n") if "link enabled" in l]
            instructions, flash_bytes, characters = [int(w) for w in line.split() if w.isdigit()]
            full = 32768 / flash_bytes                 # as if the firmware had its largest size
            ms = full * (instructions * 10e-6 + flash_bytes * 320e-6) 
            ms += max(0, characters - 32 - flash_bytes * 320e-6 / 87e-3) * 87e-3
            print(f"        {instructions} instructions, {flash_bytes} bytes, {characters} characters: "
                  f"{ms:.1f} ms with a firmware of 32 KB")
            assert ms < 17

def test_watchdog_starts_the_backup():
    with monitor() as card:
        assert "from the backup copy, after the watchdog" in (os.write(card.uart, b"write %d 100\r" % WATCHDOG),
                                                              card.until("ready:"))[1]
        card.errors().index("watchdog resets")
    with monitor() as card:                            # any other reset starts the main copy again
        os.write(card.uart, b"write %d %d\r" % (RESET_CHIP, 0x5453))
        text = card.until("ready:")
        assert "copy 1 good" in text and "backup" not in text, text

def test_main_firmware_feeds_the_watchdog():
    with Card() as card:
        card.until("ready:")
        time.sleep(5)
        assert "watchdog" not in card.errors(), card.errors()

def test_registers_have_one_size():
    with monitor() as card:
        assert "10004000: 10" in card.ask("read 0x10004000")
        assert "FAIL" in card.ask("read 0x10004004 200")    # past the last one

def test_trace():
    """The log has a boot, a wrong address and a reset, in the format of trace.h."""
    import re
    path = tempfile.mktemp()
    with Card(typed=b"m", options=("--trace", path)) as card:
        card.until("lab monitor"); card.until("> ")
        card.ask("read 0x10004100"); card.ask("write 0x40003ff8 5"); card.ask("search")
        os.write(card.uart, b"write %d %d\r" % (RESET_CHIP, 0x5453)); card.until("ready:")
        time.sleep(0.3)
    lines = open(path).read().split("\n"); os.remove(path)
    line = re.compile(r"\d+ (core[012] (r|w) chip 0x[0-9a-f]+ \d (0x[0-9a-f]+|trap)( again \d+)?|chip reset \w+|(dma|streamer[01]) done 0)")
    assert lines[:2] == ["# tensor-search trace 1", "# source simulated card"] and lines[-1] == ""
    for l in lines[2:-1]: assert line.fullmatch(l), l
    events = [l.split(" ", 1)[1] for l in lines[2:-1]]
    times = [int(l.split()[0]) for l in lines[2:-1]]
    assert times == sorted(times) and events[0] == "chip reset power" and "chip reset firmware" in events
    assert "core0 r chip 0x10004100 4 trap" in events
    assert "core0 w chip 0x40003ff8 8 trap" in events, [e for e in events if "trap" in e]
    assert "core1 w chip 0x40003088 8 0x1" in events and "core2 w chip 0x40003098 8 0x1" in events
    assert "streamer0 done 0" in events and "streamer1 done 0" in events
    sent = "".join(chr(int(e.split()[5], 16)) for e in events if e.startswith("core0 w chip 0x1000001c"))
    assert "ROM 1" in sent and "pass search" in sent and "ready:" in sent

def recorded(text):
    """The log that firmware/recorder.py makes, without the times."""
    with tempfile.NamedTemporaryFile("w", suffix=".txt") as f:
        f.write(text); f.flush()
        out = subprocess.run([sys.executable, root + "firmware/recorder.py", f.name], capture_output=True, text=True)
    assert out.returncode == 0, out.stderr
    return [l.split(" ", 1)[1] for l in out.stdout.split("\n") if l and l[0] != "#"]

def test_recorder_agrees_with_the_log():
    """The chip's own trace has what the simulated card logged, except the UART, the flash and repeated reads."""
    path = tempfile.mktemp()
    with Card(typed=b"m", options=("--trace", path)) as card:
        card.until("lab monitor"); card.until("> ")
        card.ask("read 0x10004100"); card.ask("write 0x40003ff8 5"); card.ask("search")
        ring = recorded(card.ask("trace"))
    log, last = [], {}
    for line in open(path):
        if line[0] == "#" or line[-1] != "\n": continue       # the last one may be cut off
        event = line.split(" again ")[0].split(" ", 1)[1].strip()
        who, kind, *rest = event.split()
        if kind in "rw" and (rest[1].startswith(("0x100000", "0x100030"))): continue
        if kind in "rw":
            again = kind == "r" and last.get(who) == event
            last[who] = event
            if again: continue
        log.append(event)
    os.remove(path)
    assert len(ring) > 100 and ring == log[:len(ring)], next((i, a, b) for i, (a, b) in enumerate(zip(ring, log)) if a != b)

def test_recorder_off_and_on():
    """Turning it on is recorded, turning it off is not, and its own memory never is."""
    with monitor() as card:
        card.ask("write 0x40006000 0"); card.ask("read 0x40004000"); card.ask("write 0x40006000 3")
        card.ask("read 0x40008000 4"); card.ask("read 0x40005000")
        events = recorded(card.ask("trace"))
    on = events.index("core0 w chip 0x40006000 8 0x3")
    assert not any("0x40006000 8 0x0" in e or "0x40008" in e for e in events), events[-9:]
    assert any("r chip 0x40005000" in e for e in events[on:]) and "0x40004000" not in events[on - 1], events[on - 2:]

def test_crash_is_saved_once():
    with monitor() as card:
        assert "no crash" in card.ask("crash")
        os.write(card.uart, b"write %d 100\r" % WATCHDOG)
        text = card.until("ready:")
        assert "trace of the crash: saved" in text, text
        flash = open(card.flash, "rb").read()
        assert flash[:CRASH] == good[:CRASH] and flash[CRASH + 0x9000:] == good[CRASH + 0x9000:]
    with monitor(flash) as card:                       # as if the power had been off
        first = recorded(card.ask("crash"))
        assert first[0] == "chip reset power" and first[-1] == "chip reset watchdog"
        assert first[-2] == f"core0 r chip {WATCHDOG:#x} 4 0x64", first[-5:]
        os.write(card.uart, b"write %d 100\r" % WATCHDOG)
        assert "still holds an older one" in card.until("ready:")
        flash = open(card.flash, "rb").read()
    with monitor(flash) as card:
        assert recorded(card.ask("crash")) == first
        assert "erased" in card.ask("forget") and "no crash" in card.ask("crash")

def test_crash_in_the_server():
    """The firmware hangs in a search. Afterwards the flash tells how far it came."""
    folder = tempfile.mkdtemp()
    subprocess.run(["sh", root + "sim/run.sh", "python3", "sim/test_card.py", "firmware that hangs"], check=True,
                   env={**os.environ, "FLASH": folder + "/flash", "LOG": folder + "/log"}, capture_output=True, timeout=300)
    crashes = []                                       # Linux may give either card the number 0
    for n in "01":
        with monitor(open(folder + "/flash" + n, "rb").read()) as card: crashes.append(card.ask("crash"))
    shutil.rmtree(folder)
    crash, = [text for text in crashes if "no crash" not in text]
    events = recorded(crash)
    assert events[-1] == "chip reset watchdog"
    command = max(i for i, e in enumerate(events) if e.startswith("dma command"))
    after = events[command + 1:]
    assert events[command].split()[3].startswith("02"), events[command]               # a search
    assert any(e.startswith("core1 w chip 0x40010") for e in after), after             # unit 0 loads its SRAM
    assert not any(e.startswith("core0 w chip 0x40003020 ") for e in after), after     # and nobody finishes

def test_monitor_finds_a_good_card_good():
    with monitor() as card:
        text = card.ask("all")
        assert "FAIL" not in text and text.count("pass ") == 8, text

def test_monitor_finds_broken_memory():
    for address, test in ((DRAM + 0x123456, "ddr"), (SRAM + 0x1234567 % 0x400000, "sram")):
        with monitor(options=("--stuck", f"{address}:5")) as card:
            text = card.ask(test)
            where, bits = address & ~7, 1 << (8 * (address & 7) + 5)
            assert f"FAIL {test}" in text and f"address {where:x}, wrong bits {bits:x}\r" in text.replace("\n", "\r"), text
            text = card.ask("search")
            assert "pass search" in text, text

def test_monitor_finds_damaged_flash():
    with monitor(damaged(BACKUP + 3000)) as card:
        text = card.ask("flash")
        assert "backup copy: damaged" in text and "main copy: good" in text and "FAIL flash" in text, text

def test_flash_test_changes_only_its_sector():
    with monitor() as card:
        assert "pass flash" in card.ask("flash")
        after = open(card.flash, "rb").read()
        assert after[:SCRATCH] == good[:SCRATCH] and after[SCRATCH:] != good[SCRATCH:]

def test_monitor_goes_on_after_a_wrong_address():
    with monitor() as card:
        for command in ("read 0x100", "write 0x9000000000 1", "read 0x40003001", "write 0x10000 1"):
            assert "FAIL" in card.ask(command), command
        assert "80200000: 1234" in card.ask("write 0x80200000 0x1234")
        assert "80200000: 1234" in card.ask("read 0x80200000")
        assert "1000000010: 7" in card.ask("write 0x1000000010 7")
        assert "is not a number" in card.ask("read 12z")
        assert "too many" in card.ask("read 1 2 3 4")
        assert "help" not in card.ask("") and "pins" in card.ask("help")
        assert "pass search" in card.ask("search")

def main():
    words = sys.argv[1:]
    tests = [(n[5:].replace("_", " "), f) for n, f in list(globals().items()) if n.startswith("test_")]
    failed = 0
    for name, f in tests:
        if words and not any(w in name for w in words): continue
        begin = time.time()
        try: f(); print(f"ok      {name} ({time.time() - begin:.1f} s)", flush=True)
        except Exception: failed += 1; print(f"FAILED  {name}", flush=True); traceback.print_exc()
    print(f"{failed} failed" if failed else "all passed")
    sys.exit(failed != 0)

if __name__ == "__main__": main()
