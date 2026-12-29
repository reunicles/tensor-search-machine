#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Tests of trace_reader.py on small logs. Needs what trace_reader.py needs."""
import contextlib
import io
import pathlib
import random
import tempfile

import trace_reader as t

HEAD = "# tensor-search trace 1\n"
WORK = pathlib.Path(tempfile.mkdtemp())


def log(name, lines):
    path = WORK / name
    path.write_text(HEAD + "\n".join(lines) + "\n")
    return str(path)


def output(call, *arguments):
    with contextlib.redirect_stdout(io.StringIO()) as out:
        result = call(*arguments)
    return result, out.getvalue()


def search(page=0x7000, start_at=0, wait=1, step=100, item=0x10000, error=0):
    """A command that copies from the host, then a unit that loads one tile."""
    command = bytearray(64)
    command[0], command[2] = 1, 2                                        # COPY, SOURCE_IS_PCIE
    command[8:16], command[16:24], command[24:32] = (n.to_bytes(8, "little") for n in (0x1000, page + 0x40, 4096))
    lines = ["host w card 0x38 4 0x1"]
    lines += ["core0 r chip 0x40003000 8 0x0"] * wait + ["core0 r chip 0x40003008 8 0x1"]
    lines += [f"dma command 0 {command.hex()}", "dma done 0"]
    lines += [f"core0 w chip 0x40002000 8 {page + 0x40:#x}", "core0 w chip 0x40002008 8 0x1000001000",
              "core0 w chip 0x40002010 8 0x1000", "core0 w chip 0x40002018 8 0x1"]
    lines += [f"core0 w chip 0x1000001c 4 {ord(c):#x}" for c in "hi\n"]
    lines += [f"core2 w chip 0x40011000 8 {0x1000000000 + item:#x}", "core2 w chip 0x40011008 8 0x80200000",
              "core2 w chip 0x40011010 8 0x100", "core2 w chip 0x40011018 8 0x0", f"streamer1 done {error}"]
    lines += [f"core0 w chip 0x40003018 8 {error and 3:#x}", "chip interrupt"]
    return [f"{start_at + i * step} {line}" for i, line in enumerate(lines)]


def shuffled(lines):
    """Keeps the order of each core, and changes the order between them."""
    queues, out = {}, []
    for line in lines:
        queues.setdefault(line.split()[1], []).append(line)
    while queues:
        who = random.choice(list(queues))
        out.append(queues[who].pop(0))
        if not queues[who]:
            del queues[who]
    return out


def main():
    good = log("good", search())
    _, text = output(t.show_log, good, False)
    for line in ("starts a copy on dma: 4,096 bytes, host page 1+0x40 to card memory 0x1000",
                 "starts a copy on streamer[1]: 256 bytes, card memory 0x10000 to sram[1]+0x0",
                 "fetches command 0: COPY 4,096 bytes, host page 1+0x40 to card memory 0x1000",
                 'prints "hi"', "reads queue.claim: 1", "writes queue.finish: error 0 (none)", "0 lines report an error"):
        assert line in text, (line, text)

    # Another time, order, number of polls and place in host memory is no difference.
    for seed in range(20):
        random.seed(seed)
        other = log("other", shuffled(search(page=0x9000 + 0x1000 * seed, start_at=5000, wait=seed, step=70)))
        result, text = output(t.compare, good, other)
        assert result == 0, text

    # Nor is it one if the driver cuts the same buffer into two copies.
    whole, cut = search(), search()
    first = next(i for i, line in enumerate(cut) if "dma command" in line)
    raw = bytes.fromhex(cut[first].split()[-1])
    part = lambda at, size: (raw[:8] + (0x1000 + at).to_bytes(8, "little") + (0x7040 + at).to_bytes(8, "little")
                             + size.to_bytes(8, "little") + raw[32:]).hex()
    cut[first:first + 1] = [f"400 dma command 0 {part(0, 1024)}", "400 dma done 0", f"400 dma command 1 {part(1024, 3072)}"]
    result, text = output(t.compare, log("whole", whole), log("cut", cut))
    assert result == 0, text

    # A tile from the wrong place, an error, and a log that ends early are.
    result, text = output(t.compare, good, log("bad", search(item=0x10100)))
    assert result == 1 and "what core2 does, after 0 steps" in text and "card memory 0x10100" in text, text
    result, text = output(t.compare, good, log("bad", search(error=2)))
    assert result == 1 and "what streamer1 does" in text and "card_memory" in text, text
    result, text = output(t.compare, good, log("bad", search()[:-1]))
    assert result == 1 and "nothing more" in text, text

    # Traps and addresses without a register stand out. Two halves make one value.
    _, text = output(t.show_log, log("odd", ["1 core0 r chip 0x100 4 trap", "2 core0 w chip 0x40003ff8 8 0x1", "- host r card 0x8 4 0x0",
                                             "- host r card 0xc 4 0x10", "5 core0 r chip 0x40003000 8 0x0 again 7"]), False)
    assert "TRAP" in text and "No register is there" in text and "2 lines report" in text, text
    assert "card.memory_size: 0x1000000000" in text and "(8 times)" in text, text
    for wrong in ("1 core0 x chip 0x0 4 0x0", "1 core0 r moon 0x0 4 0x0", "1 dma command 0 00", "1 chip reset often"):
        try:
            t.read_log(log("wrong", [wrong]), t.Names())
        except t.BadLog as problem:
            assert "line 2" in str(problem)
        else:
            raise AssertionError(wrong)
    print("   the trace reader passes")


if __name__ == "__main__":
    main()
