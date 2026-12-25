#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of a value stated after a restore (lv2/core/lv2_instance.c, "A value stated after a restore"): each arm breaks one guard in a copy of the sources
# and lv2_clap_test's restate section goes red on the check that names it (lv2_section_sabotage.sh).
#
# RESTATE_SABOTAGE_JOBS: make's parallel jobs in each copy (default 4)
# RESTATE_SABOTAGE_ARMS: arms run at once (default the number of processors)
set -u
section=restate
guarded="a value stated after a restore"
jobs=${RESTATE_SABOTAGE_JOBS:-4}
parallel=${RESTATE_SABOTAGE_ARMS:-$(nproc 2>/dev/null || echo 4)}
# shellcheck source=tests/lv2_section_sabotage.sh
. "$(dirname "$0")/lv2_section_sabotage.sh"

host=src/clap_host.c
core=lv2/core/lv2_instance.c

# 0. nothing broken: the copy builds and its restate section is green
arm control - '' -

# 1. a restore marks nothing: the value goes to the port it already is on, as it did
arm no-mark "$core" '/^static void restate_mark/,/^}/s/if (in->plugin->controls\[k\].kind == LV2_CONTROL_INPUT/if (0/' 'blocks after a chunk preset: 0.15 stated again'

# 2. the port holds the value itself for the run too: the plugin sees nothing move
arm no-move "$core" '/^static void restate_set/,/^}/s/in->controls\[k\] = .*/in->controls[k] = value;/' 'first block after a preset: 0.15 stated again'

# 3. a value the port does not hold is moved as well
arm always-move "$core" '/^static void restate_set/,/^}/s/!in->ran_known || value == in->ran\[k\]/1/' 'a value that moves the port is on it as it is'

# 4. a new handle is taken for one that has run
arm new-handle "$core" '/^static void restate_set/,/^}/s/!in->ran_known || //' 'first block of a new instance'

# 5. the port stays beside the value
arm stays "$core" '/^void lv2_instance_run_end/,/^}/s/in->controls\[k\] = in->want\[k\];/(void)0;/' 'from the next block the port holds'

# 6. a restore beside run() marks nothing
arm live "$core" '/^int lv2_instance_state_restore_live/,/^}/s/^    restate_mark(in);$//' 'after a restore beside run'

# 7. a value stated between the load and the activate that applies it is dropped by the activate
arm late "$core" '/^void lv2_instance_control_set/,/^}/s/atomic_store_explicit(&in->late.*/(void)0;/' 'between the load and its activate outlives'

# 8. a load keeps the values stated before it
arm late-kept "$core" '/^int lv2_instance_state_load/,/^}/s/^    late_forget(in);$//' 'stated before a load does not outlive it'

# 9. a switch moves above zero
arm switch-on "$core" 's/up = value > 0.0f;/up = 1;/' 'a switch stated off again reads off'

# 10. a step moves toward zero
arm step-down "$core" 's/up = value >= 0.0f;/up = 0;/' 'a step stated again reads the same step'

# 11. a load leaves the queue as it is: the next cycle puts an older value over what it loaded
arm queue-load "$host" '/^static int state_load_begin/,/^}/s/^    omx_clap_host_param_deliver(in);$//' 'queued before the load is not put over it'

# 12. a restart drops the queue
arm queue-restart "$host" '/^int omx_clap_host_restart/,/^}/s/^    omx_clap_host_param_deliver(in);$//' 'queued after the load outlives the restart'

verdicts
