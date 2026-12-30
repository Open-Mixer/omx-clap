<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> -->
The control thread: woken by work, never by a clock
===================================================

Status: RULED (owner 2026-12-03, accepted as written), for plugin-hostd#377 item 4. The owner's rule is settled:
nothing polls (real-time, tokenless supervision, 2026-12-02). This page is how omx-clap-host meets that rule.

What runs today
---------------

omx-clap-host's main thread is the control thread. It is plugin-hostd-protocol's `socket_run`: a `select` on the
command socket with a timeout of `IDLE_INTERVAL_MS` (`METER_READ_INTERVAL_MS`, omx-dsp's `hostReadHz`, 50 Hz). Each
timeout runs `effects_idle()`, which walks every live instance. The walk runs whether or not there is anything to do,
in every worker, a worker holding nothing included.

Measured on omx (Pentium Gold 8505, Fedora 45, governor powersave), plugin-hostd 0.23.11 and omx-clap-host 0.38.0, 48
kHz and 128 frames. The run is `bench/worker-profile.sh` of plugin-hostd, and `perf record -g -t <control thread>` plus
`perf stat` of its tracepoints for 10 s each, in a privileged container:

| worker | control thread CPU, µs/block | its wake-ups/block | instructions/block | the worker's data loop, µs/block |
|---|---|---|---|---|
| bare (no plugin) | 4.1 | 0.135 | 405 | 13.1 |
| strip96 chain (64 members run, 32 refused) | 12.6 | 0.136 | 37 665 | 145.6 |

The strip96 control thread made 422 `pselect6` calls in 10 s (42 a second), 430 switches, 14 hrtimer expiries and 1
wake-up from another thread. Where its time goes (perf, the thread's samples, children included):

- 59 % the `pselect6` call itself: arming and expiring the timeout, `sock_poll` and `tcp_poll`, scheduling out and
  back in (`ktime_get_ts64`, `timerqueue_linked_add`, the FPU state restored on return).
- 21 % `effects_idle`, of which 9 % is `pool_late_note` calling `omx_clap_host_thread_pool()`. That call runs on every
  tick even when no thread pool runs.
- The rest is `socket_run`'s loop, `clock_gettime` and the `snprintf` of lines nobody reads.

So the tick costs every worker 0.135 wake-ups a block and about 4 µs a block when it holds nothing. That is the
"1.15 wake-ups/block" of a bare worker in the #377 profile, less its data loop's 1.0. The cost grows with the
instances the worker walks.

What the tick serves
--------------------

Every item below is now found by looking. Under this ruling each becomes an event, or a deadline that exists only
while its work does.

| what | set by | becomes |
|---|---|---|
| a command | the controller | the socket, as now |
| `request_callback`, `request_restart`, a params or note-ports rescan, voice info, tail, latency changed, a log line | the plugin, from any thread, the audio thread included | a wake |
| param events the plugin emitted (`param_events_take`) | the audio thread | a wake on each push: one load while a wake waits, so the reader never misses an event it raced |
| an ABI clobber record, a thread pool late count | the audio thread | a wake when it is first recorded |
| xruns, a buffer size, a latency or port change | JACK's callbacks (not real-time) | a wake |
| CLAP timers (`timer-support`) | the plugin registers them | a deadline: the earliest timer's due time |
| CLAP fds (`posix-fd-support`) | the plugin registers them | the fds join the control loop's poll set |
| monitored outputs and held meters (`monitor_output`, meters at `hostReadHz`) | a controller asks for them | a deadline of 1/`hostReadHz` only while one is monitored |
| the global client's retire or open (`carrier_idle`, `GLOBAL_AFTER_MS`) | the controller's connection, the first instance and the last one's remove | a deadline only while one is pending |
| queued writes no cycle took (`queued_writes_tick`) | the controller's sets on an instance that does not run | a deadline only while the queue holds one |
| the xruns line's one-a-second limit | `xrun_report_due` | a deadline only while a count waits |
| the links of a chain with ports for each member (`rack_tick`) | JACK's link callback | a deadline two cycles after the last link, only while one is not read |
| the anchor of a transport that plays (`transport_idle`) | `transport 1` | a deadline hours away, only while it plays |
| the end of the client a waiting host keeps (`kept_check`) | JACK's shutdown callback | a wake |
| LV2 presets made ahead of a load (`presets_idle`) | an LV2 plugin's `add` | a deadline 20 ms after the last command, only until 32 of its presets are made or none is left |
| a plugin window (`window_idle`) | `show_external_ui` | the window's fd or deadline, only while one is shown |

The wake from the audio thread. omx-dsp's `omx-dsp-rt-gate` (`tables/classes.tbl`) puts `sem_post` in the class `wake`:
an atomic increment, and a futex wake only when a waiter sleeps. That class is green in a real-time root. So the
audio thread posts one semaphore, and only on the step that makes work: a flag `wake_pending`, exchanged from 0 to 1.
A semaphore cannot join a `poll`, so a waker thread blocks in `sem_wait`, writes the control loop's `eventfd`, and
blocks again. It is a thread that runs only when there is work. The other threads may write the `eventfd` directly.

The loop. plugin-hostd-protocol's `socket_run` takes, beside `socket_set_idle_cb`, a wake descriptor and a function
that returns the next deadline in milliseconds, -1 for none. It polls the command socket, the wake descriptor and the
plugin fds with that timeout, and runs the idle callback when any of them is ready or the deadline passes. A host that
sets neither keeps today's interval, so mod-host-protocol's other hosts do not change.

What proves it
--------------

- Red first: an idle worker, holding instances with nothing monitored, no timer and no fd, makes no periodic wake-up
  of its control thread in 10 s (schedstat's timeslices of the main thread: 0 against today's 430). A command, a
  `request_callback` from the audio thread, a plugin timer and a monitored output each still reach the controller,
  each at the moment it happens.
- `bench/worker-profile.sh` (plugin-hostd), the zyn set and strip96 at 48, 96 and 192 kHz: wake-ups per block before
  and after, 0 xruns.
- `make test-rt-gate`: the wake from the audio thread judged green as `wake`. Its sabotage, a `write` to the
  `eventfd` from `process`, judged red.

The cheap part, before any of it: `pool_late_note` asks the thread pool only while one runs. That is 9 % of the tick
measured above.

What was built
--------------

`src/control_wake.c` (libomx-clap, symbols `OMX_CLAP_CORE_0.40`) is the wake: `omx_clap_host_wake_fd` makes the
eventfd, the epoll set holding it and every descriptor a plugin registers, the semaphore and the waker thread;
`omx_clap_host_wake` is the post; `omx_clap_host_wake_take` opens each tick: it clears the flag, reads the eventfd empty
and looks at the flag again. The write of a wake that falls between the first two is read away while its flag stays up,
and with nothing after it every later wake would find the flag up and return; found up again, the flag gets its write
back. `make test-wake-orders` makes the six orders of a wake and a take by hand. `effects_next_due_ms` (omx-clap-host) is
the deadline function, `socket_set_wake` (plugin-hostd-protocol) the loop that waits on both. One change from the table
above: a parameter event wakes on each push, not only on the ring's empty-to-non-empty step. That step is read with the
reader's index, which the control thread may move between the producer's read and its store, and a wake missed there
leaves the event in the ring until the next one; the pending flag makes every push after the first a load.

`monitor_output_off` is answered `resp -902` by omx-clap-host, before this change and after: `src/main.c` registers it
under `HOST_DISPATCH_HAS_MONITOR_OUTPUT_OFF`, which no plugin-hostd-protocol defines. A monitor still ends with the
connection that set it, and its deadline with it.

Measured
--------

`make test-control-wake` on omx, in the b400 bench image (Fedora 45, PipeWire's JACK, a private graph), the host's main
thread's schedstat around each window:

| | the 50 Hz tick (base) | woken by work |
|---|---|---|
| three instances, nothing monitored, 10 s | 495 wake-ups, 28.52 ms on a CPU | 0 wake-ups, 0.00 ms |
| one output monitored, 2 s | 100 | 99 |
| its connection ended, 3 s | 150 | 0 |
| a parameter event of the audio thread to the feedback socket | 19.398 ms | 0.178 ms |

`make test-control-wake-sabotage`: the push's wake gone, the event never arrives; the monitored output's deadline gone,
0 wake-ups monitored; the interval of old, 148 wake-ups in 3 s idle; the take gone, the loop spins (2993 ms on a CPU in
3 s). `make test-rt-gate-wake-sabotage`: the post made an eventfd write, read red as RT-IO from `param_out_push`.
