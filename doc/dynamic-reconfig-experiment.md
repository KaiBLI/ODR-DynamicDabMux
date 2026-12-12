# Experimental dynamic reconfiguration

Branch `dynamic-reconfig-experiment`. This build lets you resize sub-channels at runtime through the
remote control, so you can see how the EasyDABv2 and the receivers handle a reconfiguration. It is the
test bed for the brief in `odr-dabmux-dynamic-services-brief.md`, not the pool design. It can also
hide a service, or a secondary component, from the ensemble's service list while it is off air, or
drop it, which also frees its sub-channel's CU.

## Results so far (2026-12-07)

- The branch builds and runs on the mux host, under ODCC, swapped in with `swap-dabmux.sh`.
- A sub-channel reconfiguration does not reset the whole ensemble on the EasyDABv2. By the brief's
  decision rule, the fork is worth pursuing.
- Hiding a service and hiding a secondary component both work on a real radio: it drops them from its
  list, and lists them again when they are shown.

## What it does

- Stage one or more sub-channel changes (bitrate and protection), then apply them in one of two ways:
  - `splice`: switch at the next 20-CIF boundary with no FIC signalling. This is test 2 of the brief.
  - `announce`: switch 5.3 to 5.7 s ahead (220 CIFs by default, plus rounding) with EN 300 401 signalling. This is test 3:
    - FIG 0/0 change flags plus Occurrence change;
    - FIG 0/1 for the next organisation with C/N = 1, after the current one in each cycle;
    - FIG 0/7 alternating current and next (Count + 1) during the run-up, if FIG 0/7 is enabled.
- The switch is always on a CIF count that is a multiple of 20. That is a multiple of 5 for the DAB+
  superframe, and of 4 so that it falls at the start of a Mode I transmission frame and of a ZMQ output
  message (4 ETI frames). A fault seen on the EasyDABv2 then can't be caused by a switch partway
  through a transmission frame.
- At the switch frame the mux repacks the start addresses in config order. Resizing a sub-channel
  therefore moves every sub-channel after it. Put the test sub-channel last to test a resize alone, or
  in the middle to test a resize plus moves.
- The FIG 0/7 count goes up by one at each switch, if `reconfig-counter` is set.
- A ZMQ input whose bitrate changes drops its buffer and prebuffers again at the new size. Frames from the
  encoder that don't match the current size are rejected, with a "verify bitrate" error in the log.

The changes are applied in the frame loop only, never on the remote-control thread.

Protection can be EEP (A or B) for any sub-channel, or UEP for MPEG Layer II audio sub-channels (`type
audio`). Only some bitrate and UEP level pairs exist (EN 300 401 table 8; for example 56 kbps has no
level 1). Staging refuses a pair that doesn't exist. At startup, by contrast, the mux silently falls back
to EEP for such a pair. For MPEG sub-channels, staging also refuses bitrates that Layer II doesn't have:
the valid ones are 32 to 384 kbps at 48 kHz, and 8 to 160 kbps at 24 kHz. Changing a UEP service to EEP
is allowed but changes two things at once, and some older receivers may not decode MPEG audio under EEP.

With MPEG audio, each 24 ms frame fills one CIF and carries its own header, so receivers should pick up
the stream at the first real frame after the switch. While the encoder still runs at the old bitrate,
expect about 40 "verify bitrate" errors per second in the log, against about 8 for DAB+.

## Remote control (module `mux`)

```
set mux reconfig_stage <subchannel>:<bitrate>:<EEP_A|EEP_B>:<1-4>
set mux reconfig_stage <subchannel>:<bitrate>:UEP:<1-5>
get mux reconfig_stage
set mux reconfig_clear 1
set mux reconfig_apply splice
set mux reconfig_apply announce[:<lead CIFs 1-230>[:<change flags 1-3>]]
get mux reconfig_state
```

`<subchannel>` is the sub-channel's key in the config, for example `sub_radio5`. Staging replies
`fail` when the result would exceed 864 CU, or when a reconfiguration is already pending.

The lead is rounded up to the next 20-CIF boundary, which can add up to 19 CIFs. The limit of 230
keeps the switch less than 250 CIFs ahead, so the 8-bit Occurrence change in FIG 0/0 is unambiguous.

The change flags default to 1 (sub-channel organisation only), and 1 is the right value for these
tests. The brief suggests 3, but flag 2 (and 3, which includes it) announces a change to the service
organisation. This build sends no next service organisation (no FIG 0/2 with C/N = 1), so a strict
receiver may wait for it or misbehave. Use 2 or 3 only to see how receivers react to that.

## Hiding a service

A service can be removed from the ensemble's service list while it is off air, and put back later:

