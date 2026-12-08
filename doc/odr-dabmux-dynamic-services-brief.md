# Brief: forking ODR-DabMux for dynamic services

Give this to Claude at the start of the fork work. Full study:
https://claude.ai/artifact/Mj1AYkK1wBkE8e9afR4Lh6 (written 2026-12-06).

## Goal

Free the capacity units (CU) of off-air services. Reserve a CU pool for dynamic services. Each
dynamic service stays listed while it is off air, on a small placeholder subchannel, and grows into
its pool slot when the remote control puts it on air. Static services never move.

## Setup

- ODR-DabMux v5.1.0. Its ETI ZMQ output feeds EasyDABv2 hardware modulators directly; ODR-DabMod is
  not used.
- The EasyDABv2 does convolutional encoding and time interleaving, and its firmware can't be changed.
  Annex D timing (the 15-CIF rules) is therefore the modulator's job, and a question for its vendor.
- ODCC (this repo) generates `dabmux-<id>.conf` from `project.json` (`odcc_mux_sync.py`, which
  restarts the mux on change). Encoders run under supervisor as `odcc-audioenc-radioN`. PAD is in
  `/home/odr/pad/radioN/`.

## What ODCC does today (branch `scheduled-secondary-components`)

- Secondary components: a service can be a second component of a primary service, with its own
  label (FIG 1/4), subchannel, encoder and PAD. Component order sets SCIdS. Model: BBC Radio 4
  Daily Service. The label never changes off air.
- On-air hours per service: 24/7, or slots by weekday, every N weeks, with optional dates
  (`app/core/schedule.py`).
- `app/scripts/odcc_scheduler.py` runs every 5 s. Off air, it disables the input
  (`set sub_radioN enable 0`) and then stops the encoder. On air, it starts the encoder and then
  enables the input. It uses the telnet remote control (`app/core/dabmux_rc.py`).
- Capacity (`app/core/capacity.py`) reports CU on air, off air and the peak on air. Off-air CU stay
  allocated: this is the limitation the fork removes.

## Verified ODR-DabMux facts

- The management port is a ZMQ REP socket on localhost and is read-only (info, config, values,
  output_values, getptree).
- Telnet remote control on localhost:
  - Banner ends with `**********\n`, then the prompt `> `. Lines are split on spaces.
  - `set` replies `ok`. `get` replies with the bare value, with no newline.
- ZMQ remote control: frames `[set, mod, param, val]` reply `[ok]`, or `[fail, msg]` on error.
- Settable at runtime:
  - service label (`label,short`), pty, ptysd;
  - component label;
  - `localtimeoffset`;
  - ZMQ input `enable` (0/1; `get` returns true/false), buffer, prebuffering and encryption;
  - announcement active, start_in and stop_in.
- The remote-control module name of a ZMQ input is its subchannel's config key.
- ZMQ inputs always start enabled: there is no config key to change that. A disabled input drops
  its data and sends zero-filled frames.
- There is no runtime add, remove or resize of services, components or subchannels.
  `reconfig-counter` is set only in the config file.

## EN 300 401 V2.1.1 requirements (clause, page)

| Requirement | Clause (page) |
| --- | --- |
| FIG 0/0: change flags = 11, occurrence change = the low part of the switch CIF count (0–249). CIF count is mod 5000 (high part mod 20, low part mod 250). | 6.4.1, pp.52–53 |
| Signal about 6 s ahead (shorter is permissible). A configuration stays at least 6 s (250 CIFs). | 6.4.1, pp.52–53 |
| During the run-up, send the next MCI with C/N = next (FIG 0/1, 0/2, 0/3, 0/4, 0/7, 0/8, 0/13, 0/14) in two consecutive 96 ms periods. The current MCI need only be sent once. | 6.4.1, 6.4.2 (p.53) |
| FIG 0/7: Count mod 1024, +1 per reconfiguration; Services = number of services. FIG 0/0 is the first FIG of the first FIB, FIG 0/7 the second, in the same FIB. | 6.4.2 |
| Switch on an audio superframe boundary: DAB+ every 5 CIFs, 24 kHz MP2 every 2. | 6.5, pp.53–54 |
| A FIG 0/2 stream audio component carries a SubChId, so a listed service needs a subchannel. Zero CU is impossible. | 6.3.1, p.45 |
| SI for a new service may be sent before the switch. | 6.5 |
| Interleaving spans 16 CIFs (Annex D). A new subchannel is encoded from r0. A removed one stops at r0−15 but keeps its CU until r0. An increase applies from r0; a decrease happens at r0−15. | Annex D, pp.121–122 |

