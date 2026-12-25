#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of the no-copy LV2 adapter (docs/fast-path.md, item 1): each arm breaks one guard in a copy of the sources
# and lv2_clap_test's direct section goes red on the check that names it (lv2_section_sabotage.sh).
#
# DIRECT_SABOTAGE_JOBS: make's parallel jobs in each copy (default 4)
# DIRECT_SABOTAGE_ARMS: arms run at once (default the number of processors)
set -u
section=direct
guarded="the no-copy adapter"
jobs=${DIRECT_SABOTAGE_JOBS:-4}
parallel=${DIRECT_SABOTAGE_ARMS:-$(nproc 2>/dev/null || echo 4)}
# shellcheck source=tests/lv2_section_sabotage.sh
. "$(dirname "$0")/lv2_section_sabotage.sh"

clap=lv2/clap/lv2_clap.c
core=lv2/core/lv2_instance.c

# 0. nothing broken: the copy builds and its direct section is green
arm control - '' -

# 1. no plugin is connected: the adapter copies again, as it did
arm copies "$core" '/^int lv2_instance_direct/,/^}/s/return .*/return 0;/' 'nothing was copied'

# 2. lv2:inPlaceBroken is not read: an aliased plugin reads the silence it cleared
arm broken-flag "$clap" 's/(l->in_place_broken || q != dst/(q != dst/' 'never sees one buffer as input and output'

# 3. every alias is let through
arm any-alias "$clap" 's/if (blocks_overlap(dst, q, n) \&\& (l->in_place_broken.*$/if (0)/' 'never sees one buffer|another channel.s input'

# 4. a plugin that does not state hardRTCapable is connected from process()
arm hard-rt "$core" 's/return in->plugin->hard_rt \&\& !in->worker;/return !in->worker;/' 'never called from process'

# 5. a plugin with a worker is connected from process()
arm worker "$core" 's/return in->plugin->hard_rt \&\& !in->worker;/return in->plugin->hard_rt;/' 'worker: connect_port is never called'

# 6. connect_port on every block, the port's memory not looked at
arm connect-each "$core" '/^void lv2_instance_port_bind/,/^}/s/if (in->bound\[port\] == at)/if (0)/' 'cost no connect_port'

# 7. an unaligned buffer is connected
arm aligned "$clap" 's/return p \&\& ((uintptr_t)p \& 15u) == 0;/return p != NULL;/' 'not on 16 bytes'

# 8. deactivate leaves the plugin on the host's buffers
arm home "$core" '/^void lv2_instance_deactivate/,/^}/s/^    ports_home(in);$/    (void)0;/' 'finds input 0 on the instance'

verdicts
