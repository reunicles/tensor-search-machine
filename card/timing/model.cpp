// SPDX-License-Identifier: BSD-2-Clause
//
// Timing model of one search unit: a simple in-order RISC-V core, the vector unit, the SRAM,
// and the streamer that fills the SRAM from DRAM. Clock by clock, but not RTL: Spike has
// already worked out what every instruction does, and this program works out when.
//
//   spike --log-commits ... 2>&1 | model "issue=1 ghz=1" "issue=2 ghz=1" ...
//
// Reads one trace, runs it once for each argument, and prints one JSON object per line.
// timing.py takes the numbers from card/chip.toml.
//
// How it works. Each instruction gets a start time from the time its inputs are ready and
// the time its unit is free. The core starts instructions in program order and hands vector
// instructions to three units (memory, multipliers, everything else). Each unit keeps
// program order, but the units do not wait for each other unless they share a register.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using std::max;
using u64 = uint64_t;

constexpr int REG_BYTES = 128;  // VLEN = 1024

[[noreturn]] static void fail(const std::string &why) {
  fprintf(stderr, "model: %s\n", why.c_str());
  exit(1);
}

// ---- The trace ----

enum Kind : uint8_t { ALU, MUL, DIV, FP, LOAD, STORE, BRANCH, JUMP, V_LOAD, V_STORE, V_LOAD_DOT, V_DOT, V_TOPK, V_SUM, V_OP };
struct Regs { uint8_t first, count; };
struct Op {
  Kind kind = ALU;
  bool taken = false, vector_to_scalar = false;
  // Scalar registers: 1 to 31 are x, 32 to 63 are f, 0 is none.
  uint8_t in[3] = {}, out[2] = {};
  Regs vin[3] = {}, vout = {};
  uint32_t pc = 0, elements = 0, bytes = 0;
  u64 address = 0;
};

