#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Read a log of register accesses and commands, or find where two logs first differ.

Usage: python3 card/trace/trace_reader.py read LOG [--all]
       python3 card/trace/trace_reader.py compare LOG LOG
       python3 card/trace/trace_reader.py unpack RING POSITION > LOG
Needs: pip install systemrdl-compiler markdown

The simulated card writes such logs, and the RTL and the FPGA cards will. README.md has the
format. Every name comes from the files that define the registers, and the numbers at the end of
a line are sections of docs/chip-spec.pdf. --all shows every access, one to a line.
unpack turns the memory of a chip's trace recorder into a log: RING is a file with the 32 KB of
trace_buffer, and POSITION is what trace.position said.
"""
import dataclasses
import functools
import pathlib
import re
import sys
from collections import Counter

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "spec"))
import blocks as inner  # noqa: E402
from document import Document, tidy  # noqa: E402
from generate import registers  # noqa: E402

SECTIONS = {"card": "card-registers", "card_registers": "card-registers", "queue": "block-queue", "dma": "block-engine",
            "streamer": "block-engine", "pcie": "block-pcie", "memory": "block-memory", "system": "block-system",
            "events": "block-events", "trace": "block-trace", "trace_buffer": "block-trace", "timer": "block-timer"}
RESETS = {"power", "slot", "watchdog", "firmware", "debugger", "heat", "function", "units"}
# These differ from run to run although nothing is wrong: they only follow the time.
TIMING = {"events.core.pending", "system.watchdog", "timer.compare", "timer.time", "card.ring_tail"}
PAGE = 4096
WITHOUT_SLOW = "without the UART and the flash"        # a note in logs that lack them


class BadLog(Exception):
    pass


@dataclasses.dataclass
class Event:
    line: int                   # in the log
    time: int | None            # ns
    who: str
    kind: str                   # r, w, copy, command, done, reset, interrupt, text or note
    text: str
    key: tuple = ()             # what two logs must have in common
    section: str = ""
    name: str = ""              # the register, without the number of its copy
    trouble: bool = False       # an error, always shown
    hidden: bool = False        # part of a copy, or waiting for the UART
    waiting: bool = False       # setting a timer, for the next sleep
    far: tuple = ()             # a copy with the host: its direction, card address and length
    until: int | None = None    # when the last of several ended


@dataclasses.dataclass
class Register:
    name: str                   # with the number of its copy
    plain: str                  # without it
    block: str
    base: int
    node: object


@functools.cache
class Names:
    """What the spec calls every address."""

    def __init__(self):
        document = Document()
        document.html()
        self.sections = document.sections
        self.chip, self.card, self.regions = {}, {}, []
        for block, entry, node in document.blocks:
            copies = entry.get("count", 1)
            self.regions += [(entry["base"] + i * entry["bytes"], entry["bytes"], f"{block}[{i}]" if copies > 1 else block)
                             for i in range(copies)]
            for copy in range(copies if node is not None else 0):
                start = f"{block}[{copy}]" if copies > 1 else block
                self.add(self.chip, block, start, entry["base"] + copy * entry["bytes"], node)
        self.add(self.card, "card", "card", 0, document.node("ts_card"))
        self.command = {r.inst_name: r for r in registers(document.node("ts_command"))}
        self.errors = {m.value: m.name for m in document.register("ts_card", "status").get_child_by_name("error_code").get_property("encode")}
        self.engine = {m.value: m.name for m in document.register("ts_engine", "status").get_child_by_name("status").get_property("encode")}
        self.dram = next(base for base, _, block in self.regions if block == "dram")
        self.card_base = next(base for base, _, block in self.regions if block == "card_registers")
        self.ring_bytes = next(size for _, size, block in self.regions if block == "trace_buffer")
        self.entry, self.causes = document.register("ts_trace_entry", "event"), document.register("system", "reset_cause")
        self.features = document.register("ts_card", "features")

    def add(self, table, block, start, base, node):
        for path, r in inner.registers(node):
            names = [n.inst_name for n in path]
            places = [(base, "")]
            for n in path:
                many = n.is_array and n.array_dimensions[0] > 1
                places = [(at + n.raw_address_offset + (i * n.array_stride if many else 0),
                           f"{text}.{n.inst_name}" + (f"[{i}]" if many else ""))
                          for at, text in places for i in range(n.array_dimensions[0] if many else 1)]
            for at, text in places:
                for byte in range(0, r.size, 4):
                    table[at + byte] = Register(start + text, ".".join([block] + names), block, at, r)

    def section(self, block):
        return self.sections[SECTIONS.get(block, "block-open")]

    def address(self, value):
        """An address as the cores see it."""
        if value == 0:
            return "0"
        for base, size, block in self.regions:
            if base <= value < base + size:
                return f"card memory 0x{value - base:x}" if block == "dram" else f"{block}+0x{value - base:x}"
        return f"0x{value:x}"

    def value(self, register, address, size, value, writes):
        """What the value says, and whether it reports trouble."""
        if not hasattr(register.node, "fields"):                # a window of plain data
            return hex(value), "", False
        shift, parts, trouble = (address - register.base) * 8, [], False
        node = self.features if register.plain == "queue.features" else register.node
        fields = [f for f in node.fields() if f.low < shift + size * 8 and f.high >= shift
                  and not (writes and f.get_property("sw").name == "r" and node is register.node)]
        flags = [f for f in fields if f.width == 1]
        if len(flags) == len(fields) > 2 and all(value >> f.low - shift & 1 for f in flags):
            return "every bit", "", False
        for f in sorted(fields, key=lambda f: f.low):
            low = max(f.low, shift)
            part = value >> (low - shift) & (1 << min(f.high - low + 1, size * 8)) - 1
            codes = {m.value: m.name for m in f.get_property("encode") or ()}
            if register.plain == "queue.finish" and f.inst_name == "error":
                codes = self.errors
            elif register.plain == "queue.search.done":
                codes = {0: "still working", 1: "no error"} | {n + 1: name for n, name in self.errors.items() if n}
            if codes:
                shown = codes.get(part, "unknown")
                trouble |= part > 1 if register.plain == "queue.search.done" else (
                    part != 0 and shown not in ("busy", "generator") and f.inst_name in ("error", "error_code", "status"))
                parts.append(f"{f.inst_name} {part} ({shown})")
            elif f.width == 1 and len(node.fields()) > 1:
                if part:
                    parts.append(f.inst_name)
            elif f.width == 64 and f.inst_name == "address":
                parts.append(self.address(part))
            elif part or len(fields) == 1:
                number = str(part) if part < 100000 else hex(part)
                parts.append(number if len(node.fields()) == 1 else f"{f.inst_name} {number}")
        half = "" if size == node.size or max(f.high for f in node.fields()) < 32 else " (upper half)" if shift else " (lower half)"
        if half and len(node.fields()) > 1:
            half = ""                                          # its fields say it better
        return ", ".join(parts) or "0", half, trouble


class Hosts:
    """Gives each page of host memory a number in the order of first use, so that two runs with
    their buffers in other places look the same."""

    def __init__(self):
        self.pages = {}

    def __call__(self, address):
        page = self.pages.setdefault(address // PAGE, len(self.pages) + 1)
        return f"host page {page}" + (f"+0x{address % PAGE:x}" if address % PAGE else "")


def read_log(path, names):
    """Every line of the log as an Event, with the copies and the UART's text put together."""
    events, engines, hosts, text, before = [], {}, Hosts(), {}, {}
    lines = pathlib.Path(path).read_text().splitlines()
    if not lines or lines[0].split() != "# tensor-search trace 1".split():
        raise BadLog(f"{path}: the first line must be: # tensor-search trace 1")
    for number, line in enumerate(lines, 1):
        words = line.split()
        if not words or line.startswith("#"):
            if number > 1 and words:
                events.append(Event(number, None, "", "note", line.lstrip("# ")))
            continue
        try:
            time, who, kind = None if words[0] == "-" else int(words[0]), words[1], words[2]
            if kind in ("r", "w"):
                # The host reads and writes 64 bits in two halves, the lower one first.
                old, before[who] = before.get(who), words
                if (old and words[5] == "4" == old[5] and len(words) == len(old) == 7 and "trap" not in (words[6], old[6])
                        and old[2:4] == words[2:4] and int(old[4], 0) + 4 == int(words[4], 0) and int(old[4], 0) % 8 == 0
                        and two_halves(names, words[3], int(old[4], 0))):
                    whole = [*old[:5], "8", hex(int(words[6], 0) << 32 | int(old[6], 0))]
                    at = max(i for i, e in enumerate(events) if e.who == who)
                    events[at] = access(names, engines, hosts, text, events[at].line, events[at].time, who, kind, whole)[-1]
                    continue
                events += access(names, engines, hosts, text, number, time, who, kind, words)
            elif kind == "command":
                events.append(command(names, hosts, number, time, who, words[3], bytes.fromhex(words[4])))
            elif kind == "done":
                code = int(words[3], 0)
                result = names.engine.get(code, f"unknown error {code}")
                events.append(Event(number, time, who, "done", "ends a copy" + (f" with {code} ({result})" if code else ""),
                                    ("done", code), names.section("dma"), trouble=code != 0))
            elif kind == "reset" and words[3] in RESETS:
                events.append(Event(number, time, who, "reset", f"reset: {words[3]}", ("reset", words[3]), names.sections["resets"]))
            elif kind == "interrupt":
                events.append(Event(number, time, who, "interrupt", "interrupt to the host", ("interrupt",), names.sections["signal"]))
            else:
                raise ValueError(f"unknown event {kind}")
        except (ValueError, IndexError) as problem:
            raise BadLog(f"{path}, line {number}: {problem}: {line[:80]}") from None
    for who, (event, characters) in text.items():
        finish_text(event, characters, " (no end of line)")
    return events


