// SPDX-License-Identifier: BSD-2-Clause
//
// Xtsearch: custom instructions for tensor search. RV64 only.
//
//   ts.vfwbdot.vv vd, vs2, vs1     FP16 dot products of one row with eight rows
//   ts.vlfwbdot   vd, (rs1), rs2, vs2   the same with a row from memory, then step to the next
//   ts.vtopk.vfx  vd, fs1, rs2     insert a score and item id into a top-k list
//   ts.ldshape    rd, (rs1), rs2   load an item table entry and check its shape
//
// All of them use the custom-0 opcode. They add no registers or CSRs, so an
// operating system that saves the vector state needs no change.

// This does not depend on the vector unit being switched on in mstatus, because
// ts.ldshape uses only integer registers. The others also check Zve32f, which does.
function clause currentlyEnabled(Ext_Xtsearch) = hartSupports(Ext_Xtsearch) & hartSupports(Ext_Zve64x) & xlen == 64

// ****************************** ts.vfwbdot.vv *********************************
//
// For j in 0..7:  vd[8 * block + j] += sum over i < vl of vs1[i] * (vs2 + j)[i]
//
// Inputs are FP16 and accumulators are FP32. The upper two bits of the vs2 field
// name a group of eight registers (v0, v8, v16 or v24), one row in each. The low
// three bits are "block": which eight elements of vd accumulate the results.
//
// Rounding: the products are summed exactly, the sum is rounded once to FP32, and
// the result is added to the accumulator with a second rounding. Both round to
// nearest, ties to even, whatever frm holds. The order of the elements therefore
// never changes the result.
//
// Special values: a NaN element, infinity times zero, or products that include
// both infinities give the canonical NaN.

// Bits 28:26 select the element format. Only FP16 is defined; the rest are
// reserved for formats such as BF16, FP8 and int8.
mapping encdec_ts_format : ts_format <-> bits(3) = {
  TS_FP16 <-> 0b000
}

union clause instruction = TS_VFWBDOT : (ts_format, bits(5), vregidx, vregidx)

mapping clause encdec = TS_VFWBDOT(format, vs2_field, vs1, vd)
  <-> 0b000 @ encdec_ts_format(format) @ 0b1 @ vs2_field @ encdec_vreg(vs1) @ 0b010 @ encdec_vreg(vd) @ 0b0001011
  when currentlyEnabled(Ext_Xtsearch) & currentlyEnabled(Ext_Zve32f)

// A finite FP16 value as an integer multiple of 2^-24.
private function fp16_units(x : bits(16)) -> int = {
  let exponent    = unsigned(x[14 .. 10]);
  let significand = if exponent == 0 then unsigned(x[9 .. 0]) else 1024 + unsigned(x[9 .. 0]);
  let magnitude   = significand * 2 ^ (if exponent == 0 then 0 else exponent - 1);
  if x[15] == 0b1 then negate(magnitude) else magnitude
}

private function fp16_is_inf(x : bits(16)) -> bool = x[14 .. 0] == 0b11111 @ 0b0000000000
private function fp16_is_zero(x : bits(16)) -> bool = x[14 .. 0] == zeros()

// Rounds a multiple of 2^-48 to FP32, ties to even. Also says if it was inexact.
// The magnitude is below 2^92, so the result cannot overflow or be subnormal.
private function units_to_fp32(units : int) -> (bits(32), bool) = {
  if units == 0 then return (zeros(), false);
  let magnitude : bits(128) = to_bits_truncate(128, abs_int(units));
  var top_bit : range(0, 127) = 0;
  foreach (i from 0 to 127) {
    if magnitude[i] == 0b1 then top_bit = i
  };
  let aligned : bits(128) = magnitude << (127 - top_bit);
  let kept    : bits(24)  = aligned[127 .. 104];
  let dropped : bits(104) = aligned[103 .. 0];
  let half    : bits(104) = 0b1 @ zeros(103);
  let round_up = unsigned(dropped) > unsigned(half) | (dropped == half & kept[0] == 0b1);
  let rounded : bits(25)  = to_bits_truncate(25, unsigned(kept) + (if round_up then 1 else 0));
  // If rounding carried out, the fraction bits are zero and the exponent grows.
  let exponent = top_bit - 48 + 127 + (if rounded[24] == 0b1 then 1 else 0);
  let sign : bits(1) = if units < 0 then 0b1 else 0b0;
  (sign @ to_bits_truncate(8, exponent) @ rounded[22 .. 0], dropped != zeros())
}

