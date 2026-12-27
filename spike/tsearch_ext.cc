// SPDX-License-Identifier: BSD-2-Clause
//
// The three Xtsearch instructions as a Spike plugin, written separately from the
// Sail version so that the two simulators can be checked against each other. The
// exact sum uses 128-bit floats, whose 113-bit significand holds any sum of FP16
// products exactly.
#include "config.h"
#include "decode_macros.h"
#include "extension.h"
#include "mmu.h"
#include "processor.h"
#include "trap.h"
#include "v_ext_macros.h"

#include <algorithm>
#include <cstring>
#include <vector>

static void require_ok(bool ok, insn_t insn) {
  if (!ok) throw trap_illegal_instruction(insn.bits());
}

static reg_t do_dot(processor_t *p, insn_t insn, reg_t pc) {
  auto &vu = p->VU;
  auto *s = p->get_state();
  unsigned group = insn.rs2() & 24, block = insn.rs2() & 7;
  unsigned dest_regs = std::max(1, int(256 / vu.VLEN));
  require_ok(s->sstatus->enabled(SSTATUS_VS) && s->sstatus->enabled(SSTATUS_FS) && !vu.vill &&
                 vu.vsew == 16 && vu.vflmul == 1 && vu.vstart->read() == 0 &&
                 (block == 0 || block * 256 < vu.VLEN) && insn.rd() % dest_regs == 0 &&
                 (insn.rs1() < insn.rd() || insn.rs1() >= insn.rd() + dest_regs) &&
                 (insn.rd() + dest_regs <= group || insn.rd() >= group + 8),
             insn);
  auto saved_rm = softfloat_roundingMode;
  softfloat_roundingMode = softfloat_round_near_even;
  softfloat_exceptionFlags = 0;
  for (unsigned j = 0; j < 8 && vu.vl->read(); j++) {
    float128_t zero = i32_to_f128(0), sum = zero;
    bool nan = false, inf[2] = {false, false};
    for (reg_t i = 0; i < vu.vl->read(); i++) {
      float128_t prod = f128_mul(f16_to_f128(f16(vu.elt<uint16_t>(insn.rs1(), i))),
                                 f16_to_f128(f16(vu.elt<uint16_t>(group + j, i))));
      auto cls = f128_classify(prod);
      if (cls & 0x300) nan = true;
      else if (cls & 0x81) inf[cls == 1] = true;
      else sum = f128_add(sum, prod);
    }
    float32_t total;
    if (!nan && inf[0] && inf[1]) softfloat_exceptionFlags |= softfloat_flag_invalid;
    if (nan || (inf[0] && inf[1])) total = f32(0x7fc00000);
    else if (inf[0] || inf[1]) total = f32(inf[1] ? 0xff800000 : 0x7f800000);
    else total = f128_to_f32(sum);
    auto &acc = vu.elt<float32_t>(insn.rd(), block * 8 + j, true);
    acc = f32_add(acc, total);
  }
  if (softfloat_exceptionFlags) s->fflags->write(s->fflags->read() | softfloat_exceptionFlags);
  softfloat_exceptionFlags = 0;
  softfloat_roundingMode = saved_rm;
  s->sstatus->dirty(SSTATUS_VS);
  return pc + 4;
}

static reg_t do_topk(processor_t *p, insn_t insn, reg_t pc) {
  auto &vu = p->VU;
  auto *s = p->get_state();
  unsigned regs = std::max(1, int(vu.vflmul));
  require_ok(s->sstatus->enabled(SSTATUS_VS) && s->sstatus->enabled(SSTATUS_FS) && !vu.vill &&
                 vu.vsew == 64 && vu.vstart->read() == 0 && insn.rd() % regs == 0,
             insn);
  float score;
  uint32_t bits = unboxF32(s->FPR[insn.rs1()]);
  memcpy(&score, &bits, 4);
  if (score == score) {
    if (score == 0) bits = 0;
    int32_t key = int32_t(bits) < 0 ? int32_t(~bits | 0x80000000u) : int32_t(bits);
    int64_t entry = int64_t((uint64_t(uint32_t(key)) << 32) | uint32_t(~s->XPR[insn.rs2()]));
    std::vector<int64_t> list;
    for (reg_t i = 0; i < vu.vl->read(); i++) list.push_back(vu.elt<int64_t>(insn.rd(), i));
    auto place = std::find_if(list.begin(), list.end(), [&](int64_t e) { return e < entry; });
    if (place != list.end()) {
      list.insert(place, entry);
      list.pop_back();
      for (reg_t i = 0; i < list.size(); i++) vu.elt<int64_t>(insn.rd(), i, true) = list[i];
    }
  }
  s->sstatus->dirty(SSTATUS_VS);
  return pc + 4;
}

static reg_t do_ldshape(processor_t *p, insn_t insn, reg_t pc) {
  auto &x = p->get_state()->XPR;
  require_ok(insn.rd() != 0 && insn.rd() % 2 == 0, insn);
  uint32_t want = x[insn.rs2()];
  reg_t base = x[insn.rs1()];
  uint64_t data = p->get_mmu()->load<uint64_t>(base);
  uint64_t shape = p->get_mmu()->load<uint64_t>(base + 8);
  int32_t rows = shape;
  bool usable = uint32_t(shape >> 32) == want && rows >= 0;
  x.write(insn.rd(), data);
  x.write(insn.rd() + 1, usable ? int64_t(rows) : -1);
  return pc + 4;
}

struct tsearch_t : public extension_t {
  const char *name() const override { return "tsearch"; }
  std::vector<insn_desc_t> get_instructions(const processor_t &) override {
    auto bad = &::illegal_instruction;
    auto rv64 = [&](insn_bits_t match, insn_func_t f) {
      return insn_desc_t{match, 0xfe00707f, bad, f, bad, f, bad, f, bad, f};
    };
    return {rv64(0x0200200b, do_dot), rv64(0x0000000b, do_topk), rv64(0x0000100b, do_ldshape)};
  }
  std::vector<disasm_insn_t *> get_disasms(const processor_t *) override { return {}; }
};

REGISTER_EXTENSION(tsearch, []() { static tsearch_t ext; return &ext; })