def two_halves(names, space, address):
    register = (names.card if space == "card" else names.chip).get(address)
    return register is not None and register.base == address and register.node.size == 8


def finish_text(event, characters, more=""):
    event.text = f'prints "{"".join(characters)}"{more}'
    event.key = ("prints", "".join(characters))


def access(names, engines, hosts, text, number, time, who, kind, words):
    space, address, size, value = words[3], int(words[4], 0), int(words[5]), words[6]
    if space not in ("card", "chip"):
        raise ValueError(f"unknown space {space}")
    again = int(words[8]) if len(words) > 8 and words[7] == "again" else 0
    verb = "reads" if kind == "r" else "writes"
    register = (names.card if space == "card" else names.chip).get(address & ~3)
    name = register.name if register else names.address(address) if space == "chip" else f"BAR 0 + 0x{address:x}"
    section = names.section(register.block) if register else names.sections["map"]
    if value == "trap":
        return [Event(number, time, who, kind, f"{verb} {name}: TRAP", (kind, name, "trap"), section, trouble=True)]
    value = int(value, 0)
    if register is None and re.match(r"\w+_setup\+", name):
        return [Event(number, time, who, kind, f"{verb} {name}: 0x{value:x}, in the supplier's registers", (kind, name, value), section, name)]
    if register is None:
        return [Event(number, time, who, kind, f"{verb} {name}: 0x{value:x}. No register is there", (kind, name, value), section, name, True)]

    said, half, trouble = names.value(register, address, size, value, kind == "w")
    event = Event(number, time, who, kind, f"{verb} {name}{half}: {said}", (kind, name + half, value), section, register.plain, trouble)
    if again:
        event.text += f" ({again + 1} times)"
    if register.block in ("card", "card_registers") and register.node.inst_name == "ring_base" and kind == "w":
        event.key = (kind, name + half)                         # an address in host memory
    if register.plain == "queue.entry":
        event.text = f"{verb} {name}: {hosts(value)}"
    event.waiting = register.plain in ("timer.compare", "timer.time") or register.plain == "system.watchdog" and kind == "w"
    if register.block == "uart":
        event.hidden = register.node.inst_name == "STATUS"
        if register.node.inst_name == "WDATA" and kind == "w":
            event.hidden = True
            character = chr(value & 0xFF)
            if who not in text:
                text[who] = (Event(number, time, who, "text", "", (), section), [])
                line = [text[who][0], event]
            else:
                line = [event]
            if character == "\n":
                finish_text(*text.pop(who))
            elif character != "\r":
                text[who][1].append(character if character.isprintable() else f"\\x{value & 0xFF:02x}")
            return line
    if register.block in ("dma", "streamer") and kind == "w":
        engine = engines.setdefault(register.name.split(".")[0], {"source": 0, "target": 0, "bytes": 0})
        part = register.node.inst_name
        if part != "go":
            shift = (address - register.base) * 8
            keep = engine[part] & ~(((1 << size * 8) - 1) << shift)
            engine[part] = keep | value << shift
            event.hidden = True
            return [event]
        ends = [hosts(engine[end]) if value & bit and register.block == "dma" else names.address(engine[end])
                for end, bit in (("source", 1), ("target", 2))]
        far = ()
        if register.block == "dma" and value & 3 in (1, 2):
            near = engine["target" if value & 1 else "source"]
            far = ("in" if value & 1 else "out", near - names.dram, engine["bytes"])
            if near < names.dram:                               # commands come to SRAM, signals leave from it
                far = ("fetch", 0, 0) if value & 1 else ("signal", 0, engine["bytes"])
        return [Event(number, time, who, "copy", f"starts a copy on {register.name.split('.')[0]}: {engine['bytes']:,} bytes, "
                      f"{ends[0]} to {ends[1]}", ("copy", register.name, engine["bytes"], *ends), section, register.plain, far=far)]
    return [event]


