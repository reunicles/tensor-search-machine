// SPDX-License-Identifier: BSD-2-Clause
//
// What the card does with its registers and commands: start-up, the command queue and
// errors. Proposed. The instructions are in sail/, and the layouts come from the SystemRDL
// files through layout.sail. Speed is not described here.
//
// Every rule is a function from the old state to the new one, so that the same rules can
// run in the simulated card, be proved with an SMT solver, and check the RTL.
default Order dec
$include <prelude.sail>
$include <option.sail>
$include <generic_equality.sail>
$include "layout.sail"

overload operator - = {sub_bits}

// ---- State ----

// The start-up stages, in order. PCIe comes before memory because the server does not wait.
enum stage = { RESET, FIRMWARE_LOADED, PCIE_UP, MEMORY_UP, READY, FAILED }

struct card = {
  stage : stage,
  enable : bool,            // control.enable
  busy : bool,              // status.busy: one command is running
  error : bits(8),          // status.error_code; 0 means status.error is clear
  head : bits(32),          // ring_head, counts up and wraps at 2^32
  tail : bits(32),          // ring_tail, the same
  log2_entries : bits(5),   // ring_size
  interrupt_enable : bool,  // interrupt.enable
  interrupt : bool,         // the card has raised an interrupt
  memory_size : bits(64),
  max_k : bits(16),
  max_row : bits(32),       // in bytes
  progress : bits(32),      // grows while a search works, and wraps at 2^32
}

function after_reset(memory_size : bits(64), max_k : bits(16), max_row : bits(32)) -> card = struct {
  stage = RESET, enable = false, busy = false, error = 0x00, head = 0x00000000,
  tail = 0x00000000, log2_entries = 0b00000, interrupt_enable = false, interrupt = false,
  memory_size = memory_size, max_k = max_k, max_row = max_row, progress = 0x00000000,
}

// A PCIe function reset clears the registers and drops the running command. The card stays
// ready, and its memory keeps its contents.
function function_reset(c : card) -> card =
  { after_reset(c.memory_size, c.max_k, c.max_row) with stage = c.stage }

// ---- Start-up ----

function next_stage(s : stage, worked : bool) -> stage =
  if not_bool(worked) then FAILED
  else match s {
    RESET => FIRMWARE_LOADED,
    FIRMWARE_LOADED => PCIE_UP,
    PCIE_UP => MEMORY_UP,
    MEMORY_UP => READY,
    READY => READY,
    FAILED => FAILED,
  }

function start_up_step(c : card, worked : bool) -> card =
  if c.stage == FAILED | c.stage == READY then c
  else { c with stage = next_stage(c.stage, worked) }

function is_ready(c : card) -> bool = c.stage == READY

function read_memory_size(c : card) -> bits(64) =
  if is_ready(c) then c.memory_size else 0x0000000000000000

// ---- Checking a command, before it touches any memory ----

// Integers do not wrap, so a range that runs past the end of the address space is caught.
function in_card_memory(c : card, address : bits(64), bytes : int) -> bool =
  unsigned(address) + bytes <= unsigned(c.memory_size)

function has(flags : bits(16), flag : bits(16)) -> bool = (flags & flag) != 0x0000

function check_copy(c : card, cmd : command) -> error =
  if (cmd.flags & not_vec(TARGET_IS_PCIE | SOURCE_IS_PCIE)) != 0x0000 then E_bad_command
  else if cmd.bytes == 0x0000000000000000 then E_none
  else if (has(cmd.flags, SOURCE_IS_PCIE) | in_card_memory(c, cmd.source, unsigned(cmd.bytes)))
        & (has(cmd.flags, TARGET_IS_PCIE) | in_card_memory(c, cmd.target, unsigned(cmd.bytes)))
  then E_none else E_bad_card_address

// The lists that the command points to directly. What those lists point to is checked by
// check_segment, check_filter and check_item while the search runs.
function check_search(c : card, cmd : command) -> error =
  if cmd.flags != 0x0000 | cmd.k == 0x00000000 | unsigned(cmd.k) > unsigned(c.max_k)
   | cmd.bytes == 0x0000000000000000 | cmd.bytes[0 .. 0] == 0b1
   | unsigned(cmd.bytes) > unsigned(c.max_row) then E_bad_command
  else if cmd.query_count == 0x00000000 then E_none
  else if in_card_memory(c, cmd.query_rows, unsigned(cmd.query_count) * 4)
        & in_card_memory(c, cmd.target, unsigned(cmd.query_count) * unsigned(cmd.k) * 12)
        & in_card_memory(c, cmd.segments, unsigned(cmd.segment_count) * 24)
  then E_none else E_bad_card_address