static Op decode(u64 pc, uint32_t w, uint32_t vl, uint32_t vtype, u64 address) {
  Op o;
  o.pc = uint32_t(pc);
  o.address = address;
  uint8_t rd = w >> 7 & 31, f3 = w >> 12 & 7, rs1 = w >> 15 & 31, rs2 = w >> 20 & 31;
  uint32_t f7 = w >> 25, f6 = w >> 26, opcode = w & 127;
  uint32_t sew = 8u << (vtype >> 3 & 7);
  auto f = [](uint8_t r) { return uint8_t(32 + r); };
  auto regs = [](uint32_t bytes) { return uint8_t(max(1u, (bytes + REG_BYTES - 1) / REG_BYTES)); };
  switch (opcode) {
    case 0x37: case 0x17: o.out[0] = rd; break;
    case 0x13: case 0x1b: o.in[0] = rs1; o.out[0] = rd; break;
    case 0x33: case 0x3b:
      o.kind = f7 != 1 ? ALU : f3 < 4 ? MUL : DIV;
      o.in[0] = rs1; o.in[1] = rs2; o.out[0] = rd;
      break;
    case 0x03: o.kind = LOAD; o.in[0] = rs1; o.out[0] = rd; break;
    case 0x23: o.kind = STORE; o.in[0] = rs1; o.in[1] = rs2; break;
    case 0x63: o.kind = BRANCH; o.in[0] = rs1; o.in[1] = rs2; break;
    case 0x6f: o.kind = JUMP; o.out[0] = rd; break;
    case 0x67: o.kind = JUMP; o.in[0] = rs1; o.out[0] = rd; break;
    case 0x73: o.in[0] = f3 < 4 ? rs1 : 0; o.out[0] = rd; break;
    case 0x43: case 0x47: case 0x4b: case 0x4f:
      o.kind = FP; o.in[0] = f(rs1); o.in[1] = f(rs2); o.in[2] = f(w >> 27); o.out[0] = f(rd);
      break;
    case 0x53: {
      o.kind = FP;
      uint32_t op = f7 >> 2;
      bool from_x = op == 0x1a || op == 0x1e, to_x = op == 0x14 || op == 0x18 || op == 0x1c;
      o.in[0] = from_x ? rs1 : f(rs1);
      if (op != 0x08 && op != 0x0b && op < 0x18) o.in[1] = f(rs2);
      o.out[0] = to_x ? rd : f(rd);
      break;
    }
    case 0x07: case 0x27: {
      bool load = opcode == 0x07;
      if (f3 >= 1 && f3 <= 4) {
        o.kind = load ? LOAD : STORE;
        o.in[0] = rs1;
        if (load) o.out[0] = f(rd); else o.in[1] = f(rd);
        if (!load) o.in[1] = f(rs2);
        break;
      }
      uint32_t eew = f3 == 0 ? 8 : 16u << (f3 - 5), nf = (w >> 29) + 1;
      if (w >> 26 & 3) fail("strided and indexed vector loads are not modelled");
      if (rs2 == 8) o.bytes = nf * REG_BYTES;
      else if (rs2 == 11) o.bytes = (vl + 7) / 8;
      else if (nf == 1) o.bytes = vl * eew / 8;
      else fail("segment loads are not modelled");
      o.kind = load ? V_LOAD : V_STORE;
      o.in[0] = rs1;
      (load ? o.vout : o.vin[0]) = Regs{rd, regs(o.bytes)};
      break;
    }
    case 0x0b:
      if (f3 == 1) {  // ts.ldshape: address and rows, into rd and rd + 1
        o.kind = LOAD; o.in[0] = rs1; o.in[1] = rs2; o.out[0] = rd; o.out[1] = uint8_t(rd + 1);
      } else if (f3 == 2) {  // ts.vfwbdot.vv
        o.kind = V_DOT; o.elements = vl;
        o.vin[0] = {rs1, 1}; o.vin[1] = {uint8_t(rs2 & 24), 8}; o.vin[2] = o.vout = {rd, 1};
      } else if (f3 == 3) {  // ts.vlfwbdot: address step in rs2, result address in rs1
        o.kind = V_LOAD_DOT; o.elements = vl; o.bytes = vl * 2;
        o.in[0] = rs1; o.in[1] = rs2; o.out[0] = rs1;
        o.vin[1] = {uint8_t((w >> 25 & 3) * 8), 8}; o.vin[2] = o.vout = {rd, 1};
      } else {  // ts.vtopk.vfx
        o.kind = V_TOPK; o.in[0] = f(rs1); o.in[1] = rs2;
        o.vin[0] = o.vout = {rd, regs(vl * 8)};
      }
      break;
    case 0x57: {
      if (f3 == 7) {  // vsetvli and friends: the core tracks vl itself
        o.in[0] = (w >> 30) == 3 ? 0 : rs1;
        o.out[0] = rd;
        break;
      }
      o.kind = V_OP;
      uint8_t n = regs(vl * sew / 8);
      bool fp = f3 == 1 || f3 == 5, integer_mul = f3 == 2 || f3 == 6;
      bool vv = f3 < 3, reduction = (f3 == 1 && (f6 & 0x39) == 1) || (f3 == 2 && f6 < 8);
      bool compare = (f6 >= 0x18 && f6 < 0x20) && !(integer_mul);
      o.vin[0] = {rs2, n};
      if (vv) o.vin[1] = {rs1, uint8_t(reduction ? 1 : n)};
      else if (f3 == 5) o.in[0] = f(rs1);
      else if (f3 != 3) o.in[0] = rs1;
      if (!(w >> 25 & 1)) o.vin[2] = {0, 1};
      o.vout = {rd, uint8_t(reduction || compare ? 1 : n)};
      o.elements = vl;
      if (f6 == 0x10 && (fp || integer_mul)) {
        if (vv) {  // vfmv.f.s, vmv.x.s, vcpop, vfirst
          o.vector_to_scalar = true;
          o.out[0] = fp ? f(rd) : rd;
          o.vin[0].count = 1; o.vin[1] = {}; o.vout = {};
        } else {
          o.vin[0] = {}; o.vout.count = 1;
        }
      } else if (f3 == 3 && f6 == 0x27) {  // whole register move
        o.vin[0].count = o.vout.count = uint8_t(rs1 + 1);
      } else if (f6 == 0x17 && (w >> 25 & 1)) {  // vmv.v
        o.vin[0] = {};
      } else if (f3 == 1 && f6 == 3) {
        o.kind = V_SUM;  // vfredosum: one addition after another
      }
      break;
    }
    case 0x0f: break;
    default: fail("unknown instruction " + std::to_string(w));
  }
  return o;
}