// Registers needed to hold one block of sums: one when VLEN >= 256.
private function ts_block_emul_pow() -> range(0, 3) =
  if vlen >= 256 then 0 else if vlen == 128 then 1 else if vlen == 64 then 2 else 3

// What both dot products require of vtype, vstart, the block and the registers.
private function ts_dot_is_legal(rows_field : bits(5), vd : vregidx) -> bool =
  valid_vtype()
    & get_sew() == 16 & get_lmul_pow() == 0
    & unsigned(vstart) == 0
    // The block must lie inside vd.
    & (rows_field[2 .. 0] == 0b000 | 8 * unsigned(rows_field[2 .. 0]) * 32 < vlen)
    & valid_disjoint_reg_groups(Vregidx(rows_field[4 .. 3] @ 0b000), vd, 3, ts_block_emul_pow())

// One row, wherever it came from. A register holds at most 4,096 elements.
type ts_row = vector(4096, bits(16))

// Adds the dot products of the first row_len elements of row with the eight rows to vd.
private function ts_score_row(row : ts_row, row_len : range(0, 4096), rows_field : bits(5),
                              vd : vregidx) -> unit = {
  let vs2 : vregidx = Vregidx(rows_field[4 .. 3] @ 0b000);
  let first_acc : range(0, 56) = 8 * unsigned(rows_field[2 .. 0]);

  if row_len > 0 then {
    foreach (j from 0 to 7) {
      var sum         : int  = 0;      // of the finite products, in units of 2^-48
      var has_nan     : bool = false;
      var has_invalid : bool = false;
      var has_pos_inf : bool = false;
      var has_neg_inf : bool = false;

      foreach (i from 0 to (row_len - 1)) {
        let a : bits(16) = row[i];
        let b : bits(16) = read_single_element(16, i, vs2 + j);
        if f_is_SNaN(a) | f_is_SNaN(b) then has_invalid = true;
        if f_is_NaN(a) | f_is_NaN(b) then {
          has_nan = true
        } else if fp16_is_inf(a) | fp16_is_inf(b) then {
          if fp16_is_zero(a) | fp16_is_zero(b) then {
            has_nan = true;
            has_invalid = true
          } else if a[15] == b[15] then has_pos_inf = true
          else has_neg_inf = true
        } else {
          sum = sum + fp16_units(a) * fp16_units(b)
        }
      };

      let (total, inexact) : (bits(32), bool) =
        if has_nan then (canonical_NaN_S(), false)
        else if has_pos_inf & has_neg_inf then {
          has_invalid = true;
          (canonical_NaN_S(), false)
        }
        else if has_pos_inf then (0x7F800000, false)
        else if has_neg_inf then (0xFF800000, false)
        else units_to_fp32(sum);

      let nv : bits(1) = if has_invalid then 0b1 else 0b0;
      let nx : bits(1) = if inexact then 0b1 else 0b0;
      accrue_fflags(nv @ 0b000 @ nx);

      let acc_index = first_acc + j;
      let acc : bits(32) = read_single_element(32, acc_index, vd);
      write_single_element(32, acc_index, vd, fp_add(0b000, acc, total));
    }
  };
}

function clause execute TS_VFWBDOT(TS_FP16, vs2_field, vs1, vd) = {
  if not(ts_dot_is_legal(vs2_field, vd)) |
     not(valid_disjoint_reg_groups(vs1, vd, 0, ts_block_emul_pow()))
  then return Illegal_Instruction();

  let row_len = unsigned(vl);
  assert(row_len <= 4096);
  var row : ts_row = vector_init(zeros());
  if row_len > 0 then
    foreach (i from 0 to (row_len - 1)) { row[i] = read_single_element(16, i, vs1) };
  ts_score_row(row, row_len, vs2_field, vd);
  set_vstart(zeros());
  RETIRE_SUCCESS
}

