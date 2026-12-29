// SPDX-License-Identifier: BSD-2-Clause
//
// What the chip's inner blocks do, as its firmware sees them: the command queue from the
// inside, the copy engines, the hand-over to the search units, events, the watchdog and who may
// reach which address. The registers are in card/chip.rdl. The driver's view of the same queue
// is card.sail, and chip_properties.sail proves that the two fit together.
$include "card.sail"
$include "map.sail"

// ---- The command queue, from the inside ----

struct inner_queue = {
  c : card,                 // what the driver sees
  reset_units : bool,       // events.reset_units
  function_reset : bool,    // events.function_reset
}

// Reading claim. The hardware marks the card busy before the firmware has seen the command.
function may_claim(q : inner_queue) -> bool = can_start(q.c) & not_bool(q.function_reset)

function claim(q : inner_queue) -> inner_queue =
  if may_claim(q) then { q with c = { q.c with busy = true }, reset_units = false } else q

// Writing finish. After a PCIe reset no command runs any more, so this does nothing.
function finish(q : inner_queue, error_code : bits(8), was_signal : bool) -> inner_queue =
  if not_bool(q.c.busy) then q
  else if error_code == 0x00 then
    { q with reset_units = false,
             c = { q.c with busy = false, head = q.c.head + 0x00000001,
                            interrupt = q.c.interrupt | (q.c.interrupt_enable & was_signal) } }
  else
    { q with reset_units = false,
             c = { q.c with busy = false, error = error_code,
                            interrupt = q.c.interrupt | q.c.interrupt_enable } }

// The driver writes reset_units. The firmware stops the engines first and then writes finish, so
// that nothing of the old command is written after the driver has seen the error.
function ask_for_reset(q : inner_queue) -> inner_queue =
  if q.c.busy then { q with reset_units = true } else q

function pcie_reset(q : inner_queue) -> inner_queue =
  { q with c = function_reset(q.c), reset_units = false, function_reset = true }

// Writing 1 to events.function_reset.
function confirm_pcie_reset(q : inner_queue) -> inner_queue = { q with function_reset = false }

// How the firmware runs one command: claim it, fetch it, check it with check_command, do the
// work and finish. fetched is false if nobody answered.
function firmware_starts(q : inner_queue, cmd : command, fetched : bool) -> inner_queue = {
  let claimed = claim(q);
  if not_bool(may_claim(q)) then q
  else if not_bool(fetched) then finish(claimed, error_number(E_pcie_read), false)
  else {
    let e = check_command(q.c, cmd);
    if e == E_none then claimed else finish(claimed, error_number(e), false)
  }
}

// ---- Who may reach what ----

// MAIN_CORE is core 0 and UNIT_CORE the core of a search unit. HOST is anything on the other side of
// PCIe. Its two windows end at the card registers and at DRAM, whatever address it uses.
enum master = { MAIN_CORE, UNIT_CORE, DEBUGGER, DMA_ENGINE, STREAMER_READS, STREAMER_WRITES, HOST }

function may_reach(who : master, address : bits(64)) -> bool = {
  let r = region_of(address);
  match who {
    HOST => r == AT_card_registers | r == AT_dram,
    DMA_ENGINE => r == AT_sram | r == AT_dram,
    STREAMER_READS => r == AT_dram,
    STREAMER_WRITES => r == AT_sram,
    DEBUGGER => r != NOWHERE,
    _ => r != NOWHERE & r != AT_debug,
  }
}

// A streamer writes only into the SRAM of its own unit.
function streamer_may_write(unit_number : int, address : bits(64)) -> bool = {
  let at = unsigned(address) - SRAM_BASE;
  unit_number * SRAM_BYTES <= at & at < (unit_number + 1) * SRAM_BYTES
}

// ---- A copy engine ----

struct engine = {
  running : bool,
  waiting : bits(8),        // copies behind the running one
  status : bits(8),         // status, while nothing runs
  overrun : bool,           // go was written without room
  finished : bits(32),
}

function idle_engine() -> engine =
  struct { running = false, waiting = 0x00, status = 0x00, overrun = false, finished = 0x00000000 }

function room(e : engine) -> int = ENGINE_ROOM - unsigned(e.waiting)

function read_status(e : engine) -> bits(8) = if e.running then 0x01 else e.status

// Writing go. The first go after an error or a pause clears the old status.
function go(e : engine) -> engine =
  if not_bool(e.running) then { e with running = true, status = 0x00, overrun = false }
  else if unsigned(e.waiting) < ENGINE_ROOM then { e with waiting = e.waiting + 0x01 }
  else { e with overrun = true }

// The running copy is over: all its writes have landed. result is ok or an error of
// engine_status_e.
function copy_over(e : engine, result : bits(8)) -> engine =
  if not_bool(e.running) then e
  else if result != 0x00 then { e with running = false, waiting = 0x00, status = result }
  else {
    let counted = { e with finished = e.finished + 0x00000001 };
    if e.waiting != 0x00 then { counted with waiting = e.waiting - 0x01 }
    else { counted with running = false, status = if e.overrun then 0x05 else 0x00 }
  }

// ---- Handing a search to a unit ----

// done of one unit: 0 from go on while it works, then 1 plus the error code.
let UNIT_WORKS : bits(9) = 0b000000000
function unit_done(error_code : bits(8)) -> bits(9) =
  sail_zero_extend(error_code, 9) + 0b000000001
let UNIT_AFTER_RESET : bits(9) = 0b000000001

// ---- Events ----

// A source that sets a bit wins over the firmware clearing it.
function next_pending(pending : bits(12), set : bits(12), clear : bits(12)) -> bits(12) =
  (pending & not_vec(clear)) | set

function wakes(pending : bits(12), enable : bits(12)) -> bool = (pending & enable) != 0x000

// ---- Start-up and the watchdog ----

enum reset_kind = { POWER, SLOT, WATCHDOG, BY_FIRMWARE, BY_DEBUGGER, HEAT }

function kept_by_reset(kind : reset_kind, scratch : bits(32)) -> bits(32) =
  if kind == POWER then 0x00000000 else scratch

// One millisecond passes. left is what the watchdog still has, and 0 means that it is off.
// Returns what is left, and whether the chip resets now.
function watchdog_step(left : bits(16), held : bool) -> (bits(16), bool) =
  if left == 0x0000 | held then (left, false)
  else (left - 0x0001, left == 0x0001)

// ---- The trace recorder ----

struct recorder = {
  record : bool,            // control.record
  position : bits(32),      // entries since power came on
}

// One entry. An event that needs a clock entry before it is two of them.
function record_event(r : recorder) -> recorder =
  if r.record then { r with position = r.position + 0x00000001 } else r

// The last entry says which reset it was. A PCIe function reset is only an event.
function recorder_after_reset(r : recorder, kind : reset_kind) -> recorder =
  if kind == POWER then struct { record = true, position = 0x00000000 }
  else { record_event(r) with record = false }

// Which program the boot ROM tries first. mode is GPIO 1 and 0. A firmware that hung is not
// tried again, the backup takes its place.
enum program = { MAIN, BACKUP, MONITOR, WAIT_FOR_DEBUGGER }

function first_choice(mode : bits(2), asked_for_monitor : bool, after_watchdog : bool) -> program =
  if asked_for_monitor then MONITOR
  else if mode == 0b01 then WAIT_FOR_DEBUGGER
  else if mode == 0b10 | after_watchdog then BACKUP
  else MAIN

function next_choice(p : program, was_good : bool) -> program =
  if was_good then p
  else match p { MAIN => BACKUP, _ => WAIT_FOR_DEBUGGER }
