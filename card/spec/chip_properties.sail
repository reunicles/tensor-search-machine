// SPDX-License-Identifier: BSD-2-Clause
// Rules about the chip's inner blocks that must hold for every state. card/spec/check.sh proves
// them.
$include "chip.sail"

function same_for_the_driver(a : card, b : card) -> bool =
  a.busy == b.busy & a.error == b.error & a.head == b.head & a.tail == b.tail
  & a.interrupt == b.interrupt & a.enable == b.enable & a.stage == b.stage

// The firmware claims a command before it checks it. The driver cannot tell: when the firmware
// has started or refused the command, the card looks as card.sail says.
$property
function starting_matches_the_drivers_spec(q : inner_queue, cmd : command) -> bool =
  q.function_reset
  | same_for_the_driver(firmware_starts(q, cmd, true).c, start_command(q.c, cmd))

$property
function a_failed_fetch_matches_the_drivers_spec(q : inner_queue, cmd : command) -> bool =
  q.function_reset
  | same_for_the_driver(firmware_starts(q, cmd, false).c, fetch_failed(q.c))

$property
function finishing_matches_the_drivers_spec(q : inner_queue, cmd : command, e : error) -> bool = {
  let was_signal = decode_operation(cmd.op) == Some(SIGNAL);
  same_for_the_driver(finish(q, error_number(e), was_signal).c, finish_command(q.c, cmd, e))
}

$property
function a_unit_reset_matches_the_drivers_spec(q : inner_queue) -> bool = {
  let asked = ask_for_reset(q);
  same_for_the_driver(if asked.reset_units & asked.c.busy
                      then finish(asked, error_number(E_unit_reset), false).c else asked.c,
                      reset_units(q.c))
  | (not_bool(q.c.busy) & q.reset_units)
}

// After a PCIe reset the driver may fill the queue again at once. Still nothing starts until the
// firmware has confirmed the reset, and the end of the old command does not reach the driver.
$property
function a_pcie_reset_ends_the_command(q : inner_queue, e : bits(8), signal : bool,
                                       tail : bits(32)) -> bool = {
  let after = pcie_reset(q);
  let filled = { after with c = write_tail(write_enable(after.c, true), tail) };
  not_bool(may_claim(filled)) & same_for_the_driver(finish(filled, e, signal).c, filled.c)
}

// Nothing but a core or the debugger writes a register.
$property
function engines_never_touch_registers(address : bits(64)) -> bool =
  not_bool(may_reach(DMA_ENGINE, address) | may_reach(STREAMER_WRITES, address))
  | unsigned(address) >= SRAM_BASE

function engine_is_sound(e : engine) -> bool =
  unsigned(e.waiting) <= ENGINE_ROOM & (e.running | e.waiting == 0x00) & e.status != 0x01

$property
function an_engine_never_takes_too_many(e : engine) -> bool =
  not_bool(engine_is_sound(e)) | engine_is_sound(go(e))

$property
function an_engine_stays_sound(e : engine, result : bits(8)) -> bool =
  not_bool(engine_is_sound(e)) | result == 0x01 | engine_is_sound(copy_over(e, result))

// Copies that worked are counted, and an error drops all that wait.
$property
function an_error_stops_an_engine(e : engine, result : bits(8)) -> bool = {
  let after = copy_over(e, result);
  not_bool(e.running) | result == 0x00 | result == 0x01
  | (not_bool(after.running) & after.waiting == 0x00 & read_status(after) == result
     & after.finished == e.finished)
}

// The firmware sleeps, clears what it saw, and looks again. Nothing that happens meanwhile is
// lost.
$property
function no_event_is_lost(pending : bits(12), set : bits(12), clear : bits(12)) -> bool =
  (next_pending(pending, set, clear) & set) == set

$property
function a_search_that_ended_never_looks_running(error_code : bits(8)) -> bool =
  unit_done(error_code) != UNIT_WORKS

// A firmware that hangs cannot come back by itself.
$property
function a_hung_firmware_is_replaced(mode : bits(2)) -> bool =
  first_choice(mode, false, true) != MAIN

// Whatever happens after the reset, the ring keeps what it had, until the firmware turns the
// recorder on again.
$property
function a_crash_does_not_erase_the_trace(r : recorder, kind : reset_kind) -> bool = {
  let after = recorder_after_reset(r, kind);
  kind == POWER
  | (record_event(after).position == after.position
     & after.position == (if r.record then r.position + 0x00000001 else r.position))
}
