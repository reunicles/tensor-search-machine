#!/usr/bin/env python3
"""Checks any library that implements tensor_search.h against a separate NumPy search.

By default it builds and checks api/reference.c. Set TS_LIBRARY to the path of another
library, such as the one for the card, to run the same searches there. Sizes that differ
between cards, such as the largest k, are read from the device. Needs NumPy and, for the
default, a C compiler."""
import ctypes as C, os, subprocess, tempfile
import numpy as np

here = os.path.dirname(os.path.abspath(__file__))
lib_path = os.environ.get("TS_LIBRARY")
if not lib_path:
    lib_path = os.path.join(tempfile.mkdtemp(), "libts.so")
    subprocess.check_call([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                           "-fPIC", "-shared", "-o", lib_path, here + "/reference.c", "-lm"])
ts = C.CDLL(lib_path)

class Buffer(C.Structure):
    _fields_ = [("space", C.c_int), ("fd", C.c_int), ("address", C.c_uint64), ("bytes", C.c_uint64)]
class Params(C.Structure):
    _fields_ = [("kind", C.c_int), ("format", C.c_int), ("metric", C.c_int), ("width", C.c_uint32)]
class Info(C.Structure):
    _fields_ = [("interface_version", C.c_uint32), ("search_units", C.c_uint32),
                ("multipliers", C.c_uint32), ("max_k", C.c_uint32), ("memory_bytes", C.c_uint64),
                ("tile_buffer_bytes", C.c_uint32), ("can_use_dmabuf", C.c_uint32),
                ("max_width", C.c_uint32)]
class Queries(C.Structure):
    _fields_ = [("rows", Buffer), ("row_counts", C.c_void_p), ("count", C.c_uint32)]

def buf(a): return Buffer(0, -1, a.ctypes.data, a.nbytes)
def ptr(a): return None if a is None else C.c_void_p(a.ctypes.data)
def ok(status): assert status == 0, status

def expected(query, items, k, allowed):
    """float64 holds these sums exactly, because the values are multiples of 1/1024."""
    ranked = []
    for i, (item, ident) in enumerate(items):
        if len(item) == 0 or not allowed[i]: continue
        total = np.float32(0)
        for q in query:
            sims = np.zeros(len(item), np.float32)
            for s in range(0, len(q), 64):
                sims += (item[:, s:s+64].astype(float) @ q[s:s+64].astype(float)).astype(np.float32)
            total += sims.max()
        ranked.append((-total, i, ident))
    ranked.sort()
    ids = [r[2] for r in ranked[:k]]; scores = [-r[0] for r in ranked[:k]]
    pad = k - len(ids)
    return ids + [-1] * pad, scores + [-np.inf] * pad

rng = np.random.default_rng(1)
dev, stream, event = C.c_void_p(), C.c_void_p(), C.c_void_p()
ok(ts.tsDeviceOpen(0, C.byref(dev))); ok(ts.tsStreamCreate(dev, C.byref(stream))); ok(ts.tsEventCreate(dev, C.byref(event)))
info = Info(); ok(ts.tsDeviceGetInfo(dev, C.byref(info)))
assert info.interface_version >> 16 == 0, "this suite checks interface version 0.x"
assert info.max_k > 0 and info.max_width >= 768
values = lambda rows, width: (rng.integers(-1024, 1025, (rows, width)) / 1024).astype(np.float16)

checked = 0
for width, max_rows, max_qrows, n, k in [(128, 12, 32, 60, 10), (768, 1, 1, 200, 10), (50, 5, 4, 40, 64), (64, 3, 8, 3, 128), (1, 2, 3, 90, 7)]:
    k = min(k, info.max_k)
    params, index = Params(0, 0, 0, width), C.c_void_p()
    ok(ts.tsIndexCreate(dev, C.byref(params), C.byref(index)))
    items = []
    for part in range(2):  # two adds, the second with the caller's ids
        counts = rng.integers(0 if max_rows > 1 else 1, max_rows + 1, n).astype(np.uint32)
        rows = values(counts.sum(), width)
        ids = rng.integers(0, 2**40, n).astype(np.int64) if part else None
        ok(ts.tsIndexAddAsync(stream, index, buf(rows), ptr(counts), ptr(ids), n))
        for c, r in enumerate(np.split(rows, np.cumsum(counts)[:-1])): items.append((r, int(ids[c]) if part else c))
    for filtered in (False, True):
        allowed = rng.random(2 * n) < 0.5 if filtered else np.ones(2 * n, bool)
        words = np.packbits(np.pad(allowed, (0, -2 * n % 32)), bitorder="little").view(np.uint32)
        qcounts = rng.integers(1, max_qrows + 1, 5).astype(np.uint32)
        qrows = values(qcounts.sum(), width)
        got_ids, got = np.zeros((5, k), np.int64), np.zeros((5, k), np.float32)
        queries = Queries(buf(qrows), qcounts.ctypes.data, 5)
        ok(ts.tsSearchAsync(stream, index, C.byref(queries), k, ptr(words) if filtered else None, buf(got_ids), buf(got)))
        ok(ts.tsEventRecord(stream, event)); ok(ts.tsEventWait(event))
        for j, query in enumerate(np.split(qrows, np.cumsum(qcounts)[:-1])):
            want_ids, want = expected(query, items, k, allowed)
            assert got_ids[j].tolist() == want_ids, (width, j)
            assert got[j].tolist() == [float(v) for v in want], (width, j)
            checked += 1
    ts.tsIndexDestroy(index)
params, index = Params(1, 0, 0, 8), C.c_void_p()
assert ts.tsIndexCreate(dev, C.byref(params), C.byref(index)) == 3  # IVF is reserved
ts.tsStreamDestroy(stream); ts.tsEventDestroy(event); ts.tsDeviceClose(dev)
print(f"{checked} searches match")
