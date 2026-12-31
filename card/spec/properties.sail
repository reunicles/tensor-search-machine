// SPDX-License-Identifier: BSD-2-Clause
// Rules that must hold for every state and every command. card/spec/check.sh proves them.
$include "card.sail"

function starts(c : card, cmd : command) -> bool =
  not_bool(c.busy) & start_command(c, cmd).busy

// The side of a copy that is a card address never leaves the card's memory.
$property
function copy_stays_in_card_memory(c : card, cmd : command) -> bool =
  not_bool(starts(c, cmd)) | cmd.op != 0x0001 | cmd.bytes == 0x0000000000000000
  | ((has(cmd.flags, TARGET_IS_PCIE)
      | unsigned(cmd.target) + unsigned(cmd.bytes) <= unsigned(c.memory_size))
   & (has(cmd.flags, SOURCE_IS_PCIE)
      | unsigned(cmd.source) + unsigned(cmd.bytes) <= unsigned(c.memory_size)))

$property
function nothing_starts_before_ready(c : card, cmd : command) -> bool =
  is_ready(c) | not_bool(starts(c, cmd))

$property
function one_command_at_a_time(c : card, cmd : command) -> bool =
  not_bool(c.busy) | (not_bool(can_start(c)) & start_command(c, cmd).head == c.head)

// After a failure nothing runs until the driver clears the error, whatever else it writes.
$property
function an_error_stops_the_queue(c : card, cmd : command, on : bool, tail : bits(32)) -> bool = {
  let failed = finish_command(c, cmd, E_pcie_read);
  not_bool(c.busy)
  | (failed.head == c.head & not_bool(can_start(write_tail(write_enable(failed, on), tail))))
}

// If the driver changes nothing, clearing the error runs the same command again.
$property
function the_queue_resumes_at_the_failed_command(c : card, cmd : command) -> bool = {
  let again = clear_error(finish_command(c, cmd, E_pcie_read));
  not_bool(c.busy & c.enable & is_ready(c) & c.head != c.tail)
  | (can_start(again) & slot(again) == slot(c))
}

// Dropping a command is always reported, and never when nothing was running.
$property
function a_unit_reset_is_reported(c : card) -> bool =
  if c.busy then reset_units(c).error == 0x05 & not_bool(reset_units(c).busy)
  else reset_units(c).error == c.error

$property
function a_failed_start_never_becomes_ready(c : card, worked : bool) -> bool =
  c.stage != FAILED | not_bool(is_ready(start_up_step(c, worked)))

// Once a segment has passed its check, every entry of its two tables is in card memory.
$property
function segment_tables_stay_in_card_memory(c : card, items : bits(64), ids : bits(64),
                                            count : bits(32), first_id : bits(32),
                                            i : bits(32)) -> bool =
  check_segment(c, items, ids, count, first_id) != E_none | unsigned(i) >= unsigned(count)
  | (unsigned(items) + unsigned(i) * 16 + 16 <= unsigned(c.memory_size)
     & (ids == 0x0000000000000000
        | unsigned(ids) + unsigned(i) * 8 + 8 <= unsigned(c.memory_size)))

// first_id + i, with the 32 bits that the hardware has, is never the number of an earlier item.
$property
function item_numbers_never_wrap(c : card, items : bits(64), ids : bits(64), count : bits(32),
                                 first_id : bits(32), i : bits(32)) -> bool =
  check_segment(c, items, ids, count, first_id) != E_none | unsigned(i) >= unsigned(count)
  | unsigned(first_id + i) == unsigned(first_id) + unsigned(i)

// The sizes that the driver reads are the ones that the card keeps to.
$property
function a_search_fits_the_card(c : card, cmd : command) -> bool =
  not_bool(starts(c, cmd)) | cmd.op != 0x0002
  | (unsigned(cmd.k) <= unsigned(c.max_k) & unsigned(cmd.bytes) <= unsigned(c.max_row))