## Proposed design

- A config block reserves N CU after the static subchannels. The startup check is static + pool ≤ 864 CU.
- Dynamic services are off air by default. Each has a fixed slot in the pool, sized for its largest
  bitrate. Its placeholder subchannel sits at the start of the slot: for example 8 kbps EEP 4-A,
  about 4 CU (check this against the EN 300 401 size tables).
- Proposed remote-control parameters on the subchannel:
  - `dyn_bitrate`, `dyn_protection` stage the on-air format;
  - `dyn_onair 1|0` requests a switch on a superframe boundary about 6 s ahead;
  - `get dyn_state` returns off, pending-on, on or pending-off, plus the switch CIF;
  - the pool module answers `get free`.
- Admission control:
  - reply `fail` if the staged size exceeds the slot, or if a reconfiguration is already pending;
  - queue requests and apply them only in the frame loop, never on the remote-control thread.
- ODCC's scheduler then sends `dyn_onair` in place of `enable`. Encoder order stays as today.

## Likely source touch points (confirm against the forked commit)

- `src/ConfigParser.cpp`: parse the pool, the dynamic flag, slot size and placeholder.
- `src/MuxElements.{h,cpp}`: a current and a next size and protection per subchannel, plus the switch CIF.
- `src/DabMultiplexer.cpp`: the frame loop. Pick r0, swap next to current at r0, and build the ETI MST from the current configuration.
- `src/fig/FIG0_0.cpp`: change flags and occurrence change.
- `src/fig/FIG0_7.cpp`: the count and the FIG position.
- `src/fig/FIG0_1.cpp`, `src/fig/FIG0_2.cpp` and the other MCI FIGs: send the next configuration with C/N = next.
- `src/fig/FIGCarousel.cpp`: prioritise the MCI FIGs during the run-up.
- `src/RemoteControl.cpp` and the subchannel's remote-control parameters.
- `src/ManagementServer.cpp`: report pool state.
- The ZMQ ETI output framing; read EN 300 799 for the FC, STC and MST fields.

## Test plan (before and during the fork)

Run on a test frequency or into a dummy load.

1. **Restart test.** Stock mux, one subchannel resized, then restart. Gives the baseline recovery time
   of the EasyDABv2 and of the radios.
2. **Unannounced splice.** Use a pyzmq tool to record ETI from config A and config B, then replay
   them over ZMQ cut on a superframe boundary. Pass: the modulator keeps sync and unchanged services
   play through.
3. **Announced change.** Do the same with FIG 0/0, next MCI and FIG 0/7 about 6 s ahead. Pass: radios
   follow and unchanged services have no gap.

Observe with consumer radios, welle.io or dablin on an SDR, and etisnoop on the ETI stream.

## Open questions

- EasyDABv2 behaviour on a reconfiguration:
  - Does it keep sync when the MST changes, or reset?
  - Does it apply Annex D, or does it act on FIG 0/0 or only on the STC?
  - If it resets, how long is the outage, and does it hit every subchannel or only the changed ones?
  - Is there a firmware version or setting that changes this?
- Does a placeholder with its input disabled show as "off air" or as silence on the target radios?
- Should ODCC's capacity view show the pool as one block, or each slot?

Decision rule: if test 2 shows the modulator resets the whole ensemble, don't fork. Keep the
current approach (input disabled, CU kept).

Result (2026-12-07): the EasyDABv2 does not reset the whole ensemble on a reconfiguration, so the fork
goes ahead. Results and the remote-control commands are in `dynamic-reconfig-experiment.md`.
