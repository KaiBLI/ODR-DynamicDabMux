# Session notes: dynamic reconfiguration, 2026-12-06

## Review of the brief

These notes follow a review of `odr-dabmux-dynamic-services-brief.md` against this repo.

- **Version.** The repo is at v5.5.1 (`ce22f5b Prepare v5.5.1`), not v5.1.0 as the brief says. The
  touch points it lists still exist.
- **FIG placement.** FIG 0/0 already goes first in FIB0 with FIG 0/7 second, in both carousels
  (`FIGCarousel.cpp`, `FIGCarouselPriority.cpp`). No carousel changes are needed.
- **No "next" configuration existed.** FIG 0/0 always sent `Change = 0`, and every MCI FIG sent
  `CN = 0`.
- **Start addresses are packed at startup.** `prepare_data_inputs()` in `DabMultiplexer.cpp` packs
  sub-channels in config order. Resizing one moves every sub-channel after it. Fixed pool slots would
  need explicit start addresses.
- **ZMQ input crash risk.** `ZmqBase::readFrame` throws `"Inconsistent ZMQ sizes"` if buffered
  frames don't match the sub-channel size. A runtime resize must therefore clear the input buffer.
- **Encoder frame-size gap.** The encoder starts at the full bitrate before the switch. Until the
  switch, its frames don't match the placeholder size and are rejected, so the changed service is
  silent for a short time.

### Design gap: fixed slots free no capacity

If each dynamic service has its own slot sized for its largest bitrate, the pool equals the sum of the
slots. The CU reserved are then the same as today. Capacity is only freed if dynamic services share
pool space:

- **Option A:** share slots between services whose schedules never overlap. ODCC would check this when
  it generates the config, using `schedule.py`.
- **Option B:** hand out pool space at runtime, with admission control.

Option A is simpler. Either way the placeholders, about 4 CU each, sit outside the shared space. **Not
decided:** wait for the hardware test results.

## Decision

The EasyDABv2 vendor is in Ukraine and can't be reached. Instead of building separate ETI record and
splice tools, we changed ODR-DabMux itself and will find out how the EasyDABv2 behaves on a test
frequency.

## What was built

The work is on branch `dynamic-reconfig-experiment`, uncommitted and **not compiled yet**: there was no
compiler on the Windows dev box and the Docker daemon wasn't running. The usage and test procedure are
in `dynamic-reconfig-experiment.md`.

| File | Change |
| --- | --- |
| `src/DabMultiplexer.{h,cpp}` | Remote-control parameters `reconfig_stage`, `reconfig_clear`, `reconfig_apply` and `reconfig_state` on module `mux`. `process_reconfig()` runs at the start of `mux_frame()`: it schedules the switch on a 5-CIF boundary, then at the switch frame applies the changes, repacks the start addresses and increments the FIG 0/7 count. The 864 CU check is made when a change is staged. |
| `src/MuxElements.h` | `reconfig_announcement_t` (switch frame, change flags, snapshot of the next sub-channels) and `dabEnsemble::reconfig_announcement`. |
| `src/fig/FIG0_0.cpp` | Change flags and the Occurrence change byte (7-byte FIG) during the run-up. |
| `src/fig/FIG0_1.{h,cpp}` | During the run-up, a second pass in each cycle sends the next organisation with C/N = 1. |
| `src/fig/FIG0_7.{h,cpp}` | During the run-up, alternates between current and next (C/N = 1, Count + 1). |
| `src/input/Zmq.cpp` | `setBitrate` drops the buffer and prebuffers again when the bitrate changes. |

Implementation notes:

- The FIGs check only whether an announcement exists; they don't compare frame numbers.
  `FIGRuntimeInformation::currentFrame` is an `unsigned long`, only 32 bits on 32-bit ARM. The mux
  clears the announcement at the switch frame, before the FIGs are written.
- `reconfig_announcement_t` is at namespace scope. A nested struct inside `std::optional` can fail to
  compile on some GCC versions.
- The modes are `splice` (no signalling: test 2 in the brief) and `announce[:lead[:flags]]` (test 3).
  The default lead is 240 CIFs and the default change flags are 1; the brief suggests 3.
- Only EEP protection is accepted.

## Next steps

1. Build on the mux host: `./bootstrap.sh && ./configure && make`. Fix any compile errors.
2. On a test frequency, run a `splice` shrink then grow of one service, restarting its encoder at
   the new bitrate. Record:
   - whether the EasyDABv2 keeps sync or resets;
   - how long any outage lasts, and whether it hits every service or only the changed one;
   - how the receivers behave.
3. Repeat with `announce` and compare.
4. The brief's decision rule: if the EasyDABv2 resets the whole ensemble, stop and keep the current
   approach (input disabled, CU kept).