```
set <service> hidden 1
set <service> hidden 0
get <service> hidden
```

`<service>` is the service's key in the config's `services` block, for example `srv_radio5`. It is the
service's own remote-control module, the same one that takes `label` and `pty`.

- A hidden service is left out of FIG 0/2, so receivers drop it from their service list. It also gets
  no label (FIG 1/1, 1/5, 2/1, 2/5), no component labels (FIG 1/4, 2/4), and no FIG 0/3, 0/5, 0/8, 0/13,
  0/17 or 0/18. It is not counted in the FIG 0/7 service count.
- Its sub-channel stays: same FIG 0/1 entry, same CU, still in the ETI frame. Disable its input as well
  (`set sub_radio5 enable 0`), as ODCC's scheduler already does, so it carries silence rather than audio
  nobody can select. Hiding frees no CU on its own: shrink the sub-channel with `reconfig_stage` for that.
- The change is applied at the next 20-CIF boundary (at most 480 ms later). `get` returns the applied
  state, so it can show the old value for that long, or longer while a change is held back (see below).
  `get mux reconfig_state` shows the last change applied.
- Each change increments the FIG 0/7 count, if `reconfig-counter` is set. Receivers that watch the
  count know to rescan the service list. There is no FIG 0/0 advance signalling for a hide on its own.
- While an `announce` reconfiguration is pending, visibility changes wait for its switch frame and are
  applied together with it: one count increment.
- To start a service hidden, put `hidden true` in its block in the `services` section of the config.
  Use this for a service that is off air when the mux starts, so it doesn't appear for the few seconds
  before the scheduler hides it.

The service's FIG 0/6 linkage, FIG 0/9 ECC and FIG 0/24 other-ensemble entries are still sent while it
is hidden. They point to a service the receiver no longer lists, which receivers should ignore.

## Hiding a secondary component

A secondary component (a service's second or later component, with its own label, like BBC Radio 4's
Daily Service) can be hidden on its own while its service stays listed:

```
set <component> hidden 1
set <component> hidden 0
get <component> hidden
```

`<component>` is the component's key in the config's `components` block. ODCC writes it as
`comp_<key>`, and the sub-channel as `sub_<key>`, with the same `<key>`.

- The component is dropped from its service's FIG 0/2 entry, which then lists one component fewer. It
  also gets no label (FIG 1/4, 2/4) and no FIG 0/3, 0/5, 0/8 or 0/13. The service, its primary component
  and its label are unchanged, and the FIG 0/7 service count stays the same.
- A primary component (the first component of a service in the config) can't be hidden: `set` replies
  `fail`, and `hidden true` in its config block stops the mux at startup. FIG 0/2 marks the first
  component it lists as primary, so hiding the primary would promote a secondary one. Hide the service
  instead.
- Timing, FIG 0/7 count, sub-channel and input are as for a service: next 20-CIF boundary, one count
  increment per change, sub-channel and CU kept, so disable its input as well.
- `hidden true` in the component's block in the `components` section starts it hidden.
- Hiding a service hides all its components, whatever their own `hidden` setting. Each component's own
  setting applies again when the service is shown.

### Testing with a radio

1. Tune to the test ensemble and let the radio list the secondary component.
2. `set comp_<key> hidden 1` and `set sub_<key> enable 0`. Note whether the component goes from the
   radio's list on its own, and how long that takes. Check that the primary service plays on without a
   gap. Also test it with the radio playing the secondary component.
3. `set comp_<key> hidden 0` and `set sub_<key> enable 1`. Note whether the component comes back on its
   own.

### Testing with a radio

1. Tune the radio to the test ensemble and let it build its service list.
2. `set srv_radio5 hidden 1` (and `set sub_radio5 enable 0`). Note whether the radio drops the service
   on its own, how long that takes, and whether it needs a rescan. If it was playing the service, note
   what it does.
3. `set srv_radio5 hidden 0` (and `set sub_radio5 enable 1`). Note whether the service comes back on its
   own, and how long that takes.
4. Repeat with `reconfig-counter` unset (no FIG 0/7) to see whether the radio relies on the count.

The log line `Reconfiguration: services at frame ...` gives the frame and the CIF count of each change.

## Dropping a service or secondary component

Hiding frees no CU. Dropping does: the service or component is hidden and its sub-channel is taken
out of the ensemble, so its CU become free for other services.

```
set <service> dropped 1
set <service> dropped 0
set <component> dropped 1
set <component> dropped 0
get <service> dropped
get <component> dropped
```

The modules are the same as for `hidden`: `srv_<key>` for a service, `comp_<key>` for a component.