def command(names, hosts, number, time, who, index, raw):
    if len(raw) != 64:
        raise ValueError(f"a command has 64 bytes, not {len(raw)}")
    values = {n: int.from_bytes(raw[r.address_offset:r.address_offset + r.size], "little") for n, r in names.command.items()}
    ops = {m.value: m.name for m in next(iter(names.command["op"].fields())).get_property("encode")}
    op = ops.get(values["op"], "unknown operation")
    flags = {f.inst_name: values["flags"] >> f.low & 1 for f in names.command["flags"].fields()}
    where = {}
    for end in ("source", "target"):
        far = op == "COPY" and flags[f"{end.upper()}_IS_PCIE"] or op == "SIGNAL" and end == "target"
        where[end] = hosts(values[end]) if far else f"card memory 0x{values[end]:x}"
    if op == "COPY":
        said = f"{values['bytes']:,} bytes, {where['source']} to {where['target']}"
    elif op == "SIGNAL":
        said = f"value {values['source']} to {where['target']}"
    elif op == "SEARCH":
        said = (f"{values['query_count']} queries at 0x{values['source']:x}, rows of {values['bytes']} bytes, best {values['k']}, "
                f"{values['segment_count']} segments at 0x{values['segments']:x}, results to 0x{values['target']:x}")
        said += f", filter at 0x{values['allowed']:x}" if values["allowed"] else ""
    else:
        said = raw.hex(" ")
    rest = tuple("host" if where.get(n, "").startswith("host") else v for n, v in values.items())
    far = ()
    if op == "COPY" and sum(flags.values()) == 1:
        way, near = ("in", "target") if flags["SOURCE_IS_PCIE"] else ("out", "source")
        far = (way, values[near], values["bytes"])
    return Event(number, time, who, "command", f"fetches {'a command' if index == '-' else 'command ' + str(int(index))}: {op} {said}", ("command", *rest),
                 names.sections.get(op.lower(), names.sections["commands"]), trouble=op not in ops.values(), far=far)