// The part between the markers slti zero, zero, 1 and slti zero, zero, 2.
static std::vector<Op> read_trace() {
  std::vector<Op> trace;
  static char line[1 << 20];
  bool on = false, done = false;
  u64 vl = 0, vtype = 0;
  uint32_t next = 0;
  while (fgets(line, sizeof line, stdin)) {
    u64 pc;
    uint32_t word;
    int used;
    if (sscanf(line, "core 0: 3 0x%lx (0x%x)%n", &pc, &word, &used) != 2) continue;
    if (const char *p = strstr(line + used, "_vl 0x")) vl = strtoull(p + 4, nullptr, 16);
    if (const char *p = strstr(line + used, "_vtype 0x")) vtype = strtoull(p + 7, nullptr, 16);
    if (word == 0x00102013) { on = true; continue; }
    if (word == 0x00202013) { on = false; done = true; }
    if (!on) continue;
    if ((word & 3) != 3) fail("compressed instructions are not modelled");
    if (!trace.empty() && next != uint32_t(pc)) trace.back().taken = true;
    next = uint32_t(pc) + 4;
    const char *mem = strstr(line + used, " mem 0x");
    trace.push_back(decode(pc, word, uint32_t(vl), uint32_t(vtype),
                           mem ? strtoull(mem + 5, nullptr, 16) : 0));
  }
  if (!done) fail("the trace has no end marker");
  return trace;
}

// ---- The machine ----

struct Config {
  std::map<std::string, double> value;
  explicit Config(const std::string &text) {
    std::istringstream words(text);
    for (std::string w; words >> w;) {
      size_t eq = w.find('=');
      if (eq == std::string::npos) fail("expected name=value, got " + w);
      value[w.substr(0, eq)] = atof(w.c_str() + eq + 1);
    }
  }
  double operator[](const char *name) const {
    auto it = value.find(name);
    if (it == value.end()) fail(std::string("missing setting ") + name);
    return it->second;
  }
};

// Copies the items from DRAM into a ring of SRAM, in order. DRAM delivers at its peak rate,
// except for one pause in every refresh interval, which brings the average down to the rate
// that Ramulator measured. That is the least even delivery with that average.
struct Streamer {
  static constexpr u64 LINE = REG_BYTES;
  u64 base, lines, chunk_lines, banks;
  int64_t ring_lines;
  double line_time, refresh_every, pause, latency;
  double clock = 0, next_refresh;
  std::vector<double> arrival;  // when each line is in SRAM
  std::vector<double> freed;    // when the search has finished with each chunk
  std::vector<std::pair<u64, u64>> writes;  // (cycle, banks written), for finding clashes

  Streamer(const Config &c, u64 base_, u64 end)
      : base(base_), lines((end - base_ + LINE - 1) / LINE), banks(u64(c["banks"])),
        ring_lines(int64_t(c["ring_bytes"]) / int64_t(LINE)), writes(1 << 14, {~0ull, 0}) {
    // The core tells the streamer about free space in steps of an eighth of the ring.
    chunk_lines = u64(max<int64_t>(1, ring_lines / 8));
    double ghz = c["ghz"];
    line_time = LINE * ghz / c["dram_peak"] * c["table_share"];
    refresh_every = c["refresh_ns"] * ghz;
    pause = refresh_every * (1 - c["dram_rate"] / c["dram_peak"]);
    latency = c["dram_ns"] * ghz;
    next_refresh = refresh_every / 2;
    freed.assign(lines / chunk_lines + 2, -1);
    clock = latency;
  }
  bool contains(u64 address) const { return address >= base && address < base + lines * LINE; }

  bool deliver_next() {
    u64 n = arrival.size();
    if (n >= lines) return false;
    double t = clock;
    if (int64_t(n) >= ring_lines) {  // takes the place of a line one ring earlier
      double free_at = freed[(n - u64(ring_lines)) / chunk_lines];
      if (free_at < 0) return false;
      t = max(t, free_at + latency);
    }
    t += line_time;
    if (t > next_refresh) {
      t += pause;
      while (next_refresh < t) next_refresh += refresh_every;
    }
    clock = t;
    arrival.push_back(t);
    u64 cycle = u64(t);
    auto &w = writes[cycle % writes.size()];
    if (w.first != cycle) w = {cycle, 0};
    w.second |= 1ull << (n % banks);
    return true;
  }
  double ready(u64 line) {
    while (arrival.size() <= line)
      if (!deliver_next()) return -1;
    return arrival[line];
  }
  // A bank serves one access per cycle, and the streamer goes first.
  bool clashes(u64 cycle, u64 address) {
    while ((arrival.empty() || arrival.back() <= double(cycle)) && deliver_next()) {}
    const auto &w = writes[cycle % writes.size()];
    return w.first == cycle && (w.second >> (address / LINE % banks) & 1);
  }
};

