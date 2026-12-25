#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of a note held over a state (lv2/core/lv2_instance.c, state_settle): each arm breaks one guard in a copy of
# the sources and lv2_clap_test's held section goes red on the check that names it (lv2_section_sabotage.sh).
#
# HELD_SABOTAGE_JOBS: make's parallel jobs in each copy (default 4)
# HELD_SABOTAGE_ARMS: arms run at once (default the number of processors)
set -u
section=held
guarded="a note held over a state"
jobs=${HELD_SABOTAGE_JOBS:-4}
parallel=${HELD_SABOTAGE_ARMS:-$(nproc 2>/dev/null || echo 4)}
# shellcheck source=tests/lv2_section_sabotage.sh
. "$(dirname "$0")/lv2_section_sabotage.sh"

clap=lv2/clap/lv2_clap.c
core=lv2/core/lv2_instance.c

# 0. nothing broken: the copy builds and its held section is green
arm control - '' -

# 1. an active plugin takes its state through a restart, as it did
arm restarts "$core" '/^int lv2_instance_state_take/,/^}/s/rc = in->lv2_active \&\& state_settle(in) != 0 ? 1 : 0;/rc = in->lv2_active ? 1 : 0;/' 'neither deactivated nor activated'

# 2. blocks are let in while the state is applied
arm settle-open "$core" '/^static int state_settle/,/^}/s/^    atomic_store(&in->run_ready, 0);$/    (void)0;/' 'is not run and none of its ports is connected'

# 3. the block under way is not waited for
arm settle-wait "$core" '/^static int state_settle/,/^}/s/while (atomic_load(&in->in_run))/while (0)/' 'a load waits for the block under way'

# 4. the worker goes on beside restore()
arm settle-worker "$core" '/^static int state_settle/,/^}/{s/^    worker_stop(in);$/    (void)0;/;s/^    worker_drain(in);$/    (void)0;/;s/worker_start(in) != 0/0/}' 'no function of the plugin runs beside its restore'

# 5. what the worker still owes is dropped, or comes after the state
arm settle-drain "$core" '/^static int state_settle/,/^}/s/^    worker_drain(in);$/    (void)0;/' 'what the worker owed was answered before it'

# 6. the plugin is not asked what its properties are now
arm settle-ask "$core" '/^static int state_settle/,/^}/s/^        patch_ask_all(in);$/        (void)0;/' 'the property reads what the state set'

# 7. nor when its state came beside run()
arm safe-ask "$core" '/^int lv2_instance_state_restore_live/,/^}/s/^    patch_ask_all(in);$/    (void)0;/' 'the property reads what the state set beside run'

# 8. the host is not told of a worker that did not start again
arm settle-worker-gone "$core" '/^int lv2_instance_state_take/,/^}/s/state_settle(in) != 0 ? 1 : 0;/state_settle(in) != 0 ? 0 : 0;/' 'asks for one restart'

# 9. a reset does not wait for the state
arm reset-lock "$core" '/^int lv2_instance_reset/,/^}/s/^    pthread_mutex_\(un\)\{0,1\}lock(&in->activate_lock);$/    (void)0;/' 'a reset waits for the state'

# 10. a block is let in whatever run_ready says
arm block-in "$core" '/^int lv2_instance_block_enter/,/^}/s/if (!atomic_load(&in->run_ready))/if (0)/' 'is not run and none of its ports is connected'

# 11. a value held out is not written by the next block
arm kept "$core" '/^void lv2_instance_control_hold/,/^}/s/^    in->kept_any = 1;$/    (void)0;/' 'the next block plays what the silent ones brought'

# 12. nor read meanwhile
arm shown "$core" '/^void lv2_instance_control_hold/,/^}/s/^    atomic_store_explicit(&in->shown.*$/    (void)0;/' 'a value flushed meanwhile reads as stated'

# 13. and it outlives the load after it
arm kept-forgotten "$core" '/^static void late_forget/,/^}/s/^        atomic_store_explicit(&in->kept.*$/        (void)0;/' 'does not outlive the third'

# 14. a flush writes the ports of a plugin that takes a state
arm flush "$clap" '/^static void params_flush/,/^}/s/apply_events(s, in, s->active \&\& !entered);/apply_events(s, in, 0);/' 'the next block plays what the silent ones brought'

# 15. a pass-through plugin's audio stops with it
arm passes "$clap" '/^static void process_held_out/,/^}/s/^        passthrough_copy(s, process);$/        (void)0;/' 'the audio passes, bit for bit'

# 16. the MIDI of a block held out is lost
arm midi "$clap" '/^static void process_held_out/,/^}/s/^        midi_in_events(s, process->in_events);$/        (void)0;/' "the first note's off was brought too"

verdicts