# ---- Reading one log ----

def fold(events):
    """Puts together what one core repeats: the same steps, whatever it reads."""
    out, i = [], 0
    shape = [(e.kind, e.name) if e.kind == "r" and not e.trouble else (e.kind, e.text, e.line if e.trouble else 0) for e in events]
    while i < len(events):
        best = (0, 0)
        for period in range(1, 9):
            count = 1
            while shape[i + count * period:i + (count + 1) * period] == shape[i:i + period]:
                count += 1
            if count > (1 if period == 1 else 2) and count * period > best[0] * best[1]:
                best = (count, period)
        count, period = best
        if not count:
            out.append(events[i])
            i += 1
            continue
        last = events[i + (count - 1) * period:i + count * period]
        steps = ", ".join(e.text for e in last)
        out.append(dataclasses.replace(events[i], text=f"{count:,} times, the last time: {steps}", until=last[-1].time))
        i += count * period
    return out


def clock(event, start):
    if event.time is None:
        return " " * 12
    return f"{(event.time - start) / 1e6:9.3f} ms"


def show_log(path, everything):
    names = Names()
    events = read_log(path, names)
    start = next((e.time for e in events if e.time is not None), 0)
    if not everything:
        shown, order = [], []
        for e in events:
            if not (e.hidden or e.waiting) and e.who not in order:
                order.append(e.who)
        for who in order:
            shown += fold([e for e in events if e.who == who and not (e.hidden or e.waiting)])
        events = sorted(shown, key=lambda e: e.line)
    print(f"{path}: {sum(1 for _ in open(path)):,} lines. Times count from the first event. The number at the end is a section of docs/chip-spec.pdf\n")
    for e in events:
        if e.kind == "text" and everything:
            continue
        mark = "!!" if e.trouble else "  "
        if e.kind == "note":
            print(f"{'':12} {mark} {'':9} -- {e.text}")
            continue
        until = f", until {(e.until - start) / 1e6:.3f} ms" if e.until is not None else ""
        print(f"{clock(e, start)} {mark} {e.who:9} {e.text}{until}  [{e.section}]")
    trouble = [e for e in events if e.trouble]
    print(f"\n{len(trouble)} lines report an error" + (f". The first is line {trouble[0].line} of the log" if trouble else ""))