mapping ts_format_mnemonic : ts_format <-> string = {
  TS_FP16 <-> "ts.vfwbdot.vv"
}

mapping clause assembly = TS_VFWBDOT(format, vs2_field, vs1, vd)
  <-> ts_format_mnemonic(format) ^ spc() ^ vreg_name(vd) ^ sep() ^ vreg_name(Vregidx(vs2_field)) ^ sep() ^ vreg_name(vs1)

// ******************************* ts.vlfwbdot ***********************************
//
// Load and score. Does the same as these three, but writes no register for the row:
//
//   vle16.v        row, (rs1)
//   add            rs1, rs1, rs2
//   ts.vfwbdot.vv  vd, vs2, row
//
// rs2 is the distance in bytes to the row that the next one will score. Both registers are
// read before rs1 is written. With vl = 0 nothing is loaded, but rs1 still steps. rs1 must
// not be x0. If a load traps, no register has changed, so the instruction can run again.
//
// Bits 31:30 select the element format, with 0 for FP16. Bits 29:27 are the block, and bits
// 26:25 the group of eight registers. Together they are the vs2 field of ts.vfwbdot.vv.

mapping encdec_ts_load_format : ts_format <-> bits(2) = {
  TS_FP16 <-> 0b00
}

union clause instruction = TS_VLFWBDOT : (ts_format, bits(3), bits(2), regidx, regidx, vregidx)

mapping clause encdec = TS_VLFWBDOT(format, block, group, rs2, rs1, vd)
  <-> encdec_ts_load_format(format) @ block : bits(3) @ group : bits(2) @ encdec_reg(rs2) @ encdec_reg(rs1) @ 0b011 @ encdec_vreg(vd) @ 0b0001011
  when currentlyEnabled(Ext_Xtsearch) & currentlyEnabled(Ext_Zve32f)

function clause execute TS_VLFWBDOT(TS_FP16, block, group, rs2, rs1, vd) = {
  assert(xlen == 64);
  if rs1 == zreg | not(ts_dot_is_legal(group @ block, vd)) then return Illegal_Instruction();

  let row_len = unsigned(vl);
  assert(row_len <= 4096);
  var row : ts_row = vector_init(zeros());
  if row_len > 0 then
    foreach (i from 0 to (row_len - 1)) {
      match vmem_read(rs1, to_bits(xlen, 2 * i), 2, Load(Vector), false, false, false) {
        Ok(data) => row[i] = data,
        Err(e)   => return e,
      }
    };
  ts_score_row(row, row_len, group @ block, vd);
  X(rs1) = X(rs1) + X(rs2);
  set_vstart(zeros());
  RETIRE_SUCCESS
}

mapping clause assembly = TS_VLFWBDOT(TS_FP16, block, group, rs2, rs1, vd)
  <-> "ts.vlfwbdot" ^ spc() ^ vreg_name(vd) ^ sep() ^ "(" ^ reg_name(rs1) ^ ")" ^ sep() ^ reg_name(rs2) ^ sep() ^ vreg_name(Vregidx(group : bits(2) @ block : bits(3)))

// ****************************** ts.vtopk.vfx **********************************
//
// vd holds the best vl results so far, best first, one per 64-bit element:
//
//   bits 63:32  the FP32 score, recoded so that signed integers sort like floats
//               (negative scores have bits 30:0 inverted; -0 becomes +0)
//   bits 31:0   bitwise NOT of the item id
//
// A plain signed 64-bit compare therefore ranks by score, and gives equal scores
// to the lower id, so results do not depend on the search order. An empty slot is
// the smallest 64-bit integer, which no score can produce.
//
// The instruction builds the entry for score fs1 and id rs2[31:0], puts it in its
// place, and drops the last entry. An entry that ranks below all vl entries, or a
// NaN score, leaves vd unchanged. No floating-point flags are set. SEW must be 64;
// any LMUL is allowed, so with VLEN = 1024 a list can hold up to 128 results.

union clause instruction = TS_VTOPK : (regidx, fregidx, vregidx)