Rules, checked when the request arrives (`set` replies `fail` with the reason):

1. A service with no secondary components can be dropped.
2. A service can't be dropped while one of its secondary components is not dropped. Drop the
   secondary components first. A secondary that is only hidden still counts as on air.
3. A secondary component can be dropped. Restoring it fails while its service is dropped: restore the
   service first.
4. A primary component can't be dropped on its own: drop the service.
5. Restoring fails if the sub-channel doesn't fit in the free CU (864 CU in all, counting staged and
   pending `reconfig_stage` changes).
6. A request that changes nothing (`dropped 1` on a service already dropped) always replies `ok`, so
   the scheduler can send it again every cycle.
7. While an `announce` reconfiguration is pending, other drop and restore requests reply `fail`.
   Retry after its switch.

What happens:

- At the next 20-CIF boundary the service or component is hidden (see above), and its sub-channel
  leaves FIG 0/1, 0/14 and 0/19 and the ETI frame. A sub-channel shared by several components goes only
  when all of them are dropped.
- The sub-channels that remain are repacked in config order, so those after it move down. On restore
  they move back up. This is a splice: no FIG 0/0 signalling. The FIG 0/7 count goes up by one.
- If drops are requested before an `announce` is scheduled, the announced next organisation (FIG 0/1
  with C/N = 1) already leaves their sub-channels out, and they are dropped at its switch.
- The input of a dropped sub-channel is still read every frame and the data thrown away, as a disabled
  input is today. It doesn't need to be reset on restore.
- `get ... dropped` returns the applied state, so it can lag the request by up to 480 ms. A dropped
  service or component reads `hidden 1`. On restore it goes back to its own `hidden` setting.
- `get mux reconfig_state` and the log show `... dropped`, `... restored`, `sub_x removed`,
  `sub_x added` and the CU used.

### Overbooking

The 864 CU limit counts only sub-channels that aren't dropped, at startup, on restore and when a
change is staged. A config can therefore hold more sub-channels than fit at once, if enough of them
start dropped. Put `dropped true` in a service's block in `services`, or in a secondary component's
block in `components`. A dropped service must have all its secondary components dropped too, or the
mux stops at startup. The startup log shows the CU used, how many sub-channels are dropped, and the
CU they would need if none were.

ODCC's capacity check would then become: at every moment of the schedule, the services on air fit in
864 CU.

### Suggested scheduler sequence

- Off air: `set sub_<key> enable 0`, stop the encoder, then drop: secondary components first, then the
  service.
- On air: restore the service first, then its secondary components. Wait until `get ... dropped` reads
  0, then start the encoder and `set sub_<key> enable 1`.

### Testing

1. Drop a secondary component, then its service. Check that the other services play through,
   including those whose sub-channels move down. Watch FIG 0/1 and the ETI STC in etisnoop.
2. Restore them in reverse order and check the services come back.
3. Check that the rules refuse: drop a service whose secondary is on air, restore a secondary whose
   service is dropped, restore something that doesn't fit.
4. Start the mux with a config over 864 CU in total but under 864 CU with the dropped services left out.

## Running a test

1. Build and install on the mux host with `swap-dabmux.sh` (see the top of that script):
   `sudo ./swap-dabmux.sh experimental` the first time, `sudo ./swap-dabmux.sh install` after a
   `git pull`. Then restart the test ensemble from ODCC.
2. Start the mux with `remotecontrol.telnetport` set, and the encoder of the test service at its normal
   bitrate. Watch with etisnoop on the ETI stream, plus consumer radios and welle.io or dablin.
3. Shrink, then grow, the test service. For an MPEG Layer II service at 128 kbps, UEP level 3 (the
   usual `type audio` and `protection 3` in our configs):
   ```
   set mux reconfig_stage sub_radio5:64:UEP:3
   set mux reconfig_apply splice
   ```
   then restart its encoder at 64 kbps. To grow it back, stage `sub_radio5:128:UEP:3`, apply, and
   restart the encoder at 128 kbps. Keeping UEP at the same level means only the size changes.
   For a DAB+ service, use EEP, for example `sub_radio5:32:EEP_A:3`.
4. Repeat with `announce` in place of `splice`. Restart the encoder at the new bitrate when
   `reconfig_state` shows the switch has happened (or just before; early frames are rejected).

Note for each run:

- Does the EasyDABv2 keep sync, or reset? How long is the outage, and is it every service or only the
  changed one?
- Do the unchanged services play through on each receiver, and those that moved?
- Do the receivers follow the change (splice compared with announce)?
- The log lines `Reconfiguration: ... scheduled` and `... switched` give the frame and CIF count to match
  against etisnoop.