# ---- Comparing two ----

def steps(log, who):
    """What must be the same in two runs. Reads and waiting depend on the time, and the driver
    cuts a buffer into as many copies as the host's memory happens to need."""
    last = max((e.line for e in log if e.kind == "command"), default=0)
    out = []
    for e in log:
        if e.who != who or e.hidden or e.kind in ("r", "note") or e.name in TIMING:
            continue
        if e.key in (("done", 0), ("w", "queue.finish", 0)) and who in ("dma", "core0"):
            continue                                            # one for each of those copies
        if e.key == ("reset", "function") and e.line > last:
            continue                                            # the server shuts down
        if e.far:
            way, address, size = e.far
            if way == "fetch":
                continue
            if way == "signal":
                out.append(dataclasses.replace(e, far=(), key=e.far))
                continue
            before = out[-1] if out else None
            if before and before.far and before.far[0] == way and before.far[1] + before.far[2] == address:
                size += before.far[2]
                address = before.far[1]
                e = dataclasses.replace(e, line=before.line, time=before.time)
                out.pop()
            e = dataclasses.replace(e, far=(way, address, size), key=(way, address, size),
                                    text=f"copies {size:,} bytes {'from' if way == 'in' else 'to'} the host, "
                                         f"card memory 0x{address:x}")
        out.append(e)
    return out


def compare(first, second):
    names = Names()
    logs = [read_log(path, names) for path in (first, second)]
    starts = [next((e.time for e in log if e.time is not None), 0) for log in logs]
    if any(e.kind == "note" and WITHOUT_SLOW in e.text for log in logs for e in log):
        logs = [[e for e in log if not (e.kind == "text" or e.name.startswith(("uart.", "spi_flash.")))] for log in logs]
    who = [w for w in dict.fromkeys(e.who for log in logs for e in log) if w]
    found, same = [], Counter()
    for one in who:
        a, b = (steps(log, one) for log in logs)
        n = next((i for i, (x, y) in enumerate(zip(a, b)) if x.key != y.key), min(len(a), len(b)))
        same[one] = n
        if n < max(len(a), len(b)):
            at = [side[n] if n < len(side) else None for side in (a, b)]
            when = min((e.time - s for e, s in zip(at, starts) if e and e.time is not None), default=0)
            found.append((when, one, n, a, b))
    if not found:
        print(f"No difference in {sum(same.values()):,} steps: " + ", ".join(f"{one} {n:,}" for one, n in same.items()))
        return 0
    found.sort(key=lambda f: f[0])
    _, one, n, a, b = found[0]
    print(f"The first difference is in what {one} does, after {n:,} steps that agree.\n")
    for before in a[max(0, n - 4):n]:
        print(f"  both    {before.text}")
    ends = []
    for label, side in (("first", a), ("second", b)):
        e = side[n] if n < len(side) else None
        ends.append(e)
        print(f"  {label:7} " + (f"{e.text}  [{e.section}]  (line {e.line}{', error' if e.trouble else ''})" if e else "nothing more"))
    reads = []
    for log, side, end in zip(logs, (a, b), ends):
        since = side[n - 1].line if n else 0
        window = [e for e in log if e.who == one and e.kind == "r" and not (e.hidden or e.waiting) and since < e.line < (end.line if end else float("inf"))]
        reads.append(fold(window))
    if any(reads):
        print("\nWhat it read since the last step that agrees:")
        for label, window in zip(("first", "second"), reads):
            for e in window[-6:]:
                print(f"  {label:7} {e.text}  (line {e.line})")
    trouble = [next((e for e in log if e.trouble), None) for log in logs]
    print()
    for path, e in zip((first, second), trouble):
        print(f"First error in {path}: " + (f"line {e.line}, {e.who} {e.text}" if e else "none"))
    others = {f[1]: f[2] for f in found[1:]}
    print("Others: " + (", ".join(f"{w} differs after {others[w]:,} steps" if w in others else f"{w} agrees in {same[w]:,}"
                                  for w in who if w != one) or "none"))
    return 1