mapping clause encdec = TS_VTOPK(rs2, fs1, vd)
  <-> 0b0000000 @ encdec_reg(rs2) @ encdec_freg(fs1) @ 0b000 @ encdec_vreg(vd) @ 0b0001011
  when currentlyEnabled(Ext_Xtsearch) & currentlyEnabled(Ext_Zve32f)

private function ts_sort_key(score : bits(32)) -> bits(32) =
  if      score == 0x80000000 then 0x00000000
  else if score[31] == 0b1    then score ^ 0x7FFFFFFF
  else score

function clause execute TS_VTOPK(rs2, fs1, vd) = {
  if not(valid_vtype()) then return Illegal_Instruction();
  let SEW      = get_sew();
  let LMUL_pow = get_lmul_pow();
  if SEW != 64 | unsigned(vstart) != 0 | not(valid_reg_group(vd, LMUL_pow))
  then return Illegal_Instruction();

  let score : bits(32) = F_S(fs1);
  let entry : bits(64) = ts_sort_key(score) @ not_vec(X(rs2)[31 .. 0]);
  let k = unsigned(vl);

  // This is defined for every input, but the list is only meaningful if it was
  // already in descending order.
  var above : bits(64) = zeros();   // old value of element i - 1
  var above_stays : bool = true;    // whether element i - 1 outranks the entry
  if k > 0 & not(f_is_NaN(score)) then {
    foreach (i from 0 to (k - 1)) {
      let old : bits(64) = read_single_element(64, i, vd);
      let stays = signed(old) >= signed(entry);
      if not(stays) then
        write_single_element(64, i, vd, if above_stays then entry else above);
      above = old;
      above_stays = stays;
    }
  };
  set_vstart(zeros());
  RETIRE_SUCCESS
}

mapping clause assembly = TS_VTOPK(rs2, fs1, vd)
  <-> "ts.vtopk.vfx" ^ spc() ^ vreg_name(vd) ^ sep() ^ freg_name(fs1) ^ sep() ^ reg_name(rs2)

// ******************************** ts.ldshape **********************************
//
// An item table entry is 16 bytes, little-endian:
//
//   offset 0   u64  address of the first row
//   offset 8   u32  number of rows
//   offset 12  u32  row width, in elements
//
// rd must be even and not x0. On success:
//
//   rd   = address of the first row
//   rd+1 = number of rows, if the width equals rs2[31:0] and rows < 2^31
//        = -1 otherwise, meaning "cannot be compared with this query"
//
// The two halves are loaded like two ld instructions, lower address first. If
// either one traps, neither destination register is written.

union clause instruction = TS_LDSHAPE : (regidx, regidx, regidx)

mapping clause encdec = TS_LDSHAPE(rs2, rs1, rd)
  <-> 0b0000000 @ encdec_reg(rs2) @ encdec_reg(rs1) @ 0b001 @ encdec_reg(rd) @ 0b0001011
  when currentlyEnabled(Ext_Xtsearch)

function clause execute TS_LDSHAPE(rs2, rs1, rd) = {
  assert(xlen == 64);
  let rd_bits : bits(5) = encdec_reg(rd);
  if rd == zreg | rd_bits[0] == 0b1 then return Illegal_Instruction();
  let rd_next : regidx = encdec_reg(rd_bits | 0b00001);
  let query_width : bits(32) = X(rs2)[31 .. 0];

  let address : bits(64) = match vmem_read(rs1, zeros(), 8, Load(Data), false, false, false) {
    Ok(data) => data,
    Err(e)   => return e,
  };
  let shape : bits(64) = match vmem_read(rs1, to_bits(xlen, 8), 8, Load(Data), false, false, false) {
    Ok(data) => data,
    Err(e)   => return e,
  };
  let rows  = shape[31 .. 0];
  let width = shape[63 .. 32];

  X(rd)      = address;
  X(rd_next) = if width == query_width & rows[31] == 0b0 then zero_extend(rows) else ones();
  RETIRE_SUCCESS
}

mapping clause assembly = TS_LDSHAPE(rs2, rs1, rd)
  <-> "ts.ldshape" ^ spc() ^ reg_name(rd) ^ sep() ^ "(" ^ reg_name(rs1) ^ ")" ^ sep() ^ reg_name(rs2)
