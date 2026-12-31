#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Tests of the driver and the host library on two simulated cards. sim/run.sh runs this in
the virtual machine. Searches are compared with api/reference.c. Many tests break the card
on purpose, with the registers in sim/faults.h.

  test_card.py [WORD...]    only tests with one of these words in their name"""
import ctypes as C, fcntl, mmap, os, signal, struct, subprocess, sys, threading, time
import numpy as np

here = os.path.dirname(os.path.abspath(__file__))
OK, INVALID, OUT_OF_MEMORY, NOT_SUPPORTED, DEVICE = range(5)
HOST, CARD, DMABUF = range(3)

class Buffer(C.Structure):
    _fields_ = [("space", C.c_int), ("fd", C.c_int), ("address", C.c_uint64), ("bytes", C.c_uint64)]
    def part(self, offset, size): return Buffer(self.space, self.fd, self.address + offset, size)
class Params(C.Structure):
    _fields_ = [("kind", C.c_int), ("format", C.c_int), ("metric", C.c_int), ("width", C.c_uint32)]
class Info(C.Structure):
    _fields_ = [("interface_version", C.c_uint32), ("search_units", C.c_uint32),
                ("multipliers", C.c_uint32), ("max_k", C.c_uint32), ("memory_bytes", C.c_uint64),
                ("tile_buffer_bytes", C.c_uint32), ("can_use_dmabuf", C.c_uint32),
                ("max_width", C.c_uint32)]
class Queries(C.Structure):
    _fields_ = [("rows", Buffer), ("row_counts", C.c_void_p), ("count", C.c_uint32)]

def host(a): return Buffer(HOST, -1, a.ctypes.data, a.nbytes)
def ptr(a): return None if a is None else C.c_void_p(a.ctypes.data)
def ok(status): assert status == OK, f"status {status}"

class Device:
    """One open card, or the reference library."""
    def __init__(self, number=0, path=None):
        self.ts = C.CDLL(path or os.environ["TS_LIBRARY"])
        self.dev = C.c_void_p()
        ok(self.ts.tsDeviceOpen(number, C.byref(self.dev)))
        self.stream = self.new_stream()
    def new_stream(self):
        s = C.c_void_p(); ok(self.ts.tsStreamCreate(self.dev, C.byref(s))); return s
    def info(self):
        i = Info(); ok(self.ts.tsDeviceGetInfo(self.dev, C.byref(i))); return i
    def alloc(self, size):
        b = Buffer(); ok(self.ts.tsMemAlloc(self.dev, C.c_uint64(size), C.byref(b))); return b
    def free(self, b): ok(self.ts.tsMemFree(self.dev, b))
    def export(self, b):
        fd = C.c_int(-1); ok(self.ts.tsMemExport(self.dev, b, C.byref(fd))); return Buffer(DMABUF, fd.value, 0, b.bytes)
    def copy(self, to, source, stream=None):
        size = min(to.bytes, source.bytes)
        return self.ts.tsMemCopyAsync(stream or self.stream, to, source, C.c_uint64(size))
    def wait(self, stream=None): return self.ts.tsStreamWait(stream or self.stream)
    def upload(self, a):
        b = self.alloc(a.nbytes); ok(self.copy(b, host(a))); ok(self.wait()); return b
    def download(self, b):
        a = np.zeros(b.bytes, np.uint8); ok(self.copy(host(a), b)); ok(self.wait()); return a
    def index(self, width):
        x, p = C.c_void_p(), Params(0, 0, 0, width)
        ok(self.ts.tsIndexCreate(self.dev, C.byref(p), C.byref(x))); return x
    def add(self, x, rows, counts, ids=None, stream=None):
        return self.ts.tsIndexAddAsync(stream or self.stream, x, rows, ptr(counts), ptr(ids), len(counts))
    def search(self, x, rows, counts, k, ids, scores, allowed=None, stream=None):
        q = Queries(rows, counts.ctypes.data, len(counts))
        return self.ts.tsSearchAsync(stream or self.stream, x, C.byref(q), k, ptr(allowed), ids, scores)
    def close(self):
        self.ts.tsStreamDestroy(self.stream); ok(self.ts.tsDeviceClose(self.dev))

class Card:
    """The PCIe side of card N: its fault registers, and taking it away from the driver."""
    KIND, LOST_BASE, LOST_BYTES, DELAY_US = 0xfc0, 0xfc8, 0xfd0, 0xfd8
    MEMORY, HANG, STUCK, DEAD, LOST_ONES, SEARCH_MEMORY, SEARCH_HANG, FIRMWARE_HANG = 1, 2, 3, 4, 5, 6, 7, 8
    driver = "/sys/bus/pci/drivers/tensor_search/"
    def __init__(self, number):
        self.path = os.path.realpath(f"/sys/class/misc/tensor_search{number}/device")
        self.name = os.path.basename(self.path)
        with open(self.path + "/resource0", "r+b") as f: self.map = mmap.mmap(f.fileno(), 4096)
        self.window = int(open(self.path + "/resource").read().split("\n")[2].split()[0], 16)
    def set(self, register, value):
        words = memoryview(self.map).cast("I")
        words[register // 4] = value & 0xffffffff
        if register in (self.LOST_BASE, self.LOST_BYTES): words[register // 4 + 1] = value >> 32
    def lose(self, base, size): self.set(self.LOST_BYTES, size); self.set(self.LOST_BASE, base)
    def repair(self):
        self.set(self.KIND, 0); self.lose(0, 0); self.set(self.DELAY_US, 0)
    def write(self, path, text):
        with open(path, "w") as f: f.write(text)
    def unbind(self): self.write(self.driver + "unbind", self.name)
    def bind(self): self.write(self.driver + "bind", self.name)
    def restart(self):
        """What an administrator does with a broken card: unload, reset, load."""
        self.unbind(); self.write(self.path + "/reset", "1"); self.bind()

def gpu_memory(size):
    """Stands in for GPU memory: a dma-buf, and an array that shows what is in it."""
    size = (size + 4095) // 4096 * 4096
    fd = os.memfd_create("gpu", os.MFD_ALLOW_SEALING)
    os.ftruncate(fd, size)
    fcntl.fcntl(fd, 1033, 2)                                   # F_ADD_SEALS, F_SEAL_SHRINK
    with open("/dev/udmabuf", "r+b", buffering=0) as u:
        dmabuf = fcntl.ioctl(u, 0x40187542, bytearray(struct.pack("IIQQ", fd, 0, 0, size)))   # UDMABUF_CREATE
    return Buffer(DMABUF, dmabuf, 0, size), np.frombuffer(mmap.mmap(fd, size), np.uint8)

rng = np.random.default_rng(7)
def noise(size): return rng.integers(0, 256, size, np.uint8)
def rows_of(n, width): return (rng.integers(-1024, 1025, (n, width)) / 1024).astype(np.float16)

class Work:
    """A small index on a card, with the right answers from the reference."""
    def __init__(self, d, items=300, width=96, k=9):
        self.d, self.k = d, k
        self.ref = Device(path=os.environ["TS_REFERENCE"])
        self.counts = rng.integers(0, 5, items).astype(np.uint32)
        self.rows = rows_of(self.counts.sum(), width)
        self.qcounts = np.array([1, 3, 2], np.uint32)
        self.queries = rows_of(6, width)
        self.x, rx = d.index(width), self.ref.index(width)
        ok(d.add(self.x, host(self.rows), self.counts)); ok(d.wait())
        ok(self.ref.add(rx, host(self.rows), self.counts))
        self.ids, self.scores = np.zeros((3, k), np.int64), np.zeros((3, k), np.float32)
        ok(self.ref.search(rx, host(self.queries), self.qcounts, k, host(self.ids), host(self.scores)))
    def start(self, ids, scores, stream=None):
        return self.d.search(self.x, host(self.queries), self.qcounts, self.k, ids, scores, stream=stream)
    def check(self, stream=None):
        ids, scores = np.zeros_like(self.ids), np.zeros_like(self.scores)
        ok(self.start(host(ids), host(scores), stream)); ok(self.d.wait(stream))
        assert (ids == self.ids).all() and (scores == self.scores).all()

# ---------------------------------------------------------------- normal work

def test_copy_sizes_and_offsets():
    d = Device()
    for size in (1, 7, 4095, 4096, 4097, 70001, 4 << 20, (9 << 20) + 13):
        for shift in (0, 1, 4090):
            a = noise(size + shift)
            card = d.alloc(size + shift + 5)
            ok(d.copy(card.part(5, size), host(a[shift:])))
            back = np.zeros(size + 3, np.uint8)
            ok(d.copy(host(back[3:]), card.part(5, size))); ok(d.wait())
            assert (back[3:] == a[shift:]).all() and not back[:3].any(), (size, shift)
            d.free(card)
    d.close()

def test_large_index_in_many_parts():
    """Several tables, rows from host, card and GPU memory, filters, and every kind of target."""
    d, ref = Device(), Device(path=os.environ["TS_REFERENCE"])
    width, x, rx = 8, d.index(8), ref.index(8)
    total, keep = 0, []
    for n in (1, 4000, 200, 9000, 3, 12000):
        counts = rng.integers(0, 3, n).astype(np.uint32)
        rows = rows_of(max(1, counts.sum()), width)
        ids = rng.integers(0, 2**62, n) if n % 2 else None
        source = host(rows)
        if n == 200: source = d.upload(rows)
        if n == 9000:
            source, seen = gpu_memory(rows.nbytes); seen[:rows.nbytes] = np.frombuffer(rows.tobytes(), np.uint8)
        ok(d.add(x, source, counts, ids)); ok(ref.add(rx, host(rows), counts, ids))
        keep.append((rows, counts, ids)); total += n
    count = C.c_uint64(); ok(d.ts.tsIndexCount(x, C.byref(count))); assert count.value == total
    qcounts = np.array([1, 0, 4, 2], np.uint32); queries = rows_of(7, width)
    for k in (1, 128):
        for part in (None, 0.5, 0.0):
            allowed = None if part is None else np.packbits(rng.random((total + 31) // 32 * 32) < part, bitorder="little").view(np.uint32)
            want = np.zeros((4, k), np.int64), np.zeros((4, k), np.float32)
            ok(ref.search(rx, host(queries), qcounts, k, host(want[0]), host(want[1]), allowed))
            for kind in (HOST, CARD, DMABUF):
                size = want[0].nbytes + want[1].nbytes
                if kind == HOST: a = np.zeros(size, np.uint8); target = host(a)
                if kind == CARD: target = d.alloc(size)
                if kind == DMABUF: target, a = gpu_memory(size)
                q = d.upload(queries) if kind == CARD else host(queries)
                ok(d.search(x, q, qcounts, k, target.part(0, want[0].nbytes), target.part(want[0].nbytes, want[1].nbytes), allowed))
                ok(d.wait())
                if kind == CARD: a = d.download(target)
                got = a[:size].tobytes()
                assert got == want[0].tobytes() + want[1].tobytes(), (k, part, kind)
    ok(d.ts.tsIndexDestroy(x)); d.close()

def test_searches_of_many_shapes():
    """Long and short rows, runs of one-row queries, and items that fill much of the SRAM."""
    d, ref = Device(), Device(path=os.environ["TS_REFERENCE"])
    for width, items, longest, queries in ((2, 700, 3, 30), (64, 300, 40, 12), (129, 200, 1, 40),
                                           (384, 40, 200, 9), (1000, 8, 300, 5)):
        x, rx = d.index(width), ref.index(width)
        for part in range(2):
            counts = rng.integers(0, longest + 1, items).astype(np.uint32)
            rows = rows_of(max(1, counts.sum()), width)
            ok(d.add(x, host(rows), counts)); ok(ref.add(rx, host(rows), counts))
        # Mostly one-row queries, with others in between.
        qcounts = np.where(rng.random(queries) < 0.7, 1, rng.integers(0, 40, queries)).astype(np.uint32)
        q = rows_of(max(1, qcounts.sum()), width); k = int(rng.integers(1, 129))
        want = np.zeros((queries, k), np.int64), np.zeros((queries, k), np.float32)
        got = np.zeros_like(want[0]), np.zeros_like(want[1])
        ok(ref.search(rx, host(q), qcounts, k, host(want[0]), host(want[1])))
        ok(d.search(x, host(q), qcounts, k, host(got[0]), host(got[1]))); ok(d.wait())
        assert (got[0] == want[0]).all() and (got[1] == want[1]).all(), width
        ok(d.ts.tsIndexDestroy(x))
    d.close()

def test_empty_index():
    d = Device(); x = d.index(4)
    ids, scores = np.zeros((1, 3), np.int64), np.zeros((1, 3), np.float32)
    ok(d.search(x, host(rows_of(1, 4)), np.array([1], np.uint32), 3, host(ids), host(scores))); ok(d.wait())
    assert (ids == -1).all() and (scores == -np.inf).all()
    d.close()

def test_more_work_than_the_ring_holds():
    d = Device(); a = noise(12000 * 8); card = d.alloc(a.nbytes); back = np.zeros_like(a)
    for i in range(0, a.nbytes, 8): ok(d.copy(card.part(i, 8), host(a[i:i + 8])))
    ok(d.copy(host(back), card)); ok(d.wait())
    assert (a == back).all()
    d.close()

def test_threads_with_their_own_streams():
    d = Device(); w = Work(d); errors = []
    def run():
        try:
            s = d.new_stream()
            for _ in range(15): w.check(s)
            ok(d.ts.tsStreamDestroy(s))
        except BaseException as e: errors.append(e)
    threads = [threading.Thread(target=run) for _ in range(6)]
    for t in threads: t.start()
    for t in threads: t.join()
    assert not errors, errors
    d.close()

def test_wrong_arguments():
    d = Device(); a = noise(64); card = d.alloc(4096)
    other = Device(); theirs = other.alloc(4096)
    assert d.copy(Buffer(CARD, -1, card.address + 4090, 64), host(a)) == INVALID   # past the end
    assert d.copy(Buffer(CARD, -1, theirs.address, 64), host(a)) == INVALID        # another program's
    assert d.copy(card, Buffer(HOST, -1, 4096, 64)) == INVALID                     # no such memory
    assert d.copy(Buffer(DMABUF, 999, 0, 64), card) == INVALID
    assert d.ts.tsMemFree(d.dev, card.part(8, 8)) == INVALID
    assert d.ts.tsMemAlloc(d.dev, C.c_uint64(d.info().memory_bytes), C.byref(Buffer())) == OUT_OF_MEMORY
    assert d.ts.tsDeviceOpen(9, C.byref(C.c_void_p())) == INVALID
    ok(d.wait()); d.close(); other.close()

# ---------------------------------------------------------------- one device to another

def test_two_cards_copy_directly():
    a, b = Device(0), Device(1); size = (5 << 20) + 100
    data = noise(size); source, theirs = a.upload(data), b.alloc(size)
    peer = b.export(theirs)
    ok(a.copy(peer, source)); ok(a.wait())
    assert (b.download(theirs) == data).all()
    back = a.alloc(size); ok(a.copy(back, peer)); ok(a.wait())
    assert (a.download(back) == data).all()
    w = Work(a); at = w.ids.nbytes
    ok(w.start(peer.part(0, at), peer.part(at, w.scores.nbytes))); ok(a.wait())
    assert b.download(theirs.part(0, at + w.scores.nbytes)).tobytes() == w.ids.tobytes() + w.scores.tobytes()
    b.free(theirs)                                         # the dma-buf still keeps the memory
    ok(a.copy(peer, source)); ok(a.wait())
    os.close(peer.fd); a.close(); b.close()

def lost_gpu(kind):
    """The GPU disappears between two searches. PCIe reports nothing for the lost writes."""
    a, b = Device(0), Device(1); card = Card(0); w = Work(a)
    size = w.ids.nbytes + w.scores.nbytes; peer = b.export(b.alloc(size)); at = w.ids.nbytes
    ok(w.start(peer.part(0, at), peer.part(at, size - at))); ok(a.wait())
    other = a.new_stream()
    card.set(card.DELAY_US, 1000)                          # so that all of it is under way first
    card.set(card.KIND, kind); card.lose(Card(1).window, b.info().memory_bytes)
    ok(w.start(peer.part(0, at), peer.part(at, size - at)))
    assert a.wait() == DEVICE
    assert w.start(peer.part(0, at), peer.part(at, size - at)) == DEVICE   # the stream has stopped
    w.check(other)                                         # work for others goes on
    s = a.new_stream(); ok(a.copy(peer, a.alloc(size), s)); assert a.wait(s) == DEVICE
    card.repair(); os.close(peer.fd); a.close(); b.close()
def test_lost_gpu_that_does_not_answer(): lost_gpu(0)
def test_lost_gpu_that_reads_as_all_ones(): lost_gpu(Card.LOST_ONES)

def test_other_card_leaves_while_in_use():
    """Unloading the driver of card 1 waits until card 0 has let go of its memory."""
    a, b = Device(0), Device(1); card, other = Card(0), Card(1)
    peer = b.export(b.alloc(1 << 20)); source = a.alloc(1 << 20)
    card.set(card.DELAY_US, 20000)
    for _ in range(20): ok(a.copy(peer, source))
    other.unbind()
    assert a.copy(peer, source) == DEVICE
    card.repair(); ok(a.wait())
    assert b.wait() == OK and b.copy(b_host := host(noise(8)), Buffer(CARD, -1, 4096, 8)) == DEVICE
    os.close(peer.fd); b.close(); other.bind()
    b = Device(1); Work(b).check(); b.close(); a.close()

# ---------------------------------------------------------------- broken cards

def test_memory_error_stops_one_stream():
    d = Device(); card = Card(0); w = Work(d); good = d.new_stream()
    event = C.c_void_p(); ok(d.ts.tsEventCreate(d.dev, C.byref(event)))
    ok(d.ts.tsEventRecord(d.stream, event))
    card.set(card.DELAY_US, 3000)
    ids, scores = np.zeros_like(w.ids), np.zeros_like(w.scores)
    card.set(card.KIND, card.MEMORY)
    ok(w.start(host(ids), host(scores)))
    ok(w.start(host(ids), host(scores), good))
    assert d.wait() == DEVICE and d.wait() == DEVICE
    ok(d.ts.tsEventWait(event))                            # work before the error was fine
    ok(d.wait(good)); assert (ids == w.ids).all()
    assert w.start(host(ids), host(scores)) == DEVICE
    card.repair(); w.check(good); d.close()

def test_command_that_never_ends():
    d = Device(); card = Card(0); w = Work(d); good = d.new_stream()
    card.set(card.KIND, card.HANG)
    ids, scores = np.zeros_like(w.ids), np.zeros_like(w.scores)
    ok(w.start(host(ids), host(scores)))
    ok(w.start(host(ids), host(scores), good))
    assert d.wait() == DEVICE
    ok(d.wait(good)); assert (ids == w.ids).all()
    card.repair(); d.close()

def test_search_that_fails():
    """The same two faults, but met by a search instead of the copy before it."""
    for fault in (Card.SEARCH_MEMORY, Card.SEARCH_HANG):
        d = Device(); card = Card(0); w = Work(d); good = d.new_stream()
        ids, scores = np.zeros_like(w.ids), np.zeros_like(w.scores)
        card.set(card.DELAY_US, 3000)                      # so that it fails after start() returned
        card.set(card.KIND, fault)
        ok(w.start(host(ids), host(scores)))
        assert d.wait() == DEVICE
        w.check(good); card.repair(); d.close()

def broken_card(kind):
    d = Device(); card = Card(0); w = Work(d)
    ids, scores = np.zeros_like(w.ids), np.zeros_like(w.scores)
    card.set(card.DELAY_US, 100000); ok(w.start(host(ids), host(scores)))
    card.set(card.KIND, kind)
    begin = time.time(); assert d.wait() == DEVICE; assert time.time() - begin < 15
    assert d.copy(host(ids), Buffer(CARD, -1, 4096, 8)) == DEVICE
    e = Device(1); Work(e).check(); e.close()              # the other card does not notice
    d.close(); card.restart()
    d = Device(); Work(d).check(); d.close()
def test_card_that_a_reset_does_not_repair(): broken_card(Card.STUCK)
def test_card_that_is_gone(): broken_card(Card.DEAD)
def test_long_search_that_moves():
    """It takes much longer than timeout_ms, which is 5 seconds here, and the driver lets it work."""
    d = Device(); width = 128; rows = rows_of(1000, width); x = d.index(width)
    for _ in range(24): ok(d.add(x, host(rows), np.ones(1000, np.uint32)))
    ok(d.wait())
    took, count = 0, 1
    while took < 8:                                        # the plain C card needs more queries
        queries = rows_of(20 * count, width); ids, scores = np.zeros((count, 3), np.int64), np.zeros((count, 3), np.float32)
        begin = time.time()
        ok(d.search(x, host(queries), np.full(count, 20, np.uint32), 3, host(ids), host(scores))); ok(d.wait())
        took = time.time() - begin; count *= 2
    d.close()

def test_widest_row():
    d = Device(); width = d.info().max_width
    Work(d, items=20, width=min(width, 30000), k=3).check()
    assert width >= 1024
    x, p = C.c_void_p(), Params(0, 0, 0, width + 1)
    if width < 1 << 30: assert d.ts.tsIndexCreate(d.dev, C.byref(p), C.byref(x)) == NOT_SUPPORTED
    d.close()

def test_firmware_that_hangs(): broken_card(Card.FIRMWARE_HANG)   # sim/test_boot.py reads its trace

def test_driver_unloads_during_work():
    d = Device(); card = Card(0); w = Work(d)
    a = noise(8 << 20); target = d.alloc(a.nbytes)
    card.set(card.DELAY_US, 200000)                        # one command alone takes longer than the sleep below
    ok(d.copy(target, host(a)))
    result = []; t = threading.Thread(target=lambda: result.append(d.wait())); t.start()
    time.sleep(0.1); card.unbind(); t.join()
    assert result == [DEVICE]
    assert d.copy(target, host(a)) == DEVICE
    card.repair()
    card.bind()                                            # while the old file is still open
    assert d.copy(target, host(a)) == DEVICE
    d.close()
    d = Device(); Work(d).check(); d.close()

def test_program_killed_during_work():
    """The driver ends its work and gives the memory back."""
    card = Card(0); child = os.fork()
    if not child:
        d = Device(); target = d.alloc(d.info().memory_bytes // 2); a = noise(1 << 20)
        while True:
            d.copy(target, host(a)); d.copy(host(a), target)
    time.sleep(1.5); os.kill(child, signal.SIGKILL); os.waitpid(child, 0)
    d = Device(); d.free(d.alloc(d.info().memory_bytes - 4096)); Work(d).check(); d.close()

def test_module_reload():
    subprocess.check_call(["busybox", "rmmod", "tensor_search"])
    subprocess.check_call(["busybox", "insmod", os.environ["TS_MODULE"], "timeout_ms=5000"])
    while not os.path.exists("/dev/tensor_search1"): time.sleep(0.1)
    for n in (0, 1): d = Device(n); Work(d).check(); d.close()

def test_top_of_card_memory():
    d = Device(); size = d.info().memory_bytes
    low = d.alloc(size - (1 << 20)); a = noise(100000); high = d.alloc(a.nbytes)
    assert high.address > size - (1 << 20)
    ok(d.copy(high, host(a))); ok(d.wait()); assert (d.download(high) == a).all()
    if int(open(Card(0).path + "/resource").read().split("\n")[2].split()[1], 16) - Card(0).window + 1 < size:
        fd = C.c_int(-1)                                   # above the window no other device can reach it
        assert d.ts.tsMemExport(d.dev, high, C.byref(fd)) != OK
        d.close(); return
    e = Device(1); peer = d.export(high); there = e.alloc(a.nbytes)
    ok(e.copy(there, peer)); ok(e.wait()); assert (e.download(there) == a).all()
    os.close(peer.fd); d.close(); e.close()

words = sys.argv[1:]
tests = [(n[5:].replace("_", " "), f) for n, f in list(globals().items()) if n.startswith("test_")]
failed = 0
for name, f in tests:
    if words and not any(w in name for w in words): continue
    begin = time.time()
    try: f(); print(f"ok      {name} ({time.time() - begin:.1f} s)", flush=True)
    except Exception:
        import traceback
        failed += 1
        for n in (0, 1):
            if os.path.exists(f"/dev/tensor_search{n}"): Card(n).repair()
        print(f"FAILED  {name}", flush=True); traceback.print_exc()
print(f"{failed} failed" if failed else "all passed")
sys.exit(failed != 0)