function check_command(c : card, cmd : command) -> error = match decode_operation(cmd.op) {
  Some(COPY) => check_copy(c, cmd),
  Some(SEARCH) => check_search(c, cmd),
  Some(SIGNAL) => if cmd.flags == 0x0000 then E_none else E_bad_command,
  None() => E_bad_command,
}

// ---- While a search runs ----

// The item table and the id table of a segment, checked whole when the search reaches the
// segment. ids is 0 if the caller has no ids of its own. The items' numbers may not wrap.
function check_segment(c : card, items : bits(64), ids : bits(64), count : bits(32),
                       first_id : bits(32)) -> error =
  if unsigned(first_id) + unsigned(count) > 4294967296 then E_bad_command
  else if in_card_memory(c, items, unsigned(count) * 16)
   & (ids == 0x0000000000000000 | in_card_memory(c, ids, unsigned(count) * 8))
  then E_none else E_bad_card_address

// The filter bits are read as 32-bit words, each one checked when an item needs it. allowed
// is 0 if there is no filter.
function check_filter(c : card, allowed : bits(64), number : bits(32)) -> error =
  if allowed == 0x0000000000000000 then E_none
  else {
    let word = unsigned(allowed) + unsigned(number[31 .. 5]) * 4;
    if word + 4 <= unsigned(c.memory_size) then E_none else E_bad_card_address
  }

// A search unit reports that it scored a tile, or a piece of a large item.
function add_progress(c : card, steps : bits(32)) -> card =
  if c.busy then { c with progress = c.progress + steps } else c

enum item_action = { SCORE, SKIP, BAD_ADDRESS }

// An item without rows, or with another row width than the query, is skipped before its
// address is looked at.
function check_item(c : card, row_bytes : bits(64), address : bits(64), rows : bits(32),
                    width : bits(32)) -> item_action =
  if rows == 0x00000000 | unsigned(width) * 2 != unsigned(row_bytes) then SKIP
  else if in_card_memory(c, address, unsigned(rows) * unsigned(width) * 2) then SCORE
  else BAD_ADDRESS

// ---- The queue ----

function waiting(c : card) -> bits(32) = c.tail - c.head

// The driver never lets more commands wait than the ring holds.
function ring_size(c : card) -> bits(33) =
  sail_shiftleft(sail_zero_extend(0b1, 33), unsigned(c.log2_entries))
function tail_is_legal(c : card) -> bool = unsigned(waiting(c)) <= unsigned(ring_size(c))

// The ring entry that holds the next command.
function slot(c : card) -> bits(32) =
  c.head & truncate(ring_size(c) - sail_zero_extend(0b1, 33), 32)

function can_start(c : card) -> bool =
  is_ready(c) & c.enable & c.error == 0x00 & not_bool(c.busy) & c.head != c.tail

// The head stays on the command that failed, so the driver can tell which one it was.
function stop(c : card, e : error) -> card =
  { c with busy = false, error = error_number(e), interrupt = c.interrupt | c.interrupt_enable }

// Nobody answered when the card fetched the next command.
function fetch_failed(c : card) -> card = if can_start(c) then stop(c, E_pcie_read) else c

// A command starts only after the one before it has finished. The card reads the ring entry
// at this moment: the driver may have rewritten it since an earlier fetch.
function start_command(c : card, cmd : command) -> card =
  if not_bool(can_start(c)) then c
  else match check_command(c, cmd) {
    E_none => { c with busy = true },
    e => stop(c, e),
  }

// The command has finished: a COPY when all its writes are confirmed.
function finish_command(c : card, cmd : command, result : error) -> card =
  if not_bool(c.busy) then c
  else match result {
    E_none => { c with busy = false, head = c.head + 0x00000001,
                interrupt = c.interrupt
                          | (c.interrupt_enable & decode_operation(cmd.op) == Some(SIGNAL)) },
    e => stop(c, e),
  }

// ---- What the driver can write ----

// Turning the queue off lets the running command finish, and changes neither head nor tail.
function write_enable(c : card, value : bool) -> card = { c with enable = value }

function write_tail(c : card, value : bits(32)) -> card = { c with tail = value }

// Clearing the error starts the queue again at the head, so the driver first replaces the
// command that failed.
function clear_error(c : card) -> card = { c with error = 0x00 }

// The running command is dropped and fails. With nothing running this does nothing.
function reset_units(c : card) -> card = if c.busy then stop(c, E_unit_reset) else c