static void run(const std::vector<Op> &trace, const Config &c) {
  const u64 stream_base = u64(c["stream_base"]), stream_end = stream_base + u64(c["stream_bytes"]);
  Streamer stream(c, stream_base, stream_end);
  const u64 width = u64(c["issue"]), vector_width = u64(c["vector_issue"]), queue = u64(c["queue"]);
  const u64 sram_latency = u64(c["sram_cycles"]), dot_latency = u64(c["dot_cycles"]);
  const u64 dot_elements = u64(c["multipliers"]) / 8;
  // Rows that ts.vlfwbdot has loaded, or is loading, and not yet scored.
  std::vector<u64> row_buffer(static_cast<u64>(c["row_buffer"]), 0);
  size_t next_row = 0;

  // The first stream address still needed after each instruction, to know what can be freed.
  std::vector<u64> still_needed(trace.size() + 1, stream_end);
  for (size_t i = trace.size(); i-- > 0;) {
    still_needed[i] = still_needed[i + 1];
    if ((trace[i].kind == V_LOAD || trace[i].kind == V_LOAD_DOT) && stream.contains(trace[i].address))
      still_needed[i] = std::min(still_needed[i], trace[i].address);
  }
  size_t freed_chunks = 0;

  u64 scalar_ready[64] = {}, vector_ready[32] = {}, last_read[32] = {};
  u64 now = 0;                          // the cycle in which the core starts instructions
  u64 used = 0, used_vector = 0, used_memory = 0;  // slots taken in that cycle
  u64 memory_free = 0, dot_free = 0, op_free = 0, stores_done = 0, end = 0;
  u64 last_start = 0;
  std::vector<u64> waiting(queue, 0);   // start times of the last vector instructions
  size_t slot = 0;
  std::map<uint32_t, int> predictor;    // two bits for each branch
  // Work done, for the power estimate.
  u64 instructions = 0, vector_instructions = 0, stream_reads = 0, other_reads = 0, sram_writes = 0;
  u64 multiplies = 0, dots = 0, register_reads = 0, register_writes = 0, mispredicts = 0, clashes = 0;
  double waited = 0;
  u64 halfway = 0;  // when the second half of the items is first read

  auto advance_to = [&](u64 t) {
    if (t > now) { now = t; used = used_vector = used_memory = 0; }
  };
  // Returns false if the data can never arrive, because the ring holds only data still in use.
  auto start_vector = [&](const Op &o, u64 issued, bool queued = true) {
    u64 start = issued + 1;
    for (const Regs &r : o.vin)
      for (int i = 0; i < r.count; i++) start = max(start, vector_ready[(r.first + i) & 31]);
    u64 cycles = 1, latency = 2;
    u64 *unit = &op_free;
    int most = max({o.vin[0].count, o.vin[1].count, o.vout.count});
    switch (o.kind) {
      case V_LOAD: case V_STORE: unit = &memory_free; latency = sram_latency; break;
      case V_DOT: unit = &dot_free; cycles = (o.elements + dot_elements - 1) / dot_elements; latency = dot_latency; break;
      case V_SUM: cycles = o.elements * u64(c["fp_cycles"]); latency = 1; break;
      case V_TOPK: cycles = most; latency = 3; break;
      default: cycles = max(1, most); break;
    }
    start = max(start, *unit);
    // Do not overwrite a register before the last older instruction has read or written it.
    for (int i = 0; i < o.vout.count; i++) {
      int r = (o.vout.first + i) & 31;
      u64 busy = max(last_read[r], vector_ready[r]);
      if (busy > start + latency + i) start = busy - latency - i;
    }
    for (const Regs &r : o.vin) {
      for (int i = 0; i < r.count; i++) last_read[(r.first + i) & 31] = max(last_read[(r.first + i) & 31], start);
      register_reads += r.count;
    }
    register_writes += o.vout.count;
    vector_instructions += queued;
    if (o.kind == V_LOAD || o.kind == V_STORE) {
      u64 first = o.address / REG_BYTES, count = (o.address + max(o.bytes, 1u) - 1) / REG_BYTES - first + 1;
      u64 t = start;
      for (u64 i = 0; i < count; i++) {
        u64 at = (first + i) * REG_BYTES;
        if (o.kind == V_LOAD && stream.contains(at)) {
          double arrives = stream.ready((at - stream_base) / REG_BYTES);
          if (arrives < 0) return false;
          if (arrives + 1 > double(t)) { waited += arrives + 1 - double(t); t = u64(arrives + 1); }
          stream_reads++;
          if (!halfway && at >= stream_base + (stream_end - stream_base) / 2) halfway = t;
        } else {
          (o.kind == V_LOAD ? other_reads : sram_writes)++;
        }
        while (stream.clashes(t, at)) { t++; clashes++; }
        if (i == 0) start = t;
        if (i < o.vout.count) vector_ready[(o.vout.first + i) & 31] = t + latency;
        for (u64 r = i; o.kind == V_LOAD && r < o.vout.count; r++)  // an unaligned load ends a line later
          vector_ready[(o.vout.first + r) & 31] = t + latency + (r - i);
        t++;
      }
      memory_free = t;
      if (o.kind == V_STORE) stores_done = max(stores_done, t);
      end = max(end, t + latency);
    } else {
      *unit = start + cycles;
      for (int i = 0; i < o.vout.count; i++)
        vector_ready[(o.vout.first + i) & 31] = start + latency + (o.kind == V_SUM ? cycles : std::min<u64>(i, cycles - 1));
      u64 done = start + cycles + latency;
      if (o.vector_to_scalar)
        for (uint8_t r : o.out) if (r) scalar_ready[r] = done + 1;
      end = max(end, done);
      if (o.kind == V_DOT) { dots++; multiplies += 8 * o.elements; }
    }
    last_start = start;
    if (queued) {
      waiting[slot] = start;
      slot = (slot + 1) % queue;
    }
    return true;
  };
  // ts.vlfwbdot is a load into the row buffer and a score out of it.
  auto start_load_dot = [&](const Op &o, u64 issued) {
    Op load, dot;
    load.kind = V_LOAD; load.address = o.address; load.bytes = o.bytes;
    dot.kind = V_DOT; dot.elements = o.elements; dot.vin[1] = o.vin[1]; dot.vin[2] = dot.vout = o.vout;
    // A load starts only once there is a free place for its row.
    memory_free = max(memory_free, row_buffer[next_row]);
    if (!start_vector(load, issued)) return false;
    start_vector(dot, max(issued, last_start + sram_latency - 1), false);
    row_buffer[next_row] = last_start;
    next_row = (next_row + 1) % row_buffer.size();
    return true;
  };

  for (size_t i = 0; i < trace.size(); i++) {
    const Op &o = trace[i];
    bool vector = o.kind >= V_LOAD, memory = o.kind == LOAD || o.kind == STORE;
    u64 t = now;
    for (uint8_t r : o.in) if (r) t = max(t, scalar_ready[r]);
    if (o.kind == LOAD) t = max(t, stores_done);  // it may read what a vector store wrote
    if (vector) t = max(t, waiting[slot]);        // room in the queue
    advance_to(t);
    if (used >= width || (vector && used_vector >= vector_width) || (memory && used_memory >= 1)) advance_to(now + 1);
    used++;
    used_vector += vector;
    used_memory += memory;
    instructions++;

    if (vector) {
      if (o.kind == V_LOAD_DOT ? !start_load_dot(o, now) : !start_vector(o, now)) {
        puts("{\"fits\": false}");
        return;
      }
      if (o.kind == V_LOAD_DOT) scalar_ready[o.in[0]] = now + 1;
      while (freed_chunks < stream.freed.size() &&
             (freed_chunks + 1) * stream.chunk_lines * REG_BYTES <= still_needed[i + 1] - stream_base)
        stream.freed[freed_chunks++] = double(memory_free);
      continue;
    }
    u64 latency = o.kind == LOAD ? u64(c["load_cycles"]) : o.kind == MUL ? 3 : o.kind == DIV ? 20 : o.kind == FP ? u64(c["fp_cycles"]) : 1;
    for (uint8_t r : o.out) if (r) scalar_ready[r] = now + latency;
    if (o.kind == BRANCH) {
      int &state = predictor.try_emplace(o.pc, 1).first->second;
      bool right = (state >= 2) == o.taken;
      state = o.taken ? std::min(3, state + 1) : max(0, state - 1);
      if (!right) { mispredicts++; advance_to(now + 1 + u64(c["mispredict_cycles"])); }
      else if (o.taken) advance_to(now + 2);
    } else if (o.kind == JUMP) {
      advance_to(now + 2);
    }
    end = max(end, now + latency);
  }
  end = max(end, now);
  printf("{\"fits\": true, \"cycles\": %lu, \"second_half\": %lu, \"instructions\": %lu, \"vector_instructions\": %lu, \"stream_reads\": %lu, "
         "\"other_reads\": %lu, \"sram_writes\": %lu, \"dots\": %lu, \"multiplies\": %lu, \"register_reads\": %lu, "
         "\"register_writes\": %lu, \"mispredicts\": %lu, \"clashes\": %lu, \"waited_for_dram\": %.0f}\n",
         end, end - halfway, instructions, vector_instructions, stream_reads, other_reads, sram_writes, dots, multiplies,
         register_reads, register_writes, mispredicts, clashes, waited);
}

int main(int argc, char **argv) {
  std::vector<Op> trace = read_trace();
  for (int i = 1; i < argc; i++) run(trace, Config(argv[i]));
}