# ---- The recorder of a real chip ----

def unpack(ring, position):
    """The entries of the recorder as the lines of a log, the oldest first."""
    names = Names()
    size = 16
    room = len(ring) // size
    if not ring or len(ring) % size or len(ring) != names.ring_bytes:
        raise BadLog(f"the ring has {names.ring_bytes} bytes, not {len(ring)}")
    fields = {f.inst_name: f for f in names.entry.fields()}
    code = {f: {m.value: m.name for m in fields[f].get_property("encode")} for f in ("who", "kind")}
    width = fields["ticks"].width
    out, words, epoch, known = [], [], 0, position <= room     # epoch: how often ticks has started over
    now = lost = 0                                              # lost: what the timer had before it was reset
    for i in range(max(0, position - room), position):
        raw = ring[i % room * size:i % room * size + size]
        value, event = int.from_bytes(raw[:8], "little"), int.from_bytes(raw[8:], "little")
        part = {n: event >> f.low & (1 << f.width) - 1 for n, f in fields.items()}
        who, kind = code["who"].get(part["who"]), code["kind"].get(part["kind"])
        if who is None or kind is None:
            raise BadLog(f"entry {i} has an unknown source or kind: {raw.hex()}")
        if kind == "clock":
            if not known:                                       # the oldest entries learn their time from it
                out = [(time + (((value >> width) - part["address"]) << width), line) for time, line in out]
                known = True
            epoch = value >> width
            if value + lost < now:                              # a reset. The log goes on from where it was
                lost = now
                out.append((now, None))
            continue
        now = lost + (epoch << width) + part["ticks"]
        address, size_text = part["address"], 8 if part["wide"] else 4
        note = names.chip.get(address & ~7)
        if kind == "write" and note and note.plain == "trace.note":
            place = (address - note.base) // 8 + int(note.name[-2])
            words = words + [value] if place == len(words) else [value] if place == 0 else []
            if len(words) == 8:
                out.append((now, "dma command - " + b"".join(w.to_bytes(8, "little") for w in words).hex()))
                words = []
            continue
        if kind in ("read", "write", "trap"):
            letter = "w" if kind == "write" or kind == "trap" and value else "r"
            space = "chip"
            if who == "host":
                space, address = "card", address - names.card_base
            out.append((now, f"{who} {letter} {space} {address:#x} {size_text} {'trap' if kind == 'trap' else hex(value)}"))
        elif kind == "done":
            out.append((now, f"{who} done {value}"))
        elif kind == "reset":
            causes = {1 << f.low: f.inst_name for f in names.causes.fields()} | {0x100: "function", 0x200: "units"}
            if value not in causes:
                raise BadLog(f"entry {i} has an unknown reset {value:#x}")
            out.append((now, f"chip reset {causes[value]}"))
        else:
            out.append((now, "chip interrupt"))
    head = ["# tensor-search trace 1", f"# source trace recorder, {WITHOUT_SLOW}"]
    if position > room:
        head.append(f"# {position - room} older entries are gone")
    restart = "# the timer started again at 0. The time between is not known"
    return head + [f"{time * 10} {line}" if line else restart for time, line in out]


def main():
    everything = "--all" in sys.argv
    words = [w for w in sys.argv[1:] if w != "--all"]
    try:
        if len(words) == 2 and words[0] == "read":
            show_log(words[1], everything)
            return 0
        if len(words) == 3 and words[0] == "compare":
            return compare(*words[1:])
        if len(words) == 3 and words[0] == "unpack":
            print("\n".join(unpack(pathlib.Path(words[1]).read_bytes(), int(words[2], 0))))
            return 0
    except BadLog as problem:
        print(problem)
        return 2
    print(__doc__)
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main())
    except BrokenPipeError:
        sys.exit(0)