5. If the tests pass, choose between option A and option B above, then build the pool, the dynamic
   remote-control parameters and the ODCC integration.

## Update, 2026-12-07

A re-review found no blocking bugs and led to two changes:

- **The switch is now on a 20-CIF boundary, not 5.** The ZMQ output sends 4 ETI frames per message,
  and a Mode I transmission frame is 4 CIFs. A switch on a 5-CIF boundary usually fell partway through
  one, which would confound the EasyDABv2 test. The announce lead limit is now 1 to 230 CIFs (230 + 19
  of rounding < 250), and the default lead is 220.
- **The doc now warns against change flags 2 and 3.** They announce a service-organisation change, but
  no FIG 0/2 with C/N = 1 is sent. Use 1 for the tests.

Minor points not changed: `reconfig_stage` doesn't check MPEG bitrates (it accepts any multiple of 8);
the next-organisation pass of FIG 0/1 ignores the watermark ordering; `reconfig_state` reads the
current frame without the lock (harmless, like the existing `frames` parameter).

### MPEG Layer II (old DAB) support, 2026-12-07

All 124 sub-channels in the `huskynet-deployment` configs are `type audio` (MPEG Layer II) over ZMQ,
with UEP protection. The build only staged EEP, so a resize would also have switched the service to
EEP, and the original couldn't be restored without restarting the mux. Changes:

- `reconfig_stage` accepts `<sub>:<bitrate>:UEP:<1-5>` for MPEG sub-channels, using the same table
  lookup as startup, and refuses a pair with no UEP profile.
- For MPEG sub-channels it also refuses bitrates Layer II doesn't have.
- The doc's test example is now 128 → 64 kbps at UEP 3 and back.

## Update, 2026-12-07 (later): built, tested, merged

### Swapping builds on the mux host

The mux runs under ODCC as `/usr/bin/odr-dabmux` (the Debian package). The root-level `swap-dabmux.sh`
swaps it for this fork:

- `sudo ./swap-dabmux.sh experimental` builds this checkout into `/opt/odr-dabmux-dyn` (the first time)
  and points `/usr/bin/odr-dabmux` at it, using the same dpkg diversion as ODCC's own script. `stock`
  undoes it, `install` rebuilds after a `git pull`, and `status` shows which build each mux runs.
- Nothing is restarted unless `--restart` is given. Restart the test ensemble from ODCC instead.
- The fork has no git tags, so the build prints `fatal: No names found` many times and `--version` is
  empty. Both are harmless.

### What was added

- **Hidden services** (`dd992c2`): `set srv_<key> hidden 1|0`. A hidden service is left out of FIG 0/2
  and the rest of its service information, and of the FIG 0/7 service count. Its sub-channel and CU stay.
  Config key `hidden true` starts it hidden.
- **Hidden secondary components** (`8e811f2`): `set comp_<key> hidden 1|0`. The component is dropped
  from its service's FIG 0/2 entry and the component FIGs. A primary component can't be hidden: hide the
  service.
- Both are applied on a 20-CIF boundary and add one to the FIG 0/7 count. The ODCC side (the scheduler
  sending these) is being done in the ODCC workspace.

### Results

- The branch compiled first time on the mux host and runs under ODCC.
- The EasyDABv2 does not reset the whole ensemble on a reconfiguration. By the brief's decision rule,
  the fork goes ahead.
- Hiding services and secondary components works on a real radio.

### Merged into master

`master` on the fork was fast-forwarded to `dynamic-reconfig-experiment` (`d45212d`) and pushed. The two
branches were identical at that point. Where we left off:

- **`swap-dabmux.sh` still expects the branch `dynamic-reconfig-experiment`** (`BRANCH=` near the top).
  Building from master prints "the checkout is on 'master'". The warning is harmless, but change
  `BRANCH` to `master` if the mux host moves to master.
- **Moving the mux host to master:** `git checkout master && git pull` in the checkout. The code is the
  same, so no rebuild is needed.
- **Upstream syncs are now real merges.** Master has diverged from upstream ODR-DabMux, so each "Sync
  fork" or `git merge upstream/master` makes a merge commit. Upstream changes to the FIG files or
  `DabMultiplexer.cpp` may conflict with this work and need resolving by hand.

### Next steps

1. Decide whether to keep working on `dynamic-reconfig-experiment` or on master, and set `BRANCH` in
   `swap-dabmux.sh` to match.
2. Record the remaining test details: `splice` compared with `announce`, any gap on the changed service,
   and which receivers followed the change.
3. Choose between option A (shared slots for services whose schedules never overlap) and option B
   (pool space handed out at runtime), then build the CU pool.
