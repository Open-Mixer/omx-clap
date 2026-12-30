# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
# compiler
CC ?= gcc

# the one version of the library, the adapter and the programs: VERSION holds it, and `make version-check` holds the
# spec's Version and the newest debian/changelog entry to it
VERSION := $(strip $(shell cat VERSION))
# the library reports it as major * 10000 + minor * 100 + patch (omx_clap_core_version())
VERSION_NUM := $(shell echo $(VERSION) | awk -F. '{ print $$1 * 10000 + $$2 * 100 + $$3 }')

# program names
PROG = omx-clap-host
SCAN_PROG = omx-clap-scan

# the hosting core, a shared library of its own: soname libomx-clap.so.<major>, the file <major>.<minor>.<patch>
CORE = omx-clap
CORE_MAJOR = 1
CORE_VERSION = $(VERSION)
CORE_SO = lib$(CORE).so
CORE_SONAME = $(CORE_SO).$(CORE_MAJOR)
CORE_FILE = $(CORE_SO).$(CORE_VERSION)
CORE_HEADERS = include/omx-clap/host.h include/omx-clap/host_extensions.h include/omx-clap/msgring.h include/omx-clap/stage.h include/omx-clap/hosted_stage.h include/omx-clap/host_limits.h include/omx-clap/vocabulary.h include/omx-clap/hosted_stage_limits.h include/omx-clap/ext.h include/omx-clap/param_units.h include/omx-clap/param_unit_ids.h include/omx-clap/param_scales.h include/omx-clap/meters.h include/omx-clap/raw.h include/omx-clap/midi.h include/omx-clap/chain.h include/omx-clap/abi_guard.h include/omx-clap/fault_trap.h
CORE_MAP = src/omx-clap.map
# the hosting items as TypeScript modules, installed for a TypeScript build to import: the stage's numbers (data/hosting.json's
# render word), the idle and window codes (the hosting domain's x-render) and the vocabulary
CORE_TS = ts/omx-clap-hosting.js ts/omx-clap-hosting.d.ts ts/omx-clap-hosting-codes.js ts/omx-clap-hosting-codes.d.ts ts/omx-clap-vocabulary.js ts/omx-clap-vocabulary.d.ts

# The installed omx-clap.pc names the libraries it takes headers from in Requires.private, by name: no version floor
# anywhere (owner ruling 2026-11-24). tests/pc_range_parity.py holds the installed .pc to that.
SPEC = packaging/omx-clap.spec

PKG_CONFIG ?= pkg-config

# the protocol library, its headers and its verb declarations (<plugin-hostd-protocol/host_verbs.h>):
# pkg-config when plugin-hostd-protocol-devel is installed, a plugin-hostd-protocol checkout otherwise
ifeq ($(shell $(PKG_CONFIG) --exists plugin-hostd-protocol && echo true), true)
PROTOCOL_CFLAGS = $(shell $(PKG_CONFIG) --cflags plugin-hostd-protocol)
PROTOCOL_LIBS = $(shell $(PKG_CONFIG) --libs plugin-hostd-protocol)
# the protocol's one verb table (its arg_types and reply_forms), which tests/host-replies-check.py reads
PROTOCOL_TABLE = $(shell $(PKG_CONFIG) --variable=table plugin-hostd-protocol)
# its rule for a number in a text (<plugin-hostd-protocol/numbers.h>) as a gate over C files, and its maker of a language
# with a decimal comma for a test
PROTOCOL_NUMBERS = $(shell $(PKG_CONFIG) --variable=numbersratchet plugin-hostd-protocol)
PROTOCOL_COMMA = $(shell $(PKG_CONFIG) --variable=commalanguage plugin-hostd-protocol)
# the directory holding plugin-hostd-protocol/*.h: since the naming standard the .pc says -I${includedir}, and pkg-config
# drops a system directory (/usr/include) from --cflags, so the installed headers are found by includedir, never by -I alone
PROTOCOL_INCLUDE_DIRS = $(shell $(PKG_CONFIG) --variable=includedir plugin-hostd-protocol)
else
PROTOCOL_DIR ?= ../plugin-hostd-protocol
# absolute and exported, so a copy of the tree built elsewhere (the sabotage arms) finds the same checkout
override PROTOCOL_DIR := $(abspath $(PROTOCOL_DIR))
export PROTOCOL_DIR
PROTOCOL_LIB = $(PROTOCOL_DIR)/libplugin-hostd-protocol.so
PROTOCOL_CFLAGS = -I$(PROTOCOL_DIR)/include
PROTOCOL_INCLUDE_DIRS = $(PROTOCOL_DIR)/include
PROTOCOL_TABLE = $(PROTOCOL_DIR)/protocol/plugin-hostd-protocol.json
PROTOCOL_NUMBERS = $(PROTOCOL_DIR)/tools/numbers-ratchet.py
PROTOCOL_COMMA = $(PROTOCOL_DIR)/tools/comma-language.sh
# the checkout's library is not installed: the binary finds it there through its rpath
PROTOCOL_LIBS = -L$(PROTOCOL_DIR) -lplugin-hostd-protocol -Wl,-rpath,$(abspath $(PROTOCOL_DIR))
endif

# omx-clap/host.h includes <plugin-hostd-protocol/resource_hints.h>: every compilation with this library's headers, the
# core's and the scanner's too, has the protocol's include directory. Headers alone, nothing of the library is linked
HINTS_CFLAGS = $(PROTOCOL_CFLAGS)
# the LV2 properties of the resource hints, beside the verb table of an installed protocol, in lv2/ of a checkout
HINTS_TTL = $(if $(PROTOCOL_DIR),$(PROTOCOL_DIR)/lv2,$(dir $(PROTOCOL_TABLE)))/omx-resource-hints.ttl

# <plugin-db/pin.h>, the layout fingerprint: all a build asks of the pin, with what its SHA-256 links
PIN_CFLAGS = $(shell $(PKG_CONFIG) --cflags plugin-db)
PIN_LIBS = $(shell $(PKG_CONFIG) --libs plugin-db)

# nothing of plugin-hostd is built, sourced or run here (make test-no-hostd-build-dep): it is the layer above this one.
# The line protocol's client, which every e2e test and bench speaks through, is the protocol's own, python3-plugin-hostd-client,
# or the clients/python of the PROTOCOL_DIR checkout; the shell reaches it through tests/lib/protocol_client.sh
# (tests/protocol_client_check.sh). The tests that run behind plugin-hostd's daemon are plugin-hostd's, run there against
# the installed omx-clap-host and omx-clap-host-tests.

# CLAP headers: pkg-config when clap-devel is installed, CLAP_CFLAGS=-I<dir> otherwise
CLAP_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags clap 2>/dev/null)

# JACK headers and library: pkg-config when jack is installed, a JACK_DIR tree (its include and lib) otherwise
ifeq ($(shell $(PKG_CONFIG) --exists jack && echo true), true)
JACK_CFLAGS = $(shell $(PKG_CONFIG) --cflags jack)
JACK_LIBS = $(shell $(PKG_CONFIG) --libs jack)
else
JACK_DIR ?= ../jack-dev
JACK_CFLAGS = -I$(JACK_DIR)/include
JACK_LIBS = -L$(JACK_DIR)/lib -ljack -Wl,-rpath,$(abspath $(JACK_DIR)/lib)
endif

# a plugin's own window (#180, #329): Wayland needs nothing of the host's and is always built; X11 through xcb, found by
# pkg-config and optional; without it (or with X11=0) the host builds and show_external_ui tries Wayland alone
ifneq ($(X11),0)
ifeq ($(shell $(PKG_CONFIG) --exists xcb && echo true), true)
X11_CFLAGS = $(shell $(PKG_CONFIG) --cflags xcb) -DOMX_CLAP_HOST_X11
X11_LIBS = $(shell $(PKG_CONFIG) --libs xcb)
endif
endif

# the MIDI 2.0 input from the ALSA sequencer (--ump-input=alsa, plugin-hostd#363): alsa-lib 1.2.10 or later, found by
# pkg-config and optional; without it (or with ALSA=0) the host builds and refuses --ump-input=alsa at start. ALSA_CFLAGS
# and ALSA_LIBS given on the command line point it at headers and a library pkg-config does not know
ifneq ($(ALSA),0)
ifeq ($(shell $(PKG_CONFIG) --exists 'alsa >= 1.2.10' && echo true), true)
ALSA_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags alsa)
ALSA_LIBS ?= $(shell $(PKG_CONFIG) --libs alsa)
endif
endif
ifneq ($(ALSA_LIBS),)
ALSA_DEFINE = -DOMX_CLAP_HOST_ALSA
endif

# plugin the test loads
CLAP_TEST_PLUGIN ?= /usr/lib/clap/omx-delay.clap

# $(1): the command that needs $(CLAP_TEST_PLUGIN). A missing plugin is a named skip, not a FAIL, on
# a desk with no omx-plugins installed; CI pins the absence red so it never passes on a skip (#200).
# The skip and $(1) share one recipe line: an early "exit 0" only ends that line's own subshell, not
# the rest of the recipe, so running $(1) has to be inside the same if/else.
define run_or_skip_clap_test_plugin
	if [ ! -e "$(CLAP_TEST_PLUGIN)" ] && [ -z "$$CI" ]; then \
		echo "skip: $(CLAP_TEST_PLUGIN) not found (install omx-plugins or set CLAP_TEST_PLUGIN)"; \
	else \
		$(1); \
	fi
endef

# omx-dsp's headers: hosted_stage.h spells no DSP word of its own (omx_block_finite, omx_denormals_off, omx_db_to_lin,
# omx_wetdry_xfade_block), it takes them from omx-dsp. pkg-config when omx-dsp-devel is installed (it names omx-contract and
# the -ffp-contract=off the kernels are built with), an omx-dsp and an omx-contract checkout otherwise
OMX_DSP_DIR ?= ../omx-dsp
OMX_CONTRACT_DIR ?= ../omx-contract
ifeq ($(shell $(PKG_CONFIG) --exists omx-dsp && echo true), true)
DSP_CFLAGS = $(shell $(PKG_CONFIG) --cflags omx-dsp)
else
DSP_CFLAGS = -ffp-contract=off -I$(OMX_DSP_DIR)/include -I$(OMX_CONTRACT_DIR)/include
endif
DSP_CFLAGS += $(HINTS_CFLAGS)

# default compiler and linker flags; everything is hidden by default, the core's export list is its version script
CFLAGS += -Iinclude -O3 -g -Wall -Wextra -std=gnu99 -fPIC -fvisibility=hidden -D_GNU_SOURCE -pthread -MMD -MP
CFLAGS += -Werror=implicit-function-declaration -Werror=return-type
CFLAGS += $(DSP_CFLAGS)
CFLAGS += -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u

ifeq ($(DEBUG), 1)
   CFLAGS += -O0 -DDEBUG
else
   LDFLAGS += -s
endif

# where the programs find the core: the build tree's, unless a package builds them for the system's
RPATH ?= -Wl,-rpath,$(CURDIR)
# the programs a test runs find the core in the build tree even when a package built them without an rpath
export LD_LIBRARY_PATH := $(CURDIR)$(if $(LD_LIBRARY_PATH),:$(LD_LIBRARY_PATH))
CORE_LINK = -L. -l$(CORE) $(RPATH)
CORE_LINK_TEST = -L. -l$(CORE) -Wl,-rpath,$(CURDIR)

# libraries
# SHA-256, the parameter contract's fingerprint: OpenSSL's libcrypto
CRYPTO_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcrypto)
CRYPTO_LIBS := $(shell $(PKG_CONFIG) --libs libcrypto)
LIBS = $(JACK_LIBS) -ldl -lpthread -lm

# include paths
INCS = $(CRYPTO_CFLAGS) $(PROTOCOL_CFLAGS) $(PIN_CFLAGS) $(CLAP_CFLAGS) $(JACK_CFLAGS)

LDFLAGS += -Wl,--no-undefined

# source and object files
SRC = src/main.c src/effects.c src/lv2_locate.c src/preset_file.c src/window.c src/ump_input.c src/rack_order.c src/wait_ready.c
OBJ = $(SRC:.c=.o)
CORE_SRC = src/clap_host.c src/idle_hold.c src/clap_chain.c src/thread_pool.c src/fault_trap.c src/control_wake.c
CORE_OBJ = $(CORE_SRC:.c=.o) src/abi_guard.o

# the scanner shares the plugin loading with the host through the core, and the LV2 adapter's world for --fields lv2:,
# and needs neither jack nor the protocol library
SCAN_SRC = src/scan.c src/scan_child.c src/scan_fields.c src/scan_panel.c src/scan_layout.c src/lv2_locate.c
SCAN_OBJ = $(SCAN_SRC:.c=.o)
# the scanner reads the scan domain's words at start-up through libomx-contract-domain (omx-contract's C loader, docs/consumer-move.md)
DOMAIN_CFLAGS = $(shell $(PKG_CONFIG) --cflags omx-contract-domain)
DOMAIN_LIBS = $(shell $(PKG_CONFIG) --libs omx-contract-domain)
src/scan_fields.o: CPPFLAGS += $(DOMAIN_CFLAGS)

# the LV2 adapter, libomx-clap-lv2.a: lv2/core is the LV2 host with no CLAP in it, lv2/clap the shim that presents one LV2
# plugin as one CLAP plugin. A static archive, position-independent so a shared object can link it; lilv is never linked,
# only its headers are read. lv2/core's own archive is internal: its tests link it, nothing installs it.
LV2_LIB = libomx-clap-lv2.a
LV2_VERSION = $(VERSION)
LV2_CORE_LIB = build/lv2/liblv2core.a
LV2_HEADERS = include/omx-clap/lv2.h include/omx-clap/lv2_features.h
LV2_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags lv2 lilv-0 2>/dev/null)
LV2_CORE_SRC = lv2/core/lv2_world.c lv2/core/lv2_features.c lv2/core/lv2_instance.c lv2/core/lv2_rtmempool.c
LV2_CORE_OBJ = $(LV2_CORE_SRC:.c=.o) lv2/core/abi_guard.o
LV2_CLAP_SRC = lv2/clap/lv2_clap.c
LV2_CLAP_OBJ = $(LV2_CLAP_SRC:.c=.o)
# the lilv the tests' lazy-load arm points a late symlink at
LILV_LIB ?= $(shell $(PKG_CONFIG) --variable=libdir lilv-0 2>/dev/null)/liblilv-0.so.0

# default build
all: $(PROG) $(SCAN_PROG) $(LV2_LIB)

# the core: names no jack, no socket and nothing of the protocol library
$(CORE_FILE): $(CORE_OBJ) $(CORE_MAP)
	$(CC) -shared -Wl,-soname,$(CORE_SONAME) -Wl,--version-script=$(CORE_MAP) -Wl,--no-undefined $(CORE_OBJ) $(CRYPTO_LIBS) -ldl -lpthread -lm -o $@

$(CORE_SONAME): $(CORE_FILE)
	ln -sf $< $@

$(CORE_SO): $(CORE_SONAME)
	ln -sf $< $@

# linking rule: the LV2 adapter is linked in, and lilv is not: the adapter dlopens it on the first LV2 add
$(PROG): $(OBJ) $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(CC) $(OBJ) $(LV2_LIB) $(CRYPTO_LIBS) $(CORE_LINK) $(PROTOCOL_LIBS) $(PIN_LIBS) $(LDFLAGS) $(LIBS) $(X11_LIBS) $(ALSA_LIBS) -o $@

ifneq ($(PROTOCOL_LIB),)
$(PROTOCOL_LIB):
	$(MAKE) -C $(PROTOCOL_DIR) libplugin-hostd-protocol.so
endif

$(SCAN_PROG): $(SCAN_OBJ) $(LV2_LIB) $(CORE_SO)
	$(CC) $(SCAN_OBJ) $(LV2_LIB) $(CRYPTO_LIBS) $(CORE_LINK) $(PIN_LIBS) $(DOMAIN_LIBS) $(LDFLAGS) -ldl -lpthread -lm -o $@

# the preset census (tools/preset-census.c): every plugin's preset-discovery factory, preset-load and state, one TSV line
# each; built on demand, never installed
.PHONY: preset-census
preset-census: tools/preset-census

tools/preset-census: tools/preset-census.c include/omx-clap/host.h $(CORE_SO)
	$(CC) -Iinclude -Isrc $(INCS) $(CFLAGS) $< $(CORE_LINK_TEST) $(LDFLAGS) -ldl -lpthread -lm -o $@

# meta-rule to generate the object files
# the objects that embed the version: a move of VERSION rebuilds them, or the library keeps answering the old number
# from an object made before the move (the staged consumer of test-core caught it once, 2026-10-20)
src/clap_host.o src/main.o src/scan.o: VERSION

%.o: %.c
	$(CC) $(INCS) $(CFLAGS) -c -o $@ $<

# the guarded plugin call (src/abi_guard.S): the core's, and the LV2 adapter's own copy under its own names, hidden
src/abi_guard.o: src/abi_guard.S
	$(CC) $(CFLAGS) -c -o $@ $<

lv2/core/abi_guard.o: src/abi_guard.S
	$(CC) $(CFLAGS) -DOMX_ABI_LV2 -c -o $@ $<

# the scanner's field dump reads an LV2 plugin through the adapter's world: lv2/core's header and the LV2 headers it names
src/scan_fields.o: src/scan_fields.c
	$(CC) -Iinclude -Isrc -Ilv2/core $(LV2_CFLAGS) $(INCS) $(CFLAGS) -c -o $@ $<

# the host adds an LV2 plugin through the adapter: its header, and the LV2 headers that names
src/effects.o: src/effects.c
	$(CC) -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(INCS) $(CFLAGS) -c -o $@ $<

# the window is the one object that names xcb; the defines of X11=0 or of a build without it leave it none, so the
# object is made again whenever the choice changes
src/window.o: src/window.c build/x11-choice
	$(CC) $(X11_CFLAGS) $(INCS) $(CFLAGS) -c -o $@ $<

.PHONY: FORCE
build/x11-choice: FORCE
	@mkdir -p build
	@echo '$(X11_CFLAGS)' | cmp -s - $@ || echo '$(X11_CFLAGS)' > $@

# the sequencer's reader is the one object that names alsa-lib, made again whenever the choice changes
src/ump_input.o: src/ump_input.c src/ump_input.h build/alsa-choice
	$(CC) $(ALSA_CFLAGS) $(ALSA_DEFINE) $(INCS) $(CFLAGS) -c -o $@ $<

build/alsa-choice: FORCE
	@mkdir -p build
	@echo '$(ALSA_CFLAGS) $(ALSA_DEFINE)' | cmp -s - $@ || echo '$(ALSA_CFLAGS) $(ALSA_DEFINE)' > $@

# the host as X11=0 builds it, beside the default one, for the tests (#329): the window object with no X11 define, and
# no xcb linked
NOX11_PROG = build/nox11/$(PROG)
build/nox11/window.o: src/window.c
	@mkdir -p build/nox11
	$(CC) $(INCS) $(CFLAGS) -c -o $@ $<
$(NOX11_PROG): $(filter-out src/window.o,$(OBJ)) build/nox11/window.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(CC) $(filter-out src/window.o,$(OBJ)) build/nox11/window.o $(LV2_LIB) $(CRYPTO_LIBS) $(CORE_LINK) $(PROTOCOL_LIBS) $(PIN_LIBS) $(LDFLAGS) $(LIBS) $(ALSA_LIBS) -o $@

# lv2/core names no CLAP header: its include path holds no CLAP directory
# the adapter calls its plugins through its own copy of the guard (src/abi_guard.S), named apart by OMX_ABI_LV2
lv2/core/%.o: lv2/core/%.c
	$(CC) -Iinclude -Isrc -Ilv2/core -DOMX_ABI_LV2 $(LV2_CFLAGS) $(CFLAGS) -c -o $@ $<

lv2/clap/%.o: lv2/clap/%.c
	$(CC) -Iinclude -Isrc -Ilv2/core -Ilv2/clap -DOMX_ABI_LV2 $(LV2_CFLAGS) $(CLAP_CFLAGS) $(CFLAGS) -c -o $@ $<

$(LV2_CORE_LIB): $(LV2_CORE_OBJ)
	@mkdir -p build/lv2
	rm -f $@
	ar rcs $@ $^

$(LV2_LIB): $(LV2_CORE_OBJ) $(LV2_CLAP_OBJ)
	rm -f $@
	ar rcs $@ $^

.PHONY: lv2
lv2: $(LV2_LIB)

# install rule
PREFIX = /usr/local
BINDIR = $(PREFIX)/bin
LIBDIR = $(PREFIX)/lib
INCLUDEDIR = $(PREFIX)/include
DATADIR = $(PREFIX)/share
# the LV2 path directory the supplement bundles go to: data only, so the arch-independent one every default path holds
LV2DIR = $(PREFIX)/lib/lv2
MANDIR = $(DATADIR)/man/man1
LIBEXECDIR = $(PREFIX)/libexec
UDEVDIR = $(PREFIX)/lib/udev/rules.d
# the test fixtures, in a directory of their own so no plugin scanner finds them
TESTDIR = $(LIBEXECDIR)/$(PROG)/tests
TEST_FIXTURES = tests/fake.clap tests/fake_compressor.clap tests/fault-14.clap tests/jack_meter_source tests/jack_identity \
    tests/socket_conformance.py tests/fake_state.clap tests/fault-0.clap tests/clap_layout_pin \
    tests/fake_event_log.clap tests/jack_ump_probe tests/ump_log_check.py
# plugin-hostd's wire tests of panel_get and of the curve verbs (owner ruling 2026-12-17: a test lives in the repo of what
# it checks, so they run on this fixture, never on a product's plugins): the curve plugin, whose dynamics and 32 EQ bands
# keep the values the host sets, with a panel and a parameter contract
TEST_FIXTURES += tests/fake_curve.clap
# the MIDI 2.0 input's (plugin-hostd#363): the logging plugin, the PipeWire JACK UMP source, the checker of what the
# loggers were handed and, in a build with alsa-lib, the virtual UMP device on the ALSA sequencer, which plugin-hostd's
# tests/clap-host/hostd_ump_e2e.sh drives through the daemon
ifneq ($(ALSA_LIBS),)
TEST_FIXTURES += tests/ump_seq_send
endif

# the library, its headers, the pkg-config file and the export list: what a program that hosts CLAP plugins builds against
install-lib: $(CORE_SO) install-pc
	install -d $(DESTDIR)$(INCLUDEDIR)/omx-clap $(DESTDIR)$(DATADIR)/$(CORE)/ts
	install -m 755 $(CORE_FILE) $(DESTDIR)$(LIBDIR)/
	ln -sf $(CORE_FILE) $(DESTDIR)$(LIBDIR)/$(CORE_SONAME)
	ln -sf $(CORE_SONAME) $(DESTDIR)$(LIBDIR)/$(CORE_SO)
	install -m 644 $(CORE_HEADERS) $(DESTDIR)$(INCLUDEDIR)/omx-clap/
	install -m 644 $(CORE_MAP) $(DESTDIR)$(DATADIR)/$(CORE)/
	install -m 644 $(CORE_TS) $(DESTDIR)$(DATADIR)/$(CORE)/ts/

# the pkg-config file, which declares where the rest of the devel package lies (tsdir, fixturesdir)
install-pc:
	install -d $(DESTDIR)$(LIBDIR)/pkgconfig
	sed -e 's,@PREFIX@,$(PREFIX),' -e 's,@LIBDIR@,$(LIBDIR),' -e 's,@INCLUDEDIR@,$(INCLUDEDIR),' \
	    -e 's,@DATADIR@,$(DATADIR),' -e 's,@VERSION@,$(CORE_VERSION),' \
	    omx-clap.pc.in > $(DESTDIR)$(LIBDIR)/pkgconfig/omx-clap.pc
	chmod 644 $(DESTDIR)$(LIBDIR)/pkgconfig/omx-clap.pc

# the test fixtures' sources and the one makefile that builds them (tests/fixtures.mk), flat under the devel package's
# fixturesdir: a consumer's tests build them into a directory of their own, never into the installed tree
install-fixtures:
	install -d $(DESTDIR)$(DATADIR)/$(CORE)/fixtures/omx-worker-gain.lv2 $(DESTDIR)$(DATADIR)/$(CORE)/fixtures/omx-fault.lv2
	install -m 644 tests/fixtures.mk tests/fault_clap.c $(LV2_FIXTURE_DIR)/lv2_worker_gain.c $(LV2_FIXTURE_DIR)/lv2_worker_gain.h \
	    $(LV2_FIXTURE_DIR)/lv2_fault.c $(LV2_FIXTURE_DIR)/lv2_fault.h $(DESTDIR)$(DATADIR)/$(CORE)/fixtures/
	install -m 644 $(LV2_FIXTURE_DIR)/omx-worker-gain.lv2/*.ttl $(DESTDIR)$(DATADIR)/$(CORE)/fixtures/omx-worker-gain.lv2/
	install -m 644 $(LV2_FIXTURE_DIR)/omx-fault.lv2/*.ttl $(DESTDIR)$(DATADIR)/$(CORE)/fixtures/omx-fault.lv2/

.PHONY: install-pc install-fixtures test-fixtures-install

test-fixtures-install:
	sh tests/fixtures-install-check.sh build/fixtures-install

# the LV2 adapter: the archive, its one header and its pkg-config file, what a program that hosts LV2 plugins as CLAP
# plugins builds against; lilv is the program's to have at run time (the adapter dlopens liblilv-0.so.0)
install-lv2: $(LV2_LIB)
	install -d $(DESTDIR)$(LIBDIR)/pkgconfig $(DESTDIR)$(INCLUDEDIR)/omx-clap
	install -m 644 $(LV2_LIB) $(DESTDIR)$(LIBDIR)/
	install -m 644 $(LV2_HEADERS) $(DESTDIR)$(INCLUDEDIR)/omx-clap/
	sed -e 's,@PREFIX@,$(PREFIX),' -e 's,@LIBDIR@,$(LIBDIR),' -e 's,@INCLUDEDIR@,$(INCLUDEDIR),' \
	    -e 's,@VERSION@,$(LV2_VERSION),' omx-clap-lv2.pc.in > $(DESTDIR)$(LIBDIR)/pkgconfig/omx-clap-lv2.pc
	chmod 644 $(DESTDIR)$(LIBDIR)/pkgconfig/omx-clap-lv2.pc

# the fixtures a program that drives the worker tests itself against: a plugin that reads clap.track-info, a compressor
# that reports meters, a gain that aborts on a write of 0.9 or more (a chain's culprit), a -20 dB pad, a plugin that keeps
# a state, a constant jack source, a feeder that plays one noise into up to six effects and records each from the same
# cycles, and the layout pin of a plugin as pin_set carries it (plugin-hostd's pin and chain tests behind its daemon)
install-tests: $(TEST_FIXTURES)
	install -d $(DESTDIR)$(TESTDIR)
	install -m 755 $(TEST_FIXTURES) $(DESTDIR)$(TESTDIR)/

# the definitions this tree owns (data/: the hosting limits and refusal codes), installed as the package omx-clap
# into omx-contract's contract directory, <contractdir>/omx-clap/ (beside the domain of that name; the directory has no schema-major level), with a MANIFEST.json naming
# this version and the tree they came from. contractdir and the install script are omx-contract-devel's (3.0.0 or
# later); a checkout of omx-contract (OMX_CONTRACT_DIR) stands in for the script when it is not installed.
CONTRACTDIR = $(or $(shell $(PKG_CONFIG) --variable=contractdir omx-contract 2>/dev/null),$(DATADIR)/omx-contract/contract.d)
INSTALL_CONTRACT_DIR = $(firstword $(wildcard $(shell $(PKG_CONFIG) --variable=datadir omx-contract 2>/dev/null)/install-contract-dir.sh) $(wildcard $(OMX_CONTRACT_DIR)/tools/install-contract-dir.sh))
# the plugin-format tables (owner ruling 2026-12-17: they were plugin-hostd-contract's, plugin-hostd/clap and plugin-hostd/lv2):
# the domains omx-clap/clap and omx-clap/lv2, items OMX_CLAP_CLAP_MAP and OMX_CLAP_LV2_MAP, each omx-contract's mapping-table
# kind (x-kind map) whose rows say how a field omx-clap-scan --fields writes becomes a descriptor word (plugin-hostd
# docs/formats.md). plugin-hostd's describe reads them forwards and omx-plugins' generators backwards, both from here, so
# neither reader needs the other: omx-clap-contract is their one owner
FORMAT_DOMAINS = omx-clap/clap omx-clap/lv2
# the schema of the org.openmixer.preset file (docs/presets.md), the file the worker writes and loads (owner ruling
# 2026-12-18, Open-Mixer/omx-plugins#15: it was plugin-hostd-contract's /usr/share/plugin-hostd/preset.schema.json): the
# domain omx-clap/preset, its sheet OMX_CLAP_PRESET_SCHEMA whose x-value is the JSON Schema; a reader (plugin-hostd,
# omx-plugins' make presets) reads <contractdir>/omx-clap/preset/preset.json and takes the item's x-value
PRESET_DOMAIN = omx-clap/preset
.PHONY: install-contract test-contract test-domain check-domain
install-contract:
	@test -n "$(INSTALL_CONTRACT_DIR)" || { echo "install-contract: no install-contract-dir.sh: install omx-contract-devel (its --domain mode installs contract.d/scan as the package that owns it), or set OMX_CONTRACT_DIR to a checkout" >&2; exit 1; }
	@# the installer is probed, before any install step, for the --domain form every call below makes (four arguments, the last
	@# the package that installs the domain), never by version (no floor): a dry call with no operands prints its usage and
	@# installs nothing. One whose usage has no `--domain <path>/contract.d/<domain> <contractdir> <package>` (no --domain mode,
	@# or the three-argument one) is older than this tree (#214)
	@sh $(INSTALL_CONTRACT_DIR) --domain 2>&1 | grep -qF -e '--domain <path>/contract.d/<domain> <contractdir> <package>' || { echo "install-contract: $(INSTALL_CONTRACT_DIR) has no --domain mode: the omx-contract installer found is older than the contract tree" >&2; exit 1; }
	sh $(INSTALL_CONTRACT_DIR) $(CORE) $(VERSION) data $(DESTDIR)$(CONTRACTDIR) data
	# the scan domain, by the installer's domain mode: <contractdir>/scan/scan.json and its catalogs, as they are
	sh $(INSTALL_CONTRACT_DIR) --domain contract.d/scan $(DESTDIR)$(CONTRACTDIR) $(CORE)
	# the hosting domain, by the installer's domain mode: <contractdir>/hosting/hosting.json, as it is
	sh $(INSTALL_CONTRACT_DIR) --domain contract.d/hosting $(DESTDIR)$(CONTRACTDIR) $(CORE)
	# the parameter contract's code sheet and its mapping to standard units, the same way: <contractdir>/omx-param-contract/omx-param-contract.json
	sh $(INSTALL_CONTRACT_DIR) --domain contract.d/omx-param-contract $(DESTDIR)$(CONTRACTDIR) $(CORE)
	# the scale codes, the same way: <contractdir>/omx-clap-scale/omx-clap-scale.json
	sh $(INSTALL_CONTRACT_DIR) --domain contract.d/omx-clap-scale $(DESTDIR)$(CONTRACTDIR) $(CORE)
	# CLAP's own particulars (the flag for the stepped scale), the same way: <contractdir>/clap/clap.json
	sh $(INSTALL_CONTRACT_DIR) --domain contract.d/clap $(DESTDIR)$(CONTRACTDIR) $(CORE)
	# the typed replies of the host's verbs (omx-clap), the same way: <contractdir>/omx-clap/omx-clap.json. The host's reply
	# codes and events (the domain host), the hosts a verb names (hosting-verb) and the verbs themselves are
	# plugin-hostd-protocol's, installed by plugin-hostd-protocol-contract (ruling R5)
	sh $(INSTALL_CONTRACT_DIR) --domain contract.d/omx-clap $(DESTDIR)$(CONTRACTDIR) $(CORE)
	# the format tables and the preset schema, each a nested domain of omx-clap installed by its own call:
	# <contractdir>/omx-clap/<name>/<name>.json
	for d in $(FORMAT_DOMAINS) $(PRESET_DOMAIN); do sh $(INSTALL_CONTRACT_DIR) --domain contract.d/$$d $(DESTDIR)$(CONTRACTDIR) $(CORE) || exit 1; done
	install -d $(DESTDIR)$(DATADIR)/$(CORE)/catalogs
	install -m 644 catalogs/*.json $(DESTDIR)$(DATADIR)/$(CORE)/catalogs/

# contract.d/hosting/hosting.json is the one home of the HOSTING_*_CODES items (omx-contract#215): data/ holds none of them,
# and the reader refuses a second copy (contract.item.duplicate). Each item keeps the data path it rebuilds into (x-file),
# and the codes header's render block is the domain's x-render, so `render --with-domain` gives omx-clap/host_limits.h and the
# vocabulary as data/ did (test-contract holds them byte for byte). check-domain: omx-contract's `domain check` of the document
# against DOMAIN_BASE (a word added or removed under an unchanged version, an x-code moved, a version going
# down): by default the document of the newest release tag that carries it; then fmt --check and validate of the domain
# alone, and every code with its doc (render --target md refuses one with none). OMX_CONTRACT_DIR a checkout or the installed
# /usr/lib/omx-contract (one whose reader has #215's x-source and doc reads).
OMX_CONTRACT_CLI = node $(OMX_CONTRACT_DIR)/bin/omx-contract.mjs
DOMAIN_BASE ?=
check-domain:
	@test -f contract.d/hosting/hosting.json || { echo "check-domain: no contract.d/hosting/hosting.json" >&2; exit 1; }
	@rm -rf build/domain && mkdir -p build/domain/only && cp -r contract.d/hosting build/domain/only/
	@base='$(DOMAIN_BASE)'; \
	if [ -z "$$base" ]; then \
	  for t in $$(git tag --list 'v*' --sort=-v:refname 2>/dev/null); do \
	    if git show "$$t:contract.d/hosting/hosting.json" > build/domain/base.json 2>/dev/null; then base=build/domain/base.json; echo "check-domain: the base is $$t's document"; break; fi; done; fi; \
	if [ -z "$$base" ]; then echo "check-domain: no release tag carries contract.d/hosting/hosting.json: domain check has no earlier document to hold it to"; \
	else $(OMX_CONTRACT_CLI) domain check contract.d/hosting/hosting.json "$$base"; fi
	$(OMX_CONTRACT_CLI) fmt --check --contract-dir build/domain/only
	$(OMX_CONTRACT_CLI) validate --contract-dir build/domain/only
	$(OMX_CONTRACT_CLI) render --target md --contract-dir build/domain/only --package hosting --out build/domain/md

# the hosting domain: installed, opened by the loader (omx-domain) with every code it declares, data/ without them, check-domain's arms
test-domain:
	INSTALL_CONTRACT_DIR='$(OMX_CONTRACT_SCRIPT)' OMX_CONTRACT_DIR='$(abspath $(OMX_CONTRACT_DIR))' MAKE='$(MAKE)' sh tests/domain-hosting.sh

# data/ installed into a contract directory of its own, read back through omx-contract's reader beside omx-contract's
# own package, and every file this tree commits as a render of it held to `render --package omx-clap`, byte for
# byte (tests/contract-dir-check.sh), and every limit and refusal code of the two hosting headers held, value by value, to
# what the reader reads (tests/hosting-values-check.mjs, with its sabotage arms); node and an omx-contract checkout with its npm ci done (OMX_CONTRACT_DIR)
# omx-clap-scan --fields held to the TERMs of the clap domain and of plugin-db's lv2 domain, and the dumps of the fake plugins and the LV2 fixture bundles
# (their binaries absent: nothing is opened) read as records; the format tables (FORMAT_TABLES, this tree's domains
# omx-clap/clap and omx-clap/lv2) hold every field a dump writes to a row of its table; and omx-clap-scan --json's resource hints held to omx-contract's
# RESOURCE_HINTS, words, order and units, over fake_ext's declaration (tests/resource-hints-check.py, with its sabotage arms)
FORMAT_TABLES = $(abspath contract.d/omx-clap)
# omx-clap-scan --json is the program interface (docs/scan.md): it validates against schema/omx-clap-scan.schema.json, the file
# the package installs, and holds the data the text lists, on the fixtures that between them list every kind of line
# (FAKE_CONTRACT=good: fake.clap offers its parameter contract, so the contract lines are among them)
SCAN_JSON_FIXTURES = tests/fake.clap tests/fake_compressor.clap tests/fake_synth.clap tests/fake_ext.clap tests/fake_panel.clap tests/fake_tool.clap tests/crash.clap
.PHONY: test-scan-json
test-scan-json: $(SCAN_PROG) $(SCAN_JSON_FIXTURES)
	FAKE_CONTRACT=good python3 -I tests/scan-json-check.py --self-test ./$(SCAN_PROG) schema/$(SCAN_PROG).schema.json $(SCAN_JSON_FIXTURES)

# plugin-db's lv2 domain, whose terms items are the LV2 TERMs the scan's field list is held to: a checkout's contract.d/lv2/lv2.json
# (PLUGIN_DB_DIR) or the installed <contractdir>/lv2/lv2.json
PLUGIN_DB_DIR ?=
LV2_DOMAIN_DOC ?= $(if $(PLUGIN_DB_DIR),$(PLUGIN_DB_DIR)/contract.d/lv2/lv2.json,$(or $(shell $(PKG_CONFIG) --variable=contractdir omx-contract 2>/dev/null),$(DATADIR)/omx-contract/contract.d)/lv2/lv2.json)
# every installed CLAP identifier is mapped by the domain clap, with its status, and nothing more (tools/clap_inventory.py
# coverage against inventory/clap.json, tests/clap_inventory_test.py); inventory-check reads the installed CLAP headers again
# and holds inventory/clap.json to them. Not the host's coverage (tests/clap_coverage.py)
.PHONY: test-clap-inventory inventory-check
test-clap-inventory:
	python3 tests/clap_inventory_test.py
inventory-check:
	python3 tools/clap_inventory.py --check

.PHONY: test-fields
# omx-clap-scan --fields reads the scan domain at start-up; a test harness points it at this tree's contract.d (OMX_CONTRACT_PATH, a ':' list)
test-fields: export OMX_CONTRACT_PATH = $(abspath contract.d)
test-fields: $(SCAN_PROG) tests/fake.clap tests/fake_synth.clap tests/fake_ext.clap tests/fake_compressor.clap
	python3 tests/scan-fields-check.py ./$(SCAN_PROG) $(LV2_DOMAIN_DOC) $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap) $(LV2_FIXTURE_DIR) $(FORMAT_TABLES)
	# sabotage: a clap domain without its first extension term must turn the scan's list red
	@d=$$(mktemp -d) && python3 -c "import json,sys; d=json.load(open('contract.d/clap/clap.json')); w=[(v,k) for v in d['components']['schemas'].values() if v.get('x-kind')=='terms' for k in v['oneOf'] if k['x-term'].get('kind')=='extension'][0]; w[0]['oneOf'].remove(w[1]); json.dump(d,open(sys.argv[1],'w'))" $$d/clap.json \
	  && if OMX_CLAP_DOMAIN_DOC=$$d/clap.json python3 tests/scan-fields-check.py ./$(SCAN_PROG) $(LV2_DOMAIN_DOC) $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap) $(LV2_FIXTURE_DIR) $(FORMAT_TABLES) >/dev/null 2>&1; then echo "FAIL sabotage: the scan list passed over a clap domain without a term"; rm -rf $$d; exit 1; else echo "ok   sabotage: the scan list is red over a clap domain without a term"; rm -rf $$d; fi
	# sabotage: an lv2 domain without one property term must turn the scan's list red
	@d=$$(mktemp -d) && python3 -c "import json,sys; d=json.load(open(sys.argv[2])); w=[(v,k) for v in d['components']['schemas'].values() if v.get('x-kind')=='terms' for k in v['oneOf'] if k['x-term'].get('kind')=='property' and k['x-term'].get('uri','').startswith('http://lv2plug.in/ns/lv2core#')][0]; w[0]['oneOf'].remove(w[1]); json.dump(d,open(sys.argv[1],'w'))" $$d/lv2.json $(LV2_DOMAIN_DOC) \
	  && if python3 tests/scan-fields-check.py ./$(SCAN_PROG) $$d/lv2.json $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap) $(LV2_FIXTURE_DIR) $(FORMAT_TABLES) >/dev/null 2>&1; then echo "FAIL sabotage: the scan list passed over an lv2 domain without a property term"; rm -rf $$d; exit 1; else echo "ok   sabotage: the scan list is red over an lv2 domain without a property term"; rm -rf $$d; fi
	# sabotage: an lv2 format table without the row of a field the LV2 dump writes (rdfs:seeAlso) must turn the check red
	@d=$$(mktemp -d) && cp -r $(FORMAT_TABLES)/clap $(FORMAT_TABLES)/lv2 $$d/ && python3 -c "import json,sys; p=sys.argv[1]; d=json.load(open(p)); m=d['components']['schemas']['OMX_CLAP_LV2_MAP']; n=len(m['oneOf']); m['oneOf']=[r for r in m['oneOf'] if r['const']!='rdfs:seeAlso']; assert len(m['oneOf'])==n-1, 'no rdfs:seeAlso row'; json.dump(d,open(p,'w'))" $$d/lv2/lv2.json \
	  && if python3 tests/scan-fields-check.py ./$(SCAN_PROG) $(LV2_DOMAIN_DOC) $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap) $(LV2_FIXTURE_DIR) $$d >/dev/null 2>&1; then echo "FAIL sabotage: the fields passed over an lv2 table without the rdfs:seeAlso row"; rm -rf $$d; exit 1; else echo "ok   sabotage: the fields are red over an lv2 table without the rdfs:seeAlso row"; rm -rf $$d; fi
	python3 tests/scan-domain-check.py ./$(SCAN_PROG) $(abspath tests/fake.clap) $(abspath contract.d) $(abspath tests/fake_compressor.clap)
	python3 -I tests/domain-x-since-check.py --self-test $(abspath contract.d)
	python3 tests/resource-hints-check.py ./$(SCAN_PROG) $(abspath tests/fake_ext.clap) $(PROTOCOL_DOMAINS)/resource/resource.json $(HINTS_TTL)
	python3 tests/resource-hints-check.py --self-test ./$(SCAN_PROG) $(abspath tests/fake_ext.clap) $(PROTOCOL_DOMAINS)/resource/resource.json $(HINTS_TTL)

# the numbers the host answers, plugin-hostd-protocol's <plugin-hostd-protocol/errors.h> (tests/host-reply-codes-check.py)
HOST_ERRORS_H = $(firstword $(wildcard $(addsuffix /plugin-hostd-protocol/errors.h,$(PROTOCOL_INCLUDE_DIRS))))
# omx-contract's install-contract-dir.sh: a checkout's (OMX_CONTRACT_DIR/tools), else the installed package's, so
# OMX_CONTRACT_DIR may be a checkout or the installed /usr/lib/omx-contract (CI takes it from the staging channel)
OMX_CONTRACT_SCRIPT = $(firstword $(wildcard $(OMX_CONTRACT_DIR)/tools/install-contract-dir.sh) $(wildcard $(shell $(PKG_CONFIG) --variable=datadir omx-contract 2>/dev/null)/install-contract-dir.sh))
test-contract:
	rm -rf build/contract
	$(MAKE) --no-print-directory install-contract DESTDIR= DATADIR=$(abspath build/contract/share) CONTRACTDIR=$(abspath build/contract/dir) INSTALL_CONTRACT_DIR=$(OMX_CONTRACT_SCRIPT)
	OMX_CONTRACT_SCRIPT=$(OMX_CONTRACT_SCRIPT) sh tests/domain-scan-check.sh $(OMX_CONTRACT_DIR)
	sh tests/domain-packaging-check.sh
	$(CC) $(shell $(PKG_CONFIG) --cflags omx-contract-domain) tests/domain_installed_test.c -o build/contract/domain_installed_test $(shell $(PKG_CONFIG) --libs omx-contract-domain)
	build/contract/domain_installed_test $(abspath build/contract/dir)
	OMX_CONTRACT_SCRIPT=$(OMX_CONTRACT_SCRIPT) sh tests/contract-dir-check.sh $(OMX_CONTRACT_DIR) build/contract/dir $(VERSION)
	# one home per word: a hosting code put back into data/ is refused by name
	sh tests/hosting-one-home.sh $(OMX_CONTRACT_DIR) $(OMX_CONTRACT_SCRIPT)
	# sabotage: a code of the installed hosting domain renamed must turn the byte-for-byte read-back red, and so must a number of
	# the installed data/hosting.json (the verbs' and the host domain's arms went with them to plugin-hostd-protocol, ruling R5)
	@for arm in 's/"const": "hosting.idle.hold-refused"/"const": "hosting.idle.hold-refusal"/|hosting/hosting.json' 's/"workerPollUs": 1000,/"workerPollUs": 1001,/|omx-clap/hosting.json'; do \
	  expr=$${arm%%|*}; file=$${arm#*|}; rm -rf build/contract/sabotage && cp -r build/contract/dir build/contract/sabotage && sed -i -e "$$expr" build/contract/sabotage/$$file \
	    && ! cmp -s build/contract/dir/$$file build/contract/sabotage/$$file || { echo "FAIL sabotage: the sed changed nothing in $$file"; exit 1; }; \
	  if OMX_CONTRACT_SCRIPT=$(OMX_CONTRACT_SCRIPT) sh tests/contract-dir-check.sh $(OMX_CONTRACT_DIR) build/contract/sabotage $(VERSION) >/dev/null 2>&1; then echo "FAIL sabotage: the read-back stayed green over $$file"; exit 1; else echo "ok   sabotage: the read-back is red over a changed $$file"; fi; done
	# the whole read as json, the hosting codes read through their domain (their one home, omx-contract#215)
	node $(OMX_CONTRACT_DIR)/bin/omx-contract.mjs render --target json --contract-dir build/contract/dir --with-domain build/contract/dir/hosting --out build/contract/json
	node tests/hosting-values-check.mjs build/contract/json/omx-contract.json src
	node tests/hosting-values-check.mjs --self-test build/contract/json/omx-contract.json src
	# F2: the scale codes and the CLAP flag mapped to omx-contract's standard scales (PARAM_SCALES), with its sabotage
	python3 -I tests/scale-maps-check.py contract.d build/contract/json/omx-contract.json
	python3 -I tests/scale-maps-check.py --self-test contract.d build/contract/json/omx-contract.json
	# F2: the code sheet's mapping to omx-contract's standard units (PARAM_UNITS), with its sabotage (needs omx-contract's grown unit list)
	python3 -I tests/param-units-map-check.py contract.d build/contract/json/omx-contract.json
	python3 -I tests/param-units-map-check.py --self-test contract.d build/contract/json/omx-contract.json
	node tests/code-text-check.mjs
	node tests/code-text-check.mjs --self-test

# the language packs' gate (ci.yml, the langpacks action's gate): omx-contract translate --check over data/ and the codes
# whose translations catalogs/ holds (reply.host.* and their translations are plugin-hostd-protocol's domain host, ruling R5)
OMX_CONTRACT ?= omx-contract
.PHONY: catalog-gate
catalog-gate:
	rm -rf build/catalog-gate
	mkdir -p build/catalog-gate
	cp -r data catalogs build/catalog-gate/
	@# the hosting codes' one home is the domain hosting (contract.d/hosting): staged beside data/ in the data form, so
	@# --owner reads every hosting.* key the catalogs hold
	node tests/domain-data.mjs contract.d/hosting/hosting.json build/catalog-gate/data/hosting-domain.json
	$(OMX_CONTRACT) translate --check --owner build/catalog-gate

install: install-lib install-rt-gate-graphs install-lv2 install-supplements install-tests install-fixtures install_man install-contract
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(UDEVDIR)
	install -m 755 $(PROG) $(SCAN_PROG) $(DESTDIR)$(BINDIR)
	install -d $(DESTDIR)$(DATADIR)/omx-clap-host
	install -m 644 schema/$(SCAN_PROG).schema.json $(DESTDIR)$(DATADIR)/omx-clap-host/
	install -m 644 packaging/udev/60-omx-clap-host.rules $(DESTDIR)$(UDEVDIR)/

install_man:
	install -d $(DESTDIR)$(MANDIR)
	for page in doc/*.1; do sed -e 's,@VERSION@,$(VERSION),' $$page > $(DESTDIR)$(MANDIR)/$$(basename $$page); chmod 644 $(DESTDIR)$(MANDIR)/$$(basename $$page); done

# the version of this tree is VERSION: the spec's Version and the newest debian/changelog entry must say the same
.PHONY: version-check print-version-num
print-version-num:
	@echo $(VERSION_NUM)

# the fixtures core_link_test runs on, in order: test-core's and the clean-root consumer steps' (ci.yml) one list
CORE_LINK_FIXTURES = tests/fake.clap tests/fake_synth.clap tests/fault-1.clap
.PHONY: print-core-link-fixtures test-ci-consumer-args
print-core-link-fixtures:
	@echo $(CORE_LINK_FIXTURES)

# the two consumer steps of ci.yml build tests/core_link_test.c by hand and run it on fixture copies: they must run it
# on CORE_LINK_FIXTURES (the same names, in order, under any directory) and compile it as this Makefile does, with
# OMX_EXPECT_VERSION_NUM from print-version-num (#275, #288: the same drift twice)
test-ci-consumer-args:
	@runs=$$(grep -E '^\s*/tmp/consumer ' .github/workflows/ci.yml | wc -l); [ "$$runs" -eq 2 ] \
	    || { echo "FAIL ci consumer: $$runs '/tmp/consumer' runs in ci.yml, two expected (RPM and DEB)"; exit 1; }
	@want="$(notdir $(CORE_LINK_FIXTURES))"; grep -E '^\s*/tmp/consumer ' .github/workflows/ci.yml | while read -r cmd args; do \
	    got=""; for a in $$args; do case $$a in '|') break ;; esac; got="$$got $${a##*/}"; done; \
	    [ "$${got# }" = "$$want" ] || { echo "FAIL ci consumer: runs on '$${got# }', test-core on '$$want'"; exit 1; }; \
	done
	@compiles=$$(grep -cE 'tests/core_link_test\.c .*\$$\(pkg-config --cflags --libs omx-clap\)' .github/workflows/ci.yml); [ "$$compiles" -eq 2 ] \
	    || { echo "FAIL ci consumer: $$compiles compiles of tests/core_link_test.c against the installed package, two expected"; exit 1; }
	@defines=$$(grep -cE 'DOMX_EXPECT_VERSION_NUM=\$$\(make -s print-version-num\)u -o /tmp/consumer tests/core_link_test\.c' .github/workflows/ci.yml); [ "$$defines" -eq 2 ] \
	    || { echo "FAIL ci consumer: $$defines consumer compiles carry OMX_EXPECT_VERSION_NUM from print-version-num, two expected"; exit 1; }
	@echo "ok   ci consumer: both clean-root steps build core_link_test as the Makefile does and run it on $(notdir $(CORE_LINK_FIXTURES))"

version-check:
	@spec=$$(sed -n 's/^Version:[[:space:]]*//p' packaging/omx-clap.spec | head -1); \
	deb=$$(sed -n '1s/^[^(]*(\([0-9][0-9.]*\).*/\1/p' debian/changelog); \
	if [ "$$spec" = "$(VERSION)" ] && [ "$$deb" = "$(VERSION)" ]; then echo "ok   VERSION $(VERSION) is the spec's Version and the newest debian/changelog entry"; \
	else echo "FAIL VERSION says $(VERSION), the spec says $$spec, debian/changelog says $$deb"; exit 1; fi

# CHANGELOG.md's Unreleased holds no line a release tag already contains: the release moves them into debian/changelog
# and the spec (tests/unreleased_check.py; it reads git history and tags, so it runs in CI's version job, never in a
# package build). RELEASE_TAG=<ref> judges the commit a release is about to tag (there Unreleased must be empty).
# The sabotage arm: the shipped-line test dropped from a copy of the check, its self-test must go red.
.PHONY: check-unreleased check-unreleased-sabotage
check-unreleased: check-unreleased-sabotage
	python3 tests/unreleased_check.py --self-test
	python3 tests/unreleased_check.py $(if $(RELEASE_TAG),--tag $(RELEASE_TAG)) .
check-unreleased-sabotage:
	@d=$$(mktemp -d) && sed 's/== 0:  # SHIPPED-TEST/== 0 and False:  # SHIPPED-TEST/' tests/unreleased_check.py > $$d/check.py \
	  && if ! grep -q 'and False:  # SHIPPED-TEST' $$d/check.py; then echo "FAIL sabotage: the shipped-line test was not found to drop"; rm -rf $$d; exit 1; fi \
	  && if python3 $$d/check.py --self-test >/dev/null 2>&1; then echo "FAIL sabotage: the self-test passed with the shipped-line test dropped"; rm -rf $$d; exit 1; \
	  else echo "ok   sabotage: the self-test is red with the shipped-line test dropped"; rm -rf $$d; fi

# clean rule
.PHONY: docs
# the C API reference by doxygen, from the installed headers' docstrings; build-time only
docs: $(CORE_HEADERS) Doxyfile
	mkdir -p build
	doxygen Doxyfile

# The published reference: Open-Mixer/.github's docs-publish.yml runs this with DOCS_OUT, an empty absolute directory,
# then renders the Markdown and the man pages and, at a release tag, publishes the tree under
# https://www.openmixer.org/reference/omx-clap-core/<version>/. Only what the tree generates or keeps: the C API
# reference (api/; the Doxyfile's WARN_AS_ERROR = FAIL_ON_WARNINGS makes an undocumented declaration stop it here),
# the overview pages, the man pages.
.PHONY: docs-site
docs-site: docs
	@case "$(DOCS_OUT)" in /*) ;; *) echo "docs-site: FAIL - DOCS_OUT '$(DOCS_OUT)' is not an absolute directory: name the directory the reference is written to" >&2; exit 1;; esac
	@test -f build/docs/html/index.html || { echo "docs-site: FAIL - doxygen wrote no build/docs/html/index.html" >&2; exit 1; }
	mkdir -p $(DOCS_OUT)/api $(DOCS_OUT)/doc $(DOCS_OUT)/docs
	cp -a build/docs/html/. $(DOCS_OUT)/api/
	cp README.md BUILDING.md COPYING $(DOCS_OUT)/
	cp doc/reference.md doc/*.1 $(DOCS_OUT)/doc/
	cp docs/*.md $(DOCS_OUT)/docs/

clean:
	@rm -rf src/*.o src/*.d tests/*.d lv2/*/*.o lv2/*/*.d $(LV2_LIB) tests/clap_state_busy_test tests/jack_identity_align_test tests/wait_ready_test lv2/tests/lv2_run_test lv2/tests/lv2_host_test lv2/tests/lv2_patch_test lv2/tests/lv2_features_test lv2/tests/lv2_clap_test lv2/tests/lv2_param_order_test lv2/tests/lv2_fault_trap_test lv2/tests/lv2_cost lv2/tests/lv2_link_test $(PROG) $(SCAN_PROG) $(CORE_SO)* build tests/clap_host_test tests/core_link_test tests/clap_scan_test tests/clap_stage_test tests/clap_core_test tests/clap_untrusted_test tests/instance_footprint_test tests/instance_footprint_sabotage tests/instance_footprint_sabotage.log tests/clap_untrusted_asan tests/clap_scan_asan tests/msgring_test tests/transport_seqlock_test tests/transport_seqlock_tsan tests/cycle_gate_tsan tests/active_race_tsan tests/bypass_delay_race_tsan tests/host_transport_test tests/quiet_death_test tests/xrun_report_test tests/live_list_test tests/rack_order_test tests/slot_table_test tests/effects_scene_load_test tests/state_root_test tests/jack_xrun_shim.so tests/jack_thread_init_shim.so tests/fault-*.clap tests/fake.clap tests/fake_synth.clap tests/fake_compressor.clap tests/fake_gui.clap tests/fake_panel.clap tests/fake_curve.clap tests/crash.clap tests/jack_latency_probe tests/jack_synth_probe tests/jack_mpe_probe tests/jack_notes_out_probe tests/jack_transport_ctl tests/fake_transport.clap tests/jack_meter_source tests/jack_identity tests/jack_parity tests/clap_layout_pin tests/clap_raw_test tests/lv2_locate_test tests/param_contract_test tests/panel_abi_test tests/scan_panel_words_test tests/fake_mover.clap tests/clap_unoffered_test tests/preset_file_test tools/preset-census tests/resource_hints_test tests/thread_pool_test tests/thread_pool_tsan tests/thread_pool_bench tests/chain_bench tests/fake_tool.clap tests/fake_pool.clap tests/fake_pool_tsan.clap tests/open_timed_tsan tests/effects_meter_test tests/window_test tests/lv2_restart_race_tsan tests/jack_ump_probe tests/ump_seq_send tests/ump_input_test tests/fake_event_log.clap

-include $(wildcard src/*.d lv2/*/*.d)

# every test-* and check-* target, the prerequisites of `test:` among them, runs in a CI step bar those DESK_ONLY lists
# (tests/ci_runs_test_list.py, test-audit omx-clap row 1)
.PHONY: test-ci-runs-test-list
test-ci-runs-test-list:
	python3 tests/ci_runs_test_list.py --self-test
	python3 tests/ci_runs_test_list.py .

# `make test`'s prerequisites in the three groups CI runs (ci.yml asks for them by name: print-test-plain,
# print-test-main-only, print-test-ns), so a target added here runs in CI with no workflow edit; tests/ci_runs_test_list.py
# holds the workflow to it (test-audit omx-clap row 1)
# plain: every push and pull request
TEST_PLAIN = test-ci-runs-test-list \
    test-release-same-pass \
    test-no-host-nproc \
    test-scan-json \
    test-no-sha256-copy \
    test-unsupported-copy \
    test-no-contract-copy \
    check-no-protocol-copy \
    test-codes \
    test-abi-guard \
    test-core \
    test-xrun-report-sabotage \
    test-ump-input \
    test-effects-meter \
    test-effects-param-symbol \
    test-effects-scene-load \
    test-slot-table \
    test-effects-file-replace \
    test-effects-transport \
    test-effects-transport-sabotage \
    test-effects-preset-find \
    test-effects-lv2-add-reads \
    test-host-words \
    test-host-numbers \
    test-window \
    test-meter-rate-source \
    test-live-list \
    test-live-list-sabotage \
    test-rack-order \
    test-wait-ready \
    test-rack-order-sabotage \
    test-wait-ready-sabotage \
    test-state-root \
    test-state-root-sabotage \
    test-parity-self \
    test-clap-coverage-self \
    test-clap-coverage-ports \
    test-clap-doc-check \
    test-thread-pool \
    test-wake-orders \
    test-properties \
    test-properties-sabotage \
    test-supplements \
    test-state-busy \
    test-rt-gate-control \
    test-rt-gate \
    test-rt-gate-sabotage \
    test-package \
    test-bench-jalv-cwd
# the sabotage arms that rebuild copies of the sources: CI runs them in the sabotage-arms job, on a pull request as on a push
TEST_MAIN_ONLY = test-layouts-sabotage \
    test-rt-gate-wake-sabotage \
    test-cycle-gate-sabotage \
    test-bypass-delay-sabotage \
    test-effects-meter-sabotage \
    test-effects-lv2-add-reads-sabotage \
    test-lv2-locate-sabotage \
    test-effects-preset-find-sabotage \
    test-window-sabotage \
    test-thread-pool-sabotage \
    test-wake-orders-sabotage \
    test-jack-params-ready-sabotage \
    test-transport-sabotage \
    test-ump-sabotage \
    test-dry-fold-sabotage \
    test-releases-sabotage \
    test-lv2-mpe-sabotage \
    test-unpublish-clock-sabotage \
    test-role-storm-sabotage \
    test-host-numbers-sabotage
# the target starts a user, net, pid and mount namespace of its own: CI probes that the runner allows one first
TEST_NS = test-socket test-control-wake test-control-wake-sabotage test-home-env test-home-env-sabotage
# run on a desk, in no CI step: the targets of tests/desk_only.tsv, each with the narrowest piece of it a CI step runs
# and why the rest cannot run in CI (each loads omx-delay, a plugin of omx-plugins, which this repository's CI does not
# install: tests/no-upward-deps-check.sh). tests/ci_runs_test_list.py holds every other test-* and check-* target, and
# each row's piece, to a CI step; BUILDING.md names them.
TEST_DESK = test-scan
DESK_ONLY = $(shell awk -F'\t' '$$1 ~ /^(test|check)-/ { print $$1 }' tests/desk_only.tsv)
.PHONY: print-test-plain print-test-main-only print-test-ns print-desk-only
print-desk-only:
	@echo $(DESK_ONLY)
print-test-plain:
	@echo $(TEST_PLAIN)
print-test-main-only:
	@echo $(TEST_MAIN_ONLY)
print-test-ns:
	@echo $(TEST_NS)

# the CLAP lifecycle against a plugin, no jack needed; the layouts the host refuses come from a fake .clap
test: $(TEST_PLAIN) $(TEST_MAIN_ONLY) $(TEST_NS) $(TEST_DESK) tests/clap_host_test tests/fake.clap tests/fake_synth.clap
	./tests/clap_host_test $(CLAP_TEST_PLUGIN) $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap)

# the scanner against the fake plugin, one that crashes, a broken file, a directory walk, omx-delay.clap and the fake synth
test-scan: $(SCAN_PROG) tests/clap_scan_test tests/fake.clap tests/crash.clap tests/fake_synth.clap tests/fake_panel.clap
	@$(call run_or_skip_clap_test_plugin,OMX_CONTRACT_PATH=$(abspath contract.d) ./tests/clap_scan_test ./$(SCAN_PROG) $(abspath tests/fake.clap) $(abspath tests/crash.clap) $(CLAP_TEST_PLUGIN) $(abspath tests/fake_synth.clap) $(abspath $(LV2_FIXTURE_DIR)) $(abspath tests/fake_panel.clap))

# the same on every input but omx-delay.clap ("-"): test-scan's piece CI runs (tests/desk_only.tsv)
.PHONY: test-scan-fake
test-scan-fake: $(SCAN_PROG) tests/clap_scan_test tests/fake.clap tests/crash.clap tests/fake_synth.clap tests/fake_panel.clap
	OMX_CONTRACT_PATH=$(abspath contract.d) ./tests/clap_scan_test ./$(SCAN_PROG) $(abspath tests/fake.clap) $(abspath tests/crash.clap) - $(abspath tests/fake_synth.clap) $(abspath $(LV2_FIXTURE_DIR)) $(abspath tests/fake_panel.clap)

# the scanner's sources and the core compiled directly into the test, bypassing the shared library so the whole walk
# carries AddressSanitizer's instrumentation: a directory of real .clap files listed, then everything main() built
# (roots, files, failures, seen) must be off the heap again. Needs libasan; CI runs it, the package builds do not
tests/clap_scan_asan: src/scan.c src/scan_child.c src/scan_child.h src/scan_fields.c src/scan_panel.c src/scan_layout.c src/lv2_locate.c src/layout_pin.h $(CORE_SRC) $(CORE_HEADERS) $(LV2_LIB) src/abi_guard.S $(PROTOCOL_LIB)
	$(CC) -Iinclude -Isrc -Ilv2/core $(LV2_CFLAGS) $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) $(PROTOCOL_CFLAGS) $(DOMAIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u \
	    -o $@ src/scan.c src/scan_child.c src/scan_fields.c src/scan_panel.c src/scan_layout.c src/lv2_locate.c $(CORE_SRC) $(LV2_LIB) $(CRYPTO_LIBS) src/abi_guard.S $(PROTOCOL_LIBS) $(DOMAIN_LIBS) -ldl -lpthread -lm

test-scan-asan: tests/clap_scan_asan tests/fake.clap tests/crash.clap
	ASAN_OPTIONS=detect_leaks=1 ./tests/clap_scan_asan $(abspath tests/fake.clap) $(abspath tests/crash.clap) >/dev/null

# the same without omx-delay.clap: only the fake plugin's checks
# the pin is plugin-db's: a build dependency on plugin-hostd would close the cycle this repository was cut out of
# omx-clap is the lower layer: no header, package or pkg-config ask of omx-plugins in its build, tests, CI or
# packaging (#117); it owns the panel-description layout. No omx-plugins package is installed either, plugins included:
# the tests that load a published plugin are desk-only (DESK_ONLY, tests/desk_only.tsv), each with the piece CI runs.
.PHONY: test-no-upward-deps
test-no-upward-deps:
	bash tests/no-upward-deps-check.sh --self-test
	bash tests/no-upward-deps-check.sh

# the release workflow reads the same-pass list through the shared same-pass action and passes it to its shared build
# calls (tests/release_same_pass.py holds the wiring to that)
.PHONY: test-release-same-pass
test-release-same-pass:
	python3 tests/release_same_pass.py --self-test
	python3 tests/release_same_pass.py .

.PHONY: test-no-hostd-build-dep
test-no-hostd-build-dep:
	python3 tests/no_hostd_build_dep.py --self-test
	python3 tests/no_hostd_build_dep.py .

# the installed omx-clap.pc and debian/control carry the omx-contract and omx-dsp ranges the spec declares, the one
# place they are stated (#66); the self-test moves the spec's range and finds the .pc moved with it
.PHONY: test-pc-range-parity
test-pc-range-parity: $(CORE_SO)
	python3 tests/pc_range_parity.py --self-test
	python3 tests/pc_range_parity.py .

# a jalv the bench starts, killed, leaves no jalvXXXXXX state directory where the bench was started (bench/lib.sh)
.PHONY: test-bench-jalv-cwd
test-bench-jalv-cwd:
	bash tests/bench_jalv_cwd.sh

# no backward-compatibility machinery: the current ABI only, no recorded-baseline ABI gate, no Breaks/Replaces/Conflicts/
# Obsoletes but a rename's as packaging/renamed.txt declares it, no ignored release input (tests/no_backcompat.py; the
# self-test plants each old thing in a copy and finds it, and takes each rename relation away and misses it)
.PHONY: test-no-backcompat
test-no-backcompat:
	python3 tests/no_backcompat.py --self-test
	python3 tests/no_backcompat.py .

# a development package's lib*.so is a symlink to the shared library another package ships: each one depends on that
# package, deb and rpm, or a machine with the development package alone links nothing (#96)
.PHONY: test-dev-so-runtime-dep
test-dev-so-runtime-dep:
	python3 tests/dev_so_runtime_dep.py --self-test
	python3 tests/dev_so_runtime_dep.py .
	python3 tests/pc_requires_deps.py --self-test
	python3 tests/pc_requires_deps.py .

# no hand-kept version floor (owner ruling 2026-11-24): no packaging/deps.txt, no relation on a number or a hand-kept macro/variable in
# the spec, debian/control, a .pc template, a workflow or this Makefile, no pkg-config --atleast-version, no install pinned by name, and a
# data file's requires / a domain's info.x-requires is a list of names (tests/no_floors_check.py). The build installs the lower
# level's published packages; the relations a package needs are generated (sonames, = its own version).
.PHONY: test-no-floors
test-no-floors:
	python3 tests/no_floors_check.py --self-test
	python3 tests/no_floors_check.py .

# make install-contract refuses an omx-contract installer with no --domain mode by name, before any call (#214)
.PHONY: test-install-contract-probe
test-install-contract-probe:
	sh tests/install-contract-probe.sh

# no default plugin search list of our own: src/scan.c and src/lv2_locate.c read plugin-hostd-protocol's declared one (CSD-02);
# plugin-hostd-protocol's installed ratchet (pc variable searchpathsratchet, or SEARCH_PATHS_RATCHET) holds the whole tree,
# its self-test and a list planted in a copy of src/scan.c red (W6)
.PHONY: test-search-paths-once
test-search-paths-once:
	python3 tests/search_paths_once.py --self-test
	python3 tests/search_paths_once.py

# a number is read from a text and printed into one through <plugin-hostd-protocol/numbers.h> alone: a plugin may give the
# process a language with a decimal comma. The protocol's gate over every source and header of the host, the core, the
# scanner and the LV2 adapter, its self-test, and an atof planted in a copy of src/main.c found
NUMBERS_JUDGED = $(sort $(SRC) $(CORE_SRC) $(SCAN_SRC) $(LV2_CORE_SRC) $(LV2_CLAP_SRC) $(wildcard src/*.h include/omx-clap/*.h lv2/core/*.h lv2/clap/*.h))
.PHONY: test-numbers-once
test-numbers-once:
	python3 $(PROTOCOL_NUMBERS) --self-test
	python3 $(PROTOCOL_NUMBERS) $(NUMBERS_JUDGED)
	@mkdir -p build/numbers-once
	@sed 's/effects_set_bpm(phd_number_read(proto->list\[1\], NULL))/effects_set_bpm(atof(proto->list[1]))/' src/main.c > build/numbers-once/main.c
	@if cmp -s src/main.c build/numbers-once/main.c; then echo "test-numbers-once: nothing was planted in the copy of src/main.c" >&2; exit 1; fi
	@if python3 $(PROTOCOL_NUMBERS) build/numbers-once/main.c >/dev/null 2>&1; then echo "test-numbers-once: an atof planted in a copy of src/main.c was not found" >&2; exit 1; fi
	@echo "test-numbers-once: an atof planted in a copy of src/main.c is found"

# the host object's extensions and the data roots' variable and bound are the items OMX_CLAP_HOST_EXTENSIONS and
# OMX_CLAP_PATH_ROOTS of the domain omx-clap: include/omx-clap/host_extensions.h and src/path_roots.h are their render,
# held to it, and a changed item turns the check red (CSD-07, CSD-09)
.PHONY: test-host-extensions
test-host-extensions:
	python3 tools/host-extensions.py --self-test
	python3 tools/host-extensions.py --check

# every item this package declares is listed in ownership/owned.txt, declared by omx-clap, and by no other owner's installed
# domain (tools/check-ownership.py, omx-contract's ownership gate for the definitions omx-clap installs; W8)
.PHONY: check-ownership
check-ownership:
	python3 tools/check-ownership.py --self-test
	python3 tools/check-ownership.py

test: test-no-backcompat test-bench-jalv-cwd test-search-paths-once test-numbers-once test-host-extensions check-ownership

test: test-no-upward-deps test-no-floors test-install-contract-probe test-no-hostd-build-dep test-dev-so-runtime-dep test-pc-range-parity test-identity-align

# the org.openmixer.preset file against its schema, the domain omx-clap/preset (tests/preset_format.py, the test that came
# with it from plugin-hostd): the fixtures of tests/fixtures/presets hold, each broken copy is refused, and --self-test
# loosens the schema three ways and must be red each time. Needs python3-jsonschema
.PHONY: check-preset-schema
check-preset-schema:
	python3 tests/preset_format.py --self-test

test-fake: test-clap-inventory test-search-paths-once test-numbers-once test-host-extensions check-ownership
test-fake: test-no-upward-deps test-no-floors test-install-contract-probe test-no-hostd-build-dep test-dev-so-runtime-dep test-pc-range-parity test-identity-align
test-fake: test-no-backcompat
test-fake: test-hosted-clamp test-codes test-scan-json tests/clap_state_busy_test tests/fake_state.clap tests/clap_host_test tests/idle_hold_test tests/fake.clap tests/fake_synth.clap tests/fake_mover.clap tests/fault-17.clap test-scan-fake test-core test-stage test-msgring test-transport test-raw test-quiet-death test-xrun-report test-lv2-locate test-param-contract test-preset-file test-host-transport test-chain tests/clap_ext_test tests/fake_ext.clap tests/clap_unoffered_test tests/resource_hints_test tests/fake_panel.clap test-thread-pool test-panel-words
	./tests/clap_ext_test $(abspath tests/fake_ext.clap)
	./tests/resource_hints_test $(abspath tests/fake_ext.clap)
	./tests/clap_unoffered_test $(abspath tests/fake.clap)
	./tests/clap_state_busy_test $(abspath tests/fake_state.clap)
	./tests/idle_hold_test $(abspath tests/fake.clap)
	./tests/clap_host_test - $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap) $(abspath tests/fake_mover.clap) $(abspath tests/fault-17.clap)

# every hosting code src/ and lv2/ write is an OMX_HOSTING_ macro of include/omx-clap/vocabulary.h, the render of
# data/hosting/: no hand-typed "hosting." literal, no name that header lacks (tests/hosting-codes-check.sh, with its sabotage arms); and
# every verb omx-clap-host answers (plugin-hostd-protocol's PLUGIN_HOSTD_PROTOCOL_SHARED_VERBS and
# PLUGIN_HOSTD_PROTOCOL_CLAP_HOST_VERBS, read from its domain in PROTOCOL_DOMAINS) is an OMX_VERB_ macro of
# <plugin-hostd-protocol/host_verbs.h>, no source defines a reply number (tests/host-verbs-check.sh, with its
# sabotage arms); and every reply this package owns typed in OMX_CLAP_REPLIES, word for word its verb's x-reply, and every
# reply written by the fields its home declares, OMX_CLAP_REPLIES or the protocol table's reply_forms (every verb
# protocol_add_command registers under src/ whose table form has fields) (tests/host-replies-check.py, with its sabotage
# arms)
.PHONY: test-codes test-verbs-source
# every number the host answers has a code (#34): it reads plugin-hostd-protocol's <plugin-hostd-protocol/errors.h>, so it runs where the
# protocol's headers are, the build's jobs, never test-contract's (which has omx-contract alone)
test-codes: test-verbs-source
	bash tests/hosting-codes-check.sh
	bash tests/hosting-codes-check.sh --self-test
	@test -n "$(HOST_ERRORS_H)" || { echo "test-codes: no plugin-hostd-protocol/errors.h under PROTOCOL_CFLAGS ($(PROTOCOL_CFLAGS)): install plugin-hostd-protocol-devel" >&2; exit 1; }
	@test -f $(PROTOCOL_DOMAINS)/host/host.json || { echo "test-codes: no domain host at $(PROTOCOL_DOMAINS)/host (plugin-hostd-protocol's: a checkout named by PROTOCOL_CONTRACT_DIR, or plugin-hostd-protocol-contract installed)" >&2; exit 1; }
	python3 tests/host-reply-codes-check.py --header $(HOST_ERRORS_H) --domain $(PROTOCOL_DOMAINS)/host/host.json
	python3 tests/host-reply-codes-check.py --header $(HOST_ERRORS_H) --domain $(PROTOCOL_DOMAINS)/host/host.json --self-test
test-verbs-source:
	@test -f $(PROTOCOL_DOMAIN)/plugin-hostd-protocol.json || { echo "test-verbs-source: no domain plugin-hostd-protocol at $(PROTOCOL_DOMAIN) (a checkout named by PROTOCOL_CONTRACT_DIR, or plugin-hostd-protocol-contract installed)" >&2; exit 1; }
	bash tests/host-verbs-check.sh --protocol-domain $(PROTOCOL_DOMAIN)/plugin-hostd-protocol.json
	bash tests/host-verbs-check.sh --protocol-domain $(PROTOCOL_DOMAIN)/plugin-hostd-protocol.json --self-test
	python3 -I tests/host-replies-check.py --table $(PROTOCOL_TABLE) --verbs $(PROTOCOL_DOMAIN)/plugin-hostd-protocol.json --self-test

# an instance holds what its plugin declares (#277): the heap of a 2-in/2-out instance with no note port is bounded, an
# auxiliary port or a note input adds its own storage only, the 64x64 limits still open, and the RT allocates nothing
# (tests/instance_footprint_test.c defines the malloc family, so the core's and the plugin's allocations are counted).
# The sabotage arm builds the same core with OMX_CLAP_SABOTAGE_FIXED_CAPACITY, every instance sized to the limits as
# before #277, and requires the test to fail
FOOTPRINT_BUILD = $(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) -O2 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror -rdynamic \
	-DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u
tests/instance_footprint_test: tests/instance_footprint_test.c $(CORE_SRC) $(CORE_HEADERS) src/abi_guard.S
	$(FOOTPRINT_BUILD) -o $@ $< $(CORE_SRC) src/abi_guard.S $(CRYPTO_LIBS) -ldl -lpthread -lm
tests/instance_footprint_sabotage: tests/instance_footprint_test.c $(CORE_SRC) $(CORE_HEADERS) src/abi_guard.S
	$(FOOTPRINT_BUILD) -DOMX_CLAP_SABOTAGE_FIXED_CAPACITY -o $@ $< $(CORE_SRC) src/abi_guard.S $(CRYPTO_LIBS) -ldl -lpthread -lm
.PHONY: test-footprint
test-footprint: tests/instance_footprint_test tests/instance_footprint_sabotage tests/fake.clap
	./tests/instance_footprint_test $(abspath tests/fake.clap)
	@if ./tests/instance_footprint_sabotage $(abspath tests/fake.clap) > tests/instance_footprint_sabotage.log 2>&1; then \
	  echo "FAIL the sabotage arm, every instance sized to the 64x64 limits, passed the footprint test"; exit 1; \
	else grep '^FAIL' tests/instance_footprint_sabotage.log; echo "ok   the sabotage arm (fixed 64x64 capacity) fails the footprint test"; fi

# the stage against fake plugins at six rates, and the core over the fault fixtures and fakes: the witness, the guard
# page, the audio role on a split, the whole roster and the tempo. clap_core_test also opens tests/fake.clap (its
# configs), so test-stage depends on it
test-stage: test-footprint
test-stage: tests/clap_stage_test tests/clap_core_test tests/clap_untrusted_test fixtures tests/fake.clap
	bash tests/dialect_doc_check.sh
	bash tests/dialect_doc_check.sh --self-test
	bash tests/ext_table_check.sh
	bash tests/ext_table_check.sh --self-test
	./tests/clap_stage_test
	./tests/clap_core_test $(abspath tests)
	./tests/clap_untrusted_test

# the parameters a plugin reports, with the core compiled into the test under AddressSanitizer: a read past the plugin's
# own buffers is an error here, not luck. Needs libasan; CI runs it, the package builds do not
test-untrusted-asan: tests/clap_untrusted_asan
	ASAN_OPTIONS=detect_leaks=0:check_printf=1 ./tests/clap_untrusted_asan

# omx-clap-host's transport against closed forms at every rate the contract declares: none until a tempo, the beats of
# a block from the frames played (exact over 10^6 blocks), stop, play, a tempo change, bars, the JACK transport followed
test-host-transport: tests/host_transport_test
	./tests/host_transport_test

tests/host_transport_test: tests/host_transport_test.c src/host_transport.h include/omx-clap/stage.h tests/test_util.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -o $@ $< -lm

# the worker message ring of the shared host-services layer, single- and two-threaded
test-msgring: tests/msgring_test
	./tests/msgring_test

# the published transport with an audio thread as its writer and three more reading it in the same cycle: whole records
# and no allocation (the witness); test-transport-tsan runs the same under ThreadSanitizer (needs libtsan; CI runs it,
# the package builds do not)
test-transport: tests/transport_seqlock_test
	./tests/transport_seqlock_test

# test-transport-tsan also runs the cycle gate: omx-clap-host's restart and relayout against a cycle thread that never
# stops, the core compiled into the test under ThreadSanitizer (-Wno-tsan: the core's one fence orders atomics only, which
# ThreadSanitizer sees without it)
# omx_clap_host_open_timed after its timeout (tests/open_timed_test.c), under ThreadSanitizer: the caller's strings freed
# and the list of binaries changed on its thread while the abandoned open runs on; the orphan it makes closed
tests/open_timed_tsan: tests/open_timed_test.c tests/test_util.h $(CORE_SRC) $(CORE_HEADERS)
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CORE_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

.PHONY: test-open-timed
test-open-timed: tests/open_timed_tsan tests/fake.clap
	TSAN_OPTIONS=halt_on_error=1 ./tests/open_timed_tsan $(abspath tests/fake.clap)

# the instance's active flag, written by the control thread and read by threads that hold no lock, under ThreadSanitizer
tests/active_race_tsan: tests/active_race_test.c $(CORE_SRC) $(CORE_HEADERS)
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CORE_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

# the bypass dry delay's ring, replaced by the control thread under a sleeping plugin's skipped cycles and a bypassed one's
tests/bypass_delay_race_tsan: tests/bypass_delay_race_test.c $(CORE_SRC) $(CORE_HEADERS)
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CORE_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

# the LV2 adapter's own restart bookkeeping (lv2/clap/lv2_clap.c: latency_active, latency_pending,
# latency_held_frames, restart_requested), written by latency_watch on the cycle that calls process() and read and
# written by plugin_activate/plugin_deactivate on the control thread that restarts it: the one path test-identity-lv2
# exercises and no other e2e test does, so it is the LV2 adapter's sources compiled into the test, not the prebuilt
# static library test-chain-host-tsan links (never built under ThreadSanitizer)
# org.openmixer.properties/1 through this host and the LV2 adapter, the stage 3 oracle (lv2-as-clap-adapter spec §10.3, #15)
tests/clap_properties_test: tests/clap_properties_test.c $(CORE_SRC) $(CORE_HEADERS) $(LV2_CORE_SRC) $(LV2_CLAP_SRC) $(LV2_HEADERS)
	$(CC) -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O2 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CORE_SRC) $(LV2_CORE_SRC) $(LV2_CLAP_SRC) \
	    $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

.PHONY: test-properties
test-properties: tests/clap_properties_test build/lv2/omx-property-fixture.lv2/omx-property-fixture.so
	./tests/clap_properties_test $(abspath build/lv2)

# the supplement bundles, one a plugin (lv2/supplements, plugin-hostd#417): what a plugin takes but its TTL does not list, read beside it.
# check-supplements: the committed bundles are what their declaration renders. test-supplements: a copy of the property
# fixture whose TTL lists no property (an LSP sampler's shape) fails clap_properties_test alone (the defect, red), and
# passes it with the fixture's declared supplement, rendered by the same tool, loaded as its data bundles (green)
SUPPLEMENTS_DIR = lv2/supplements
.PHONY: check-supplements test-supplements install-supplements
check-supplements:
	python3 tools/lv2-supplements.py --check lv2/supplements/supplements.json $(SUPPLEMENTS_DIR)
	@grep -q binary $(SUPPLEMENTS_DIR)/*.lv2/manifest.ttl && { echo "FAIL supplements: the manifest says 'binary': omx-clap-host would take it for a plugin's bundle" >&2; exit 1; } || true
test-supplements: check-supplements tests/clap_properties_test build/lv2/omx-property-fixture.lv2/omx-property-fixture.so
	rm -rf build/supplements && mkdir -p build/supplements/lv2/omx-property-fixture.lv2 build/supplements/data
	cp build/lv2/omx-property-fixture.lv2/omx-property-fixture.so build/lv2/omx-property-fixture.lv2/manifest.ttl build/supplements/lv2/omx-property-fixture.lv2/
	sed -e '/patch:writable/d' -e '/patch:readable/d' build/lv2/omx-property-fixture.lv2/omx-property-fixture.ttl > build/supplements/lv2/omx-property-fixture.lv2/omx-property-fixture.ttl
	! grep -Eq 'patch:(writable|readable)' build/supplements/lv2/omx-property-fixture.lv2/omx-property-fixture.ttl
	python3 tools/lv2-supplements.py tests/lv2_supplements_fixture.json build/supplements/data
	@if ./tests/clap_properties_test $(abspath build/supplements/lv2) > build/supplements/red.log 2>&1; then \
	    echo "FAIL supplements: the fixture with no property listed passed alone: it does not show the defect" >&2; exit 1; fi
	@grep -q "FAIL the plugin presents its two properties (0)" build/supplements/red.log \
	    || { echo "FAIL supplements: the red run failed for another reason, see build/supplements/red.log" >&2; exit 1; }
	@echo "ok   red: the fixture whose TTL lists no property presents none (build/supplements/red.log)"
	PROPERTIES_TEST_DATA=$(abspath build/supplements/data) ./tests/clap_properties_test $(abspath build/supplements/lv2)
install-supplements: check-supplements
	@for bundle in $(SUPPLEMENTS_DIR)/*.lv2; do \
	    install -D -m 644 $$bundle/manifest.ttl $(DESTDIR)$(LV2DIR)/$${bundle##*/}/manifest.ttl || exit 1; \
	done

# each sabotage of §10.3 built on its own and seen red on the oracle's arm it breaks: the property set into the core
# dropped (the level does not move); the host's registry answering false (no property, the set refused by name); and the
# path stored without state:mapPath, the fixture's save not using it (the path is lost across a save, the fresh instance
# plays at 0 dB). lilv adds its own mapPath to the features of every save and restore, so a host cannot withhold it: the
# sabotage is the plugin's use of it, which is what the state arm rests on.
PROPS_SAB_CC = $(CC) -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O2 -g -std=gnu99 -D_GNU_SOURCE \
	-pthread -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-variable -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u
.PHONY: test-properties-sabotage
test-properties-sabotage: tests/clap_properties_test.c tests/clap_properties_test tests/clap_host_test.c tests/fake.clap tests/fake_synth.clap $(CORE_SRC) $(CORE_HEADERS) $(LV2_CORE_SRC) $(LV2_CLAP_SRC) $(LV2_HEADERS) build/lv2/omx-property-fixture.lv2/omx-property-fixture.so
	mkdir -p build/props-sab-set build/props-sab-registry
	sed -e 's|^    (void)lv2_instance_text_set(s->in, j, e->value, why);$$|    (void)why;|' lv2/clap/lv2_clap.c > build/props-sab-set/lv2_clap.c
	! cmp -s lv2/clap/lv2_clap.c build/props-sab-set/lv2_clap.c
	$(PROPS_SAB_CC) -o build/props-sab-set/test $< $(CORE_SRC) $(LV2_CORE_SRC) build/props-sab-set/lv2_clap.c $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-set/test $(abspath build/lv2) > build/props-sab-set/log 2>&1
	grep -q '^FAIL the path to a file holding -12 moves the output by -12.00 dB' build/props-sab-set/log
	sed -e 's|^    return known;$$|    return false;|' src/clap_host.c > build/props-sab-registry/clap_host.c
	! cmp -s src/clap_host.c build/props-sab-registry/clap_host.c
	$(PROPS_SAB_CC) -o build/props-sab-registry/test $< $(filter-out src/clap_host.c,$(CORE_SRC)) build/props-sab-registry/clap_host.c $(LV2_CORE_SRC) $(LV2_CLAP_SRC) \
	    $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-registry/test $(abspath build/lv2) > build/props-sab-registry/log 2>&1
	grep -q '^FAIL the plugin presents its two properties (0)' build/props-sab-registry/log
	grep -q '^FAIL the path is set (no such writable property)' build/props-sab-registry/log
	mkdir -p build/props-sab-mappath/lv2/omx-property-fixture.lv2
	sed -e 's|^        if (abstract)$$|        if (0)|' $(LV2_FIXTURE_DIR)/lv2_property_fixture.c > build/props-sab-mappath/lv2_property_fixture.c
	! cmp -s $(LV2_FIXTURE_DIR)/lv2_property_fixture.c build/props-sab-mappath/lv2_property_fixture.c
	cp -r build/lv2/. build/props-sab-mappath/lv2/
	cp $(LV2_FIXTURE_DIR)/omx-property-fixture.lv2/*.ttl build/props-sab-mappath/lv2/omx-property-fixture.lv2/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o build/props-sab-mappath/lv2/omx-property-fixture.lv2/omx-property-fixture.so build/props-sab-mappath/lv2_property_fixture.c -lm
	! ./tests/clap_properties_test $(abspath build/props-sab-mappath/lv2) > build/props-sab-mappath/log 2>&1
	grep -q '^FAIL the fresh instance plays at -12.00 dB' build/props-sab-mappath/log
	@# the state folder (spec §6.5): a save handed no map of its folder stores the path absolute; a held state restored
	@# without the folder it was loaded from finds no file
	mkdir -p build/props-sab-foldersave build/props-sab-folderload
	sed -e 's|state_features(in, g_state_folder),$$|in->state_ptrs,|' lv2/core/lv2_instance.c > build/props-sab-foldersave/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-foldersave/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-foldersave/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-foldersave/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-foldersave/test $(abspath build/lv2) > build/props-sab-foldersave/log 2>&1
	grep -q '^FAIL portable: the state names the file relative to its folder' build/props-sab-foldersave/log
	@# a file of a bundle reached through a link is named by the link: the world of links is gone when the state is loaded
	mkdir -p build/props-sab-linked
	sed -e '/^static char \*path_whole(/,/^}/ s/!S_ISLNK(st.st_mode)/1/' lv2/core/lv2_instance.c > build/props-sab-linked/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-linked/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-linked/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-linked/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-linked/test $(abspath build/lv2) > build/props-sab-linked/log 2>&1
	grep -q '^FAIL linked: a state saved into a folder names the file by its bundle.s own path' build/props-sab-linked/log
	grep -q '^FAIL linked: the preset names the file by its bundle.s own path' build/props-sab-linked/log
	grep -q '^FAIL linked: the state plays at -12.00 dB without the world' build/props-sab-linked/log
	sed -e 's|state_features(in, in->state_folder), &in->map)|in->state_ptrs, \&in->map)|' lv2/core/lv2_instance.c > build/props-sab-folderload/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-folderload/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-folderload/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-folderload/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-folderload/test $(abspath build/lv2) > build/props-sab-folderload/log 2>&1
	grep -q '^FAIL portable: the moved state plays at -12.00 dB' build/props-sab-folderload/log
	@# a file set just before a save: the block that takes it not waited for, then the worker's answer not waited for
	mkdir -p build/props-sab-savetaken build/props-sab-saveanswer
	sed -e 's|over = !atomic_load_explicit(&in->texts\[j\].pending_full, memory_order_acquire);|over = 1;|' lv2/core/lv2_instance.c > build/props-sab-savetaken/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-savetaken/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-savetaken/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-savetaken/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-savetaken/test $(abspath build/lv2) > build/props-sab-savetaken/log 2>&1
	grep -q '^FAIL saved: a file run() takes: a state saved right after a file was set names it' build/props-sab-savetaken/log
	sed -e 's|ret == 0 && in->worker_running && round < SETTLE_ROUNDS|0 \&\& ret == 0 \&\& in->worker_running \&\& round < SETTLE_ROUNDS|' lv2/core/lv2_instance.c > build/props-sab-saveanswer/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-saveanswer/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-saveanswer/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-saveanswer/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-saveanswer/test $(abspath build/lv2) > build/props-sab-saveanswer/log 2>&1
	grep -q '^FAIL saved: a file the worker reads: a state saved right after a file was set names it' build/props-sab-saveanswer/log
	@# the data roots (spec §6.5, owner 2026-12-10): a save that finds no root stores the sample under it absolute; a
	@# restore that resolves no token hands the plugin a path that names no file
	mkdir -p build/props-sab-rootsave build/props-sab-rootload
	sed -e 's|^    for (i = 0; absolute && i < g_n_roots; i++)$$|    for (i = 0; 0 \&\& absolute \&\& i < g_n_roots; i++)|' lv2/core/lv2_instance.c > build/props-sab-rootsave/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-rootsave/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-rootsave/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-rootsave/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-rootsave/test $(abspath build/lv2) > build/props-sab-rootsave/log 2>&1
	grep -q '^FAIL rooted: the state names the file by its root.s token' build/props-sab-rootsave/log
	sed -e 's|^    if ((out = root_resolve(abstract)))$$|    if ((out = NULL) \&\& root_resolve(abstract))|' lv2/core/lv2_instance.c > build/props-sab-rootload/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-rootload/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-rootload/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-rootload/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-rootload/test $(abspath build/lv2) > build/props-sab-rootload/log 2>&1
	grep -q '^FAIL rooted: the state plays at -12.00 dB under the moved root' build/props-sab-rootload/log
	@# the longest text (eg-params: no rsz:minimumSize): a patch buffer with room for a number only refuses the path; a shared
	@# port's buffer with room for the patch messages or the notes, not both, keeps it for later. The first is held by lv2_plugin_text_limit's
	@# POST too, which would end the program before the test's own line: the arm takes it out
	mkdir -p build/props-sab-textroom build/props-sab-sharedroom
	sed -e 's|(p->n_texts ? TEXT_EVENT_BYTES + LV2_CORE_TEXT_MAX : 0u)|0u|' -e '/OMXC_POST(!p->n_texts /d' lv2/core/lv2_instance.c > build/props-sab-textroom/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-textroom/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-textroom/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-textroom/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-textroom/test $(abspath build/lv2) > build/props-sab-textroom/log 2>&1
	grep -q '^FAIL nosize: a path of 4095 bytes is taken (hosting.patch.too-large)' build/props-sab-textroom/log
	sed -e 's|^        in->midi_bytes += patch_cap(p);$$|        in->midi_bytes = patch_cap(p) > in->midi_bytes ? patch_cap(p) : in->midi_bytes;|' lv2/core/lv2_instance.c > build/props-sab-sharedroom/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-sharedroom/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-sharedroom/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) \
	    build/props-sab-sharedroom/lv2_instance.c $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-sharedroom/test $(abspath build/lv2) > build/props-sab-sharedroom/log 2>&1
	grep -q '^FAIL notes: that block took the path beside its' build/props-sab-sharedroom/log
	@# plugin-hostd#396: a report read only from a patch:Set or patch:Put; a patch output only one that lists patch:Message
	@# alone; no patch:Get of an asked property. Each leaves the #asked twin's value the host's write or never the plugin's
	mkdir -p build/props-sab-verb build/props-sab-only build/props-sab-ask
	sed -e 's|&& otype != in->urids.get$$|\&\& (otype == in->urids.set \|\| otype == in->urids.put)|' lv2/core/lv2_instance.c > build/props-sab-verb/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-verb/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-verb/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) build/props-sab-verb/lv2_instance.c \
	    $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-verb/test $(abspath build/lv2) > build/props-sab-verb/log 2>&1
	grep -q '^FAIL asked: before the plugin read the file its value is not the host.s write' build/props-sab-verb/log
	sed -e 's|^    else if (!input && patch && sequence && p->patch_out < 0 && one_size)$$|    else if (!input \&\& patch \&\& nodes_count(sup) == 1 \&\& sequence \&\& p->patch_out < 0 \&\& one_size)|' \
	    lv2/core/lv2_world.c > build/props-sab-only/lv2_world.c
	! cmp -s lv2/core/lv2_world.c build/props-sab-only/lv2_world.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-only/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_world.c,$(LV2_CORE_SRC)) build/props-sab-only/lv2_world.c \
	    $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-only/test $(abspath build/lv2) > build/props-sab-only/log 2>&1
	grep -q '^FAIL asked: the plugin answered the activate.s patch:Get on an output that lists more than patch:Message' build/props-sab-only/log
	sed -e 's|^        if (!atomic_load_explicit(&in->texts\[j\].ask, memory_order_acquire) \|\| used + 24u + PATCH_PROP_BYTES > room)$$|        if (1)|' \
	    lv2/core/lv2_instance.c > build/props-sab-ask/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c build/props-sab-ask/lv2_instance.c
	$(PROPS_SAB_CC) -Ilv2/core -o build/props-sab-ask/test $< $(CORE_SRC) $(filter-out lv2/core/lv2_instance.c,$(LV2_CORE_SRC)) build/props-sab-ask/lv2_instance.c \
	    $(LV2_CLAP_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! ./build/props-sab-ask/test $(abspath build/lv2) > build/props-sab-ask/log 2>&1
	grep -q '^FAIL asked: once read, the plugin answers the path' build/props-sab-ask/log
	@# the table at load (clap_host_test, t_properties_at_load): the keys left as the plugin lists them, the twins not
	@# counted, a property read a second time
	mkdir -p build/props-sab-table
	for arm in ids symbols again; do \
	    case $$arm in \
	    ids) sed -e 's|^        qsort(keys, n, sizeof(\*keys), compare_property_ids);$$|        (void)compare_property_ids;|' src/clap_host.c ;; \
	    symbols) sed -e 's|^        qsort(keys, n, sizeof(\*keys), compare_property_symbols);$$|        (void)compare_property_symbols;|' src/clap_host.c ;; \
	    again) sed -e '/^static const char \*properties_broken(/,/^}/ s|^        keys\[i\].id = a.id;$$|        keys[i].id = a.id; if (i) in->properties->get_info(in->plugin, 0, \&a);|' src/clap_host.c ;; \
	    esac > build/props-sab-table/clap_host.c; \
	    ! cmp -s src/clap_host.c build/props-sab-table/clap_host.c || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    $(CC) $(INCS) $(CFLAGS) -Isrc -Werror -o build/props-sab-table/test tests/clap_host_test.c $(filter-out src/clap_host.c,$(CORE_SRC)) \
	        build/props-sab-table/clap_host.c src/abi_guard.S $(CRYPTO_LIBS) $(PIN_LIBS) -ldl -lpthread -lm || exit 1; \
	    ! ./build/props-sab-table/test - $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap) > build/props-sab-table/$$arm.log 2>&1 || exit 1; \
	    case $$arm in \
	    ids) grep -q '^FAIL properties at load: same-id' build/props-sab-table/$$arm.log ;; \
	    symbols) grep -q '^FAIL properties at load: same-symbol' build/props-sab-table/$$arm.log ;; \
	    again) grep -q '^FAIL properties at load: the plugin is asked for each' build/props-sab-table/$$arm.log ;; \
	    esac || { echo "sabotage $$arm: no FAIL of its own"; exit 1; }; \
	done
	@echo "properties sabotage: the dropped set, the silent registry, the path kept without mapPath, the report read from patch:Set alone, the patch output that lists patch:Message alone, the unasked property, the save with no folder map, the restore with no folder, the save that finds no data root and the restore that resolves no root token, the ids and the symbols not sorted, and the property read again each red"

tests/lv2_restart_race_tsan: tests/lv2_restart_race_test.c $(CORE_SRC) $(CORE_HEADERS) $(LV2_CORE_SRC) $(LV2_CLAP_SRC) $(LV2_HEADERS)
	$(CC) -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CORE_SRC) $(LV2_CORE_SRC) $(LV2_CLAP_SRC) \
	    $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

test-transport-tsan: tests/transport_seqlock_tsan tests/cycle_gate_tsan tests/active_race_tsan tests/bypass_delay_race_tsan tests/lv2_restart_race_tsan tests/fake.clap build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
	TSAN_OPTIONS=halt_on_error=1 ./tests/transport_seqlock_tsan
	TSAN_OPTIONS=halt_on_error=1 ./tests/active_race_tsan $(abspath tests/fake.clap)
	TSAN_OPTIONS=halt_on_error=1 ./tests/bypass_delay_race_tsan $(abspath tests/fake.clap)
	TSAN_OPTIONS=halt_on_error=1 ./tests/cycle_gate_tsan $(abspath tests/fake.clap)
	TSAN_OPTIONS=halt_on_error=1 ./tests/lv2_restart_race_tsan $(abspath build/lv2)

tests/cycle_gate_tsan: tests/cycle_gate_test.c src/cycle_gate.h $(CORE_SRC) $(CORE_HEADERS)
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CORE_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

# the chain's test under ThreadSanitizer, the core built into it: its cycles on a thread of their own read the plan the
# control thread publishes, and build into the other
tests/clap_chain_tsan: tests/clap_chain_test.c include/omx-clap/chain.h tests/test_util.h $(CORE_SRC) $(CORE_HEADERS)
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CORE_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

test-chain-tsan: tests/clap_chain_tsan tests/fake.clap tests/fake_compressor.clap
	TSAN_OPTIONS=halt_on_error=1 ./tests/clap_chain_tsan $(abspath tests/fake.clap) $(abspath tests/fake_compressor.clap)

tests/transport_seqlock_test: tests/transport_seqlock_test.c include/omx-clap/stage.h include/omx-clap/hosted_stage.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -DOMX_TEST_WITNESS $(WRAP_ALLOC) -pthread -o $@ $< -lm

tests/transport_seqlock_tsan: tests/transport_seqlock_test.c include/omx-clap/stage.h include/omx-clap/hosted_stage.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -Wall -Wextra -Werror -fsanitize=thread -pthread -o $@ $< -lm

# the sabotage of the cycle gate: a gate whose enter always answers open must let a cycle race the deactivate, which
# ThreadSanitizer reports (needs libtsan; CI runs it beside test-transport-tsan)
test-cycle-gate-sabotage: tests/cycle_gate_test.c src/cycle_gate.h $(CORE_SRC) $(CORE_HEADERS) tests/fake.clap
	mkdir -p build/cycle-gate-sabotage
	sed -e 's|    return atomic_load(&g->closed) == 0u;|    return 1;|' src/cycle_gate.h > build/cycle-gate-sabotage/cycle_gate.h
	! cmp -s src/cycle_gate.h build/cycle-gate-sabotage/cycle_gate.h
	$(CC) -Ibuild/cycle-gate-sabotage -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall \
	    -Wextra -Werror -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u \
	    -o build/cycle-gate-sabotage/test $< $(CORE_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm
	! TSAN_OPTIONS=halt_on_error=1 ./build/cycle-gate-sabotage/test $(abspath tests/fake.clap) > build/cycle-gate-sabotage/log 2>&1
	grep -q 'ThreadSanitizer: data race' build/cycle-gate-sabotage/log

# the sabotage of the bypass dry delay's race: a sleeping plugin's cycle outside the cycle bracket, and a delay not shut
# before the role is taken (cycles given time to run between the wait and the change), must each be a data race
# ThreadSanitizer reports (needs libtsan)
test-bypass-delay-sabotage: tests/bypass_delay_race_test.c $(CORE_SRC) $(CORE_HEADERS) tests/fake.clap
	rm -rf build/bypass-delay-sabotage
	mkdir -p build/bypass-delay-sabotage/bracket/omx-clap build/bypass-delay-sabotage/shut/omx-clap
	sed -e '/^ *atomic_store(&in->stage.in_cycle, [01]);$$/d' include/omx-clap/host.h > build/bypass-delay-sabotage/bracket/omx-clap/host.h
	cp src/clap_host.c build/bypass-delay-sabotage/bracket/clap_host.c
	cp include/omx-clap/host.h build/bypass-delay-sabotage/shut/omx-clap/host.h
	sed -e '/^    atomic_store(&d->cap, 0u);/d' -e 's|^    old = omx_clap_bypass_delay_set_slack(|    usleep(1000);\n&|' src/clap_host.c > \
	    build/bypass-delay-sabotage/shut/clap_host.c
	grep -q '^    usleep(1000);$$' build/bypass-delay-sabotage/shut/clap_host.c
	! grep -q 'atomic_store(&d->cap' build/bypass-delay-sabotage/shut/clap_host.c
	! grep -q 'atomic_store(&in->stage.in_cycle' build/bypass-delay-sabotage/bracket/omx-clap/host.h
	set -e; for arm in bracket shut; do \
	    $(CC) -Ibuild/bypass-delay-sabotage/$$arm -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE \
	        -pthread -Wall -Wextra -Werror -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u \
	        -o build/bypass-delay-sabotage/$$arm/test $< build/bypass-delay-sabotage/$$arm/clap_host.c $(filter-out src/clap_host.c,$(CORE_SRC)) \
	        $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm; \
	    if TSAN_OPTIONS=halt_on_error=1 ./build/bypass-delay-sabotage/$$arm/test $(abspath tests/fake.clap) > build/bypass-delay-sabotage/$$arm/log 2>&1; then \
	        echo "sabotage $$arm: the test did not go red"; exit 1; fi; \
	    grep -q 'ThreadSanitizer: \(data race\|heap-use-after-free\)' build/bypass-delay-sabotage/$$arm/log || { \
	        echo "sabotage $$arm: no race reported"; tail -20 build/bypass-delay-sabotage/$$arm/log; exit 1; }; \
	    echo "sabotage $$arm: red as it must be"; \
	done

# the sabotage of test-transport: the read without its sequence re-check must let torn records through. Its expected
# FAIL line goes to build/transport-sabotage/log, so the log of a green make test holds no FAIL line of it (#228)
test-transport-sabotage: tests/transport_seqlock_test.c include/omx-clap/stage.h include/omx-clap/hosted_stage.h
	mkdir -p build/transport-sabotage/omx-clap
	sed -e '/if (atomic_load_explicit(&src->seq, memory_order_relaxed) != s1)/{N;d;}' include/omx-clap/stage.h > build/transport-sabotage/omx-clap/stage.h
	! grep -q 'memory_order_relaxed) != s1' build/transport-sabotage/omx-clap/stage.h
	$(CC) -Ibuild/transport-sabotage -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -pthread -o build/transport-sabotage/test $< -lm
	! ./build/transport-sabotage/test > build/transport-sabotage/log 2>&1
	grep -Eq '^FAIL no reader saw a record whose fields come from two publishes \([1-9][0-9]* torn\)' build/transport-sabotage/log
	@echo "ok   sabotage caught: the read without its sequence re-check lets torn records through ($$(grep -Eo '[0-9]+ torn' build/transport-sabotage/log)); its FAIL line is kept in build/transport-sabotage/log"

# the sabotage of the audio layouts (#92): each rule broken in a copy of the sources under build/sabotage-<arm>, the
# test that guards it built there and red on the check that names it; an arm that survives fails the target
test-layouts-sabotage:
	./tests/layout_sabotage.sh

# the chain (docs/chain.md, #311): its values over the fake plugins and stages of the test's own (its cycle is the
# real-time gate's, make test-rt-gate)
test-chain: tests/clap_chain_test tests/fake.clap tests/fake_compressor.clap
	./tests/clap_chain_test $(abspath tests/fake.clap) $(abspath tests/fake_compressor.clap)

# each guard of the chain broken in a copy of the tree, the test seen red on the check that names it
test-chain-sabotage:
	./tests/chain_sabotage.sh

# each guard of the resource hints (#323) broken in a copy of the tree, the test seen red on the check that names it
.PHONY: test-resource-hints-sabotage
test-resource-hints-sabotage:
	./tests/resource_hints_sabotage.sh

# each link of the LV2 MPE declaration broken in a copy of the sources, lv2_clap_test red on the check that names it
# (docs/note-dialects.md, #354)
.PHONY: test-lv2-mpe-sabotage
test-lv2-mpe-sabotage:
	./tests/lv2_mpe_sabotage.sh

# the unpublish timeout on the clock (0.43.1): each arm breaks omx_clap_host_unpublish in a copy of src/clap_host.c, builds
# clap_host_test on the copy and sees it red on the unpublish-clock check that names the guard. slow: the deadline eight
# times the timeout asked, the overrun a summed sleep count gave; unanswered: a stop a cycle answered is not seen before
# the timeout passes; kept: the ask stays after the timeout, so the next cycle stops a plugin nobody arms again
.PHONY: test-unpublish-clock-sabotage
test-unpublish-clock-sabotage: tests/clap_host_test.c $(CORE_SRC) $(CORE_HEADERS) src/abi_guard.S tests/fake.clap tests/fake_synth.clap
	mkdir -p build/unpublish-clock-sabotage
	for arm in slow unanswered kept; do \
	    case $$arm in \
	    slow) sed -e '/^int omx_clap_host_unpublish(/,/^}/ s|deadline_ns(timeout_us)|deadline_ns(timeout_us * 8u)|' src/clap_host.c ;; \
	    unanswered) sed -e '/^int omx_clap_host_unpublish(/,/^}/ s#while (\(.*OMX_CLAP_IDLE\))$$#while ((\1) || now_ns() < deadline)#' src/clap_host.c ;; \
	    kept) sed -e '/^int omx_clap_host_unpublish(/,/^}/ s#if (atomic_compare_exchange_strong(&in->stage.state, &st, OMX_CLAP_PROCESSING))#if (st)#' src/clap_host.c ;; \
	    esac > build/unpublish-clock-sabotage/clap_host.c; \
	    ! cmp -s src/clap_host.c build/unpublish-clock-sabotage/clap_host.c || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    rm -f build/unpublish-clock-sabotage/test; \
	    $(CC) $(INCS) $(CFLAGS) -Isrc -Werror -o build/unpublish-clock-sabotage/test $< $(filter-out src/clap_host.c,$(CORE_SRC)) \
	        build/unpublish-clock-sabotage/clap_host.c src/abi_guard.S $(CRYPTO_LIBS) $(PIN_LIBS) -ldl -lpthread -lm || \
	        { echo "sabotage $$arm: the copy did not build"; exit 1; }; \
	    if ./build/unpublish-clock-sabotage/test - $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap) > build/unpublish-clock-sabotage/$$arm.log 2>&1; \
	        then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    case $$arm in \
	    slow) grep -q '^FAIL unpublish clock: .* lasts that on the clock' build/unpublish-clock-sabotage/$$arm.log ;; \
	    unanswered) grep -q '^FAIL unpublish clock: a cycle ran after the stop' build/unpublish-clock-sabotage/$$arm.log ;; \
	    kept) grep -q '^FAIL unpublish clock: the 2 cycles after an unpublish that timed out' build/unpublish-clock-sabotage/$$arm.log ;; \
	    esac || { echo "sabotage $$arm: no unpublish clock FAIL line"; exit 1; }; \
	    echo "sabotage $$arm: red as it should ($$(grep -c '^FAIL' build/unpublish-clock-sabotage/$$arm.log) FAIL lines)"; \
	done

# what the control thread promises while cycles run (test_role_storm): each arm breaks one promise in a copy of the sources
# and clap_host_test goes red on it. role, answer: a check reads again what a cycle writes after the function has looked (the
# role taken and a cycle passing the held stage, a stop answered right after the last look), which ends the program; lost:
# the stop is not tried again when the first cycle turned the armed stage PROCESSING meanwhile, so the wait ends on a stage
# nobody stops; blind: the ask is taken back without a look at a cycle that answered it meanwhile, so blocks run after the
# plugin's stop_processing. A loop whose moment never came says SKIP, which proves nothing here: an arm that does not go red
# fails
.PHONY: test-role-storm-sabotage
test-role-storm-sabotage: tests/clap_host_test.c $(CORE_SRC) $(CORE_HEADERS) src/abi_guard.S tests/fake.clap tests/fake_synth.clap
	mkdir -p build/role-storm-sabotage/omx-clap
	for arm in role answer lost blind; do \
	    cp src/clap_host.c build/role-storm-sabotage/clap_host.c; cp include/omx-clap/stage.h build/role-storm-sabotage/omx-clap/stage.h; \
	    case $$arm in \
	    role) sed -i -e '/^void omx_clap_host_take_role(/,/^}/ s#OMXC_POST(under_way == 0u);#OMXC_POST(!atomic_load(\&in->stage.in_cycle));#' build/role-storm-sabotage/clap_host.c ;; \
	    answer) sed -i -e '/^int omx_clap_host_unpublish(/,/^}/ s#OMXC_POST(st == OMX_CLAP_STOPPING);#OMXC_POST(atomic_load(\&in->stage.state) == OMX_CLAP_STOPPING);#' build/role-storm-sabotage/clap_host.c ;; \
	    lost) sed -i -e '/^static inline void omx_clap_request_stop(/,/^}/ s#memory_order_acquire));$$#memory_order_acquire) \&\& 0);#' build/role-storm-sabotage/omx-clap/stage.h ;; \
	    blind) sed -i -e '/^int omx_clap_host_unpublish(/,/^}/ s#if (atomic_compare_exchange_strong(&in->stage.state, &st, OMX_CLAP_PROCESSING))#if ((atomic_store(\&in->stage.state, OMX_CLAP_PROCESSING), 1))#' build/role-storm-sabotage/clap_host.c ;; \
	    esac; \
	    ! { cmp -s src/clap_host.c build/role-storm-sabotage/clap_host.c && cmp -s include/omx-clap/stage.h build/role-storm-sabotage/omx-clap/stage.h; } || \
	        { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    rm -f build/role-storm-sabotage/test; \
	    $(CC) -Ibuild/role-storm-sabotage $(INCS) $(CFLAGS) -Isrc -Werror -o build/role-storm-sabotage/test $< $(filter-out src/clap_host.c,$(CORE_SRC)) \
	        build/role-storm-sabotage/clap_host.c src/abi_guard.S $(CRYPTO_LIBS) $(PIN_LIBS) -ldl -lpthread -lm || \
	        { echo "sabotage $$arm: the copy did not build"; exit 1; }; \
	    if ./build/role-storm-sabotage/test - $(abspath tests/fake.clap) $(abspath tests/fake_synth.clap) > build/role-storm-sabotage/$$arm.log 2>&1; \
	        then echo "sabotage $$arm: the test did not go red"; grep -a '^SKIP role storm' build/role-storm-sabotage/$$arm.log; exit 1; fi; \
	    case $$arm in \
	    role) grep -aq 'contract: POST failed: !atomic_load.* omx_clap_host_take_role)' build/role-storm-sabotage/$$arm.log ;; \
	    answer) grep -aq 'contract: POST failed: atomic_load.* omx_clap_host_unpublish)' build/role-storm-sabotage/$$arm.log ;; \
	    lost) grep -aq 'contract: POST failed: st == OMX_CLAP_STOPPING .* omx_clap_host_unpublish)' build/role-storm-sabotage/$$arm.log ;; \
	    blind) grep -aq '^FAIL role storm: .* [1-9][0-9]* blocks ran after stop_processing' build/role-storm-sabotage/$$arm.log ;; \
	    esac || { echo "sabotage $$arm: red, and not on what it broke"; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the raw CLAP open a probe or an oracle runs, against the fake effect and the plugin whose init fails
test-raw: tests/clap_raw_test tests/fake.clap tests/fault-2.clap
	./tests/clap_raw_test $(abspath tests/fake.clap) $(abspath tests/fault-2.clap)

tests/clap_raw_test: tests/clap_raw_test.c include/omx-clap/raw.h tests/test_util.h
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -o $@ $< -ldl

# which bundles on an LV2 path the host opens for a URI: the manifest's spellings of it, the walk's order and stop
test-lv2-locate: tests/lv2_locate_test tests/param_contract_test
	./tests/lv2_locate_test

tests/lv2_locate_test: tests/lv2_locate_test.c src/lv2_locate.c src/lv2_locate.h tests/test_util.h
	$(CC) -Iinclude -Isrc $(PROTOCOL_CFLAGS) $(CFLAGS) -Werror -o $@ tests/lv2_locate_test.c src/lv2_locate.c -lm

# each arm goes red on the line that names it: never, no manifest is kept over a look; fresh, one is kept that was written
# just now; time, a file is taken for the same by its size alone; stale, the path is looked at once and never again
test-lv2-locate-sabotage: tests/lv2_locate_test.c src/lv2_locate.c src/lv2_locate.h tests/test_util.h
	rm -rf build/lv2-locate-sabotage
	for arm in never fresh time stale; do \
	    dir=build/lv2-locate-sabotage/$$arm; \
	    mkdir -p $$dir; \
	    case $$arm in \
	    never) line='FAIL kept: the second look opens none'; \
	        edit='s|m->state == MANIFEST_KEPT && m->ino|0 \&\& m->ino|' ;; \
	    fresh) line='FAIL kept: and at the next look again'; \
	        edit='s|(age > SETTLED_S .. age < -SETTLED_S)|1|' ;; \
	    time) line='FAIL kept: a manifest changed in place to one of the same length is read again'; \
	        edit='s|m->changed.tv_sec == st->st_ctim.tv_sec && m->changed.tv_nsec == st->st_ctim.tv_nsec|1|' ;; \
	    stale) line='FAIL kept: a bundle installed since is found, and it alone is read'; \
	        edit='s|^    memset(&look, 0, sizeof(look));|&\n    if (g_look.n) return 0;|' ;; \
	    esac; \
	    sed -e "$$edit" src/lv2_locate.c > $$dir/lv2_locate.c; \
	    if cmp -s src/lv2_locate.c $$dir/lv2_locate.c; then echo "sabotage $$arm changed nothing"; exit 1; fi; \
	    $(CC) -Iinclude -Isrc $(PROTOCOL_CFLAGS) $(CFLAGS) -o $$dir/test tests/lv2_locate_test.c $$dir/lv2_locate.c -lm || exit 1; \
	    if ./$$dir/test > $$dir/out.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -qF "$$line" $$dir/out.log || { echo "sabotage $$arm: no line that names it"; tail -5 $$dir/out.log; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# org.openmixer.panel-description/1 as include/omx-clap/ext.h declares it: omx-clap owns the layout, so
# tests/panel_abi_test.c pins the size and every member's offset itself. omx-plugins holds its copy to this tree's
# installed header (its make panel-abi); nothing here reads omx-plugins
# (the display kinds are a number here: omx-panel's panel domain owns their words and codes)
.PHONY: test-panel-abi
test-panel-abi: tests/panel_abi_test
	./tests/panel_abi_test

tests/panel_abi_test: tests/panel_abi_test.c include/omx-clap/ext.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -o $@ $<

# the panel words are omx-panel's (omx-panel/codes.h, omx-panel-contract): the scan's word and enumerator lookups,
# called, give the golden of tests/scan_panel_words_test.c. The sabotage arm builds the same test against a header of a
# temporary panel domain that lacks the word `knob`: it builds and the golden must be red (a code the header does not
# carry is named by nothing)
PANEL_CODES_INCLUDE ?=
.PHONY: test-panel-words
test-panel-words: tests/scan_panel_words_test
	./tests/scan_panel_words_test
	@d=$$(mktemp -d) && mkdir -p $$d/omx-panel && grep -v 'KNOB' $$(echo '#include <omx-panel/codes.h>' | $(CC) -E -x c $(PANEL_CODES_INCLUDE) - | sed -n 's/^# [0-9]* "\(.*omx-panel\/codes.h\)".*/\1/p' | head -1) > $$d/omx-panel/codes.h \
	  && $(CC) -I$$d -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -o $$d/t tests/scan_panel_words_test.c src/scan_panel.c src/abi_guard.S 2>/dev/null \
	  && if $$d/t >/dev/null 2>&1; then echo "FAIL sabotage: the golden passed over a panel header without knob"; rm -rf $$d; exit 1; else echo "ok   sabotage: the golden is red over a panel header without knob"; rm -rf $$d; fi

tests/scan_panel_words_test: tests/scan_panel_words_test.c src/scan_panel.c src/scan_panel.h include/omx-clap/ext.h src/abi_guard.S
	$(CC) -Iinclude -Isrc $(PANEL_CODES_INCLUDE) $(CLAP_CFLAGS) $(CFLAGS) -Werror -o $@ tests/scan_panel_words_test.c src/scan_panel.c src/abi_guard.S

# the parameter contract's SHA-256, canonical fingerprint and shortest decimals against answers computed elsewhere
test-param-contract: tests/param_contract_test
	./tests/param_contract_test

tests/param_contract_test: tests/param_contract_test.c src/param_contract.h include/omx-clap/ext.h include/omx-clap/param_unit_ids.h src/abi_guard.S
	$(CC) $(CLAP_CFLAGS) $(CRYPTO_CFLAGS) $(CFLAGS) -Werror -o $@ $< src/abi_guard.S $(CRYPTO_LIBS) -lm

# the preset file of docs/presets.md on its own: JSON both ways, values exact, unknown members kept, base64, load keys
.PHONY: test-preset-file
test-preset-file: tests/preset_file_test
	./tests/preset_file_test

tests/preset_file_test: tests/preset_file_test.c src/preset_file.c src/preset_file.h
	$(CC) $(CFLAGS) $(PROTOCOL_CFLAGS) -Werror -Iinclude -Isrc -o $@ tests/preset_file_test.c src/preset_file.c -lm

tests/msgring_test: tests/msgring_test.c include/omx-clap/msgring.h include/omx-clap/hosted_stage_limits.h
	$(CC) $(CFLAGS) -Werror -pthread -o $@ $<

# the live instances the control tick walks: tool ids ticked, adds and removals during a walk, ids reused; and the
# host's source walks that list and no table. The list is the control thread's alone (src/live_list.h)
test-live-list: tests/live_list_test
	./tests/live_list_test
	./tests/live_list_check.sh src/effects.c

tests/live_list_test: tests/live_list_test.c src/live_list.h
	$(CC) -Iinclude -Isrc $(CFLAGS) -Werror -o $@ $<

# the guards broken: a list that drops the tool ids, one that takes an id twice, a tick that walks the table, a
# reconcile of the named sizes that does
test-live-list-sabotage: tests/live_list_test.c src/live_list.h tests/live_list_check.sh src/effects.c
	mkdir -p build/live-list-sabotage
	for arm in tools dup idle reconcile direct; do \
	    cp src/live_list.h build/live-list-sabotage/live_list.h; cp src/effects.c build/live-list-sabotage/effects.c; \
	    case $$arm in \
	    tools) sed -i -e '/^static inline void live_add/,/^}/s|    const int at = live_index(list, id - 1);|&\n\n    if (id >= 9990)\n        return;|' build/live-list-sabotage/live_list.h ;; \
	    dup) sed -i -e '/^static inline void live_add/,/^}/{/ids\[at\] == id)/{N;s|.*|    if (0)\n        return;|}}' build/live-list-sabotage/live_list.h ;; \
	    idle) sed -i -e '/^void effects_idle(void)/,/^}/s|    LIVE_EACH_INSTANCE(i)|    for (i = 0; i < MAX_PLUGIN_INSTANCES; i++)|' build/live-list-sabotage/effects.c ;; \
	    reconcile) sed -i -e '/^static void chain_members_reconcile/,/^}/s|    for (i = 0; i < sizeof(g_named_slots).*|    for (i = 0; i < MAX_INSTANCES; i++)|' build/live-list-sabotage/effects.c ;; \
	    direct) sed -i -e '0,/effect_client_set(effect, NULL);/s||effect->jack_client = NULL;|' build/live-list-sabotage/effects.c ;; \
	    esac; \
	    if [ $$arm = tools ] || [ $$arm = dup ]; then \
	        ! cmp -s src/live_list.h build/live-list-sabotage/live_list.h || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	        $(CC) -Ibuild/live-list-sabotage -Iinclude -Isrc $(CFLAGS) -Werror -o build/live-list-sabotage/test $<; \
	        if ./build/live-list-sabotage/test > build/live-list-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	        grep -q '^FAIL' build/live-list-sabotage/$$arm.log || { echo "sabotage $$arm: no FAIL line"; exit 1; }; \
	    else \
	        ! cmp -s src/effects.c build/live-list-sabotage/effects.c || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	        if ./tests/live_list_check.sh build/live-list-sabotage/effects.c > build/live-list-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: check stayed green"; exit 1; fi; \
	        grep -q '^FAIL' build/live-list-sabotage/$$arm.log || { echo "sabotage $$arm: no FAIL line"; exit 1; }; \
	    fi; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the order a chain with a port for each member runs in, from its links: named cases, then drawn ones held to the contract
test-rack-order: tests/rack_order_test
	./tests/rack_order_test

tests/rack_order_test: tests/rack_order_test.c src/rack_order.c src/rack_order.h
	$(CC) -Iinclude -Isrc $(PROTOCOL_CFLAGS) $(CFLAGS) -Werror -o $@ tests/rack_order_test.c src/rack_order.c

# its rules broken: links read one step deep, a loop's follower placed ahead of it, links not read at all
test-rack-order-sabotage: tests/rack_order_test.c src/rack_order.c src/rack_order.h
	mkdir -p build/rack-order-sabotage
	for arm in shallow loop blind; do \
	    stuck='s|OMXC_POST(found < n);|if (found == n) for (found = 0; !(left >> found \& 1); ) found++;|'; \
	    case $$arm in \
	    shallow) e="$$stuck"'; s|^        close_links(before, n);||; s|^static void close_links|__attribute__((unused)) &|' ;; \
	    loop) e='s| \&\& !(before\[k\] >> i \& 1))|)|; '"$$stuck" ;; \
	    blind) e='s|left >> k \& 1 \&\& feeds\[i\] >> k \& 1|0|' ;; \
	    esac; \
	    sed -e "$$e" src/rack_order.c > build/rack-order-sabotage/rack_order.c; \
	    ! cmp -s src/rack_order.c build/rack-order-sabotage/rack_order.c || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    $(CC) -Iinclude -Isrc $(PROTOCOL_CFLAGS) $(CFLAGS) -o build/rack-order-sabotage/test $< build/rack-order-sabotage/rack_order.c || exit 1; \
	    if ./build/rack-order-sabotage/test > build/rack-order-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q '^FAIL' build/rack-order-sabotage/$$arm.log || { echo "sabotage $$arm: no FAIL line"; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the work of a host kept waiting (src/wait_ready.h): never once somebody came, once and apart when nobody does, done at the end
test-wait-ready: tests/wait_ready_test
	./tests/wait_ready_test

tests/wait_ready_test: tests/wait_ready_test.c src/wait_ready.c src/wait_ready.h
	$(CC) -Iinclude -Isrc $(PROTOCOL_CFLAGS) $(CFLAGS) -Werror -o $@ tests/wait_ready_test.c src/wait_ready.c -lpthread

# its rules broken: the work done although somebody came, done at once, not waited for at the end
test-wait-ready-sabotage: tests/wait_ready_test.c src/wait_ready.c src/wait_ready.h
	mkdir -p build/wait-ready-sabotage
	for arm in anyway at-once not-joined; do \
	    case $$arm in \
	    anyway) e='s|    if (!over)|    if (1)|' ;; \
	    at-once) e='s|!g_wait.over \&\& !late|0|; s|OMXC_POST(over .. late);|(void)late;|' ;; \
	    not-joined) e='s|pthread_join(g_wait.thread, NULL)|pthread_detach(g_wait.thread)|' ;; \
	    esac; \
	    sed -e "$$e" src/wait_ready.c > build/wait-ready-sabotage/wait_ready.c; \
	    ! cmp -s src/wait_ready.c build/wait-ready-sabotage/wait_ready.c || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    $(CC) -Iinclude -Isrc $(PROTOCOL_CFLAGS) $(CFLAGS) -o build/wait-ready-sabotage/test $< build/wait-ready-sabotage/wait_ready.c -lpthread || exit 1; \
	    if ./build/wait-ready-sabotage/test > build/wait-ready-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q '^FAIL' build/wait-ready-sabotage/$$arm.log || { echo "sabotage $$arm: no FAIL line"; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the state root a host enters at start (src/state_root.h, #2): made at 0700 (an existing, looser one brought to it as
# well), a dead instance's lv2-<pid>-<n> directories and .saved copies pruned, the process's cwd moved into it. The
# test makes its roots under build/ (mkdtemp), so build/ is an order-only prerequisite: made, never a reason to rerun
test-state-root: tests/state_root_test | build
	./tests/state_root_test

build:
	mkdir -p $@

tests/state_root_test: tests/state_root_test.c src/state_root.h
	$(CC) -Iinclude -Isrc $(CFLAGS) -Werror -o $@ $<

# the guards broken: a pid check that calls everything dead, a chmod dropped, a prune turned no-op
test-state-root-sabotage: tests/state_root_test.c src/state_root.h
	mkdir -p build/state-root-sabotage
	for arm in nokill nochmod noprune; do \
	    cp src/state_root.h build/state-root-sabotage/state_root.h; \
	    case $$arm in \
	    nokill) sed -i -e '/^static inline int state_root_pid_dead/,/^}/s|return pid > 0 && kill.*|return pid > 0;|' build/state-root-sabotage/state_root.h ;; \
	    nochmod) sed -i -e '/chmod(root, 0700);/d' build/state-root-sabotage/state_root.h ;; \
	    noprune) sed -i -e 's@nftw(path, state_root_remove_one, 16, FTW_DEPTH | FTW_PHYS);@(void)path;@' build/state-root-sabotage/state_root.h ;; \
	    esac; \
	    ! cmp -s src/state_root.h build/state-root-sabotage/state_root.h || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    $(CC) -Ibuild/state-root-sabotage -Iinclude -Isrc $(CFLAGS) -Werror -o build/state-root-sabotage/test $<; \
	    if ./build/state-root-sabotage/test > build/state-root-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q '^FAIL' build/state-root-sabotage/$$arm.log || { echo "sabotage $$arm: no FAIL line"; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the audio thread's half of the MIDI 2.0 input (plugin-hostd#363), closed form: a packet's place in its cycle, JACK's
# microseconds to a frame, and the ring drained into the one note layer, a per-note bend on its note id at its frame
test-ump-input: tests/ump_input_test
	./tests/ump_input_test

tests/ump_input_test: tests/ump_input_test.c src/ump_input.h include/omx-clap/msgring.h include/omx-clap/stage.h include/omx-clap/hosted_stage.h src/abi_guard.S
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror $(WRAP_ALLOC) -o $@ $< src/abi_guard.S -lm

# the xrun count a worker reports (#371): what is due and when, and the count JACK's thread and the control thread share
test-xrun-report: tests/xrun_report_test
	./tests/xrun_report_test

tests/xrun_report_test: tests/xrun_report_test.c src/xrun_report.h
	$(CC) -Iinclude -Isrc $(CFLAGS) -Werror -pthread -o $@ $<

# the MIDI 2.0 input's guards (plugin-hostd#363), each broken in a copy of include/omx-clap/stage.h and t_ump of
# tests/clap_stage_test.c seen red: a per-note expression that loses its note id, a velocity cut to 7 bits, a 32-bit
# controller a MIDI 2.0 port is handed cut through MIDI 1.0, the downgrade sending a velocity that reads 0 (a note off),
# a per-note bend moved off its frame, and message type 2 reading its data byte other than JACK MIDI's bytes
test-ump-sabotage: tests/clap_stage_test.c include/omx-clap/stage.h include/omx-clap/hosted_stage.h src/abi_guard.S
	mkdir -p build/ump-sabotage/omx-clap
	for arm in id velocity controller downgrade frame mt2; do \
	    case $$arm in \
	    id) sed -e 's|held >= 0 ? held : -1, (int16_t)channel, (int16_t)key, value|held >= 0 ? -1 : -1, (int16_t)channel, (int16_t)key, value|' include/omx-clap/stage.h ;; \
	    velocity) sed -e 's|(double)(w\[1\] >> 16) / 65535.0|(double)(w[1] >> 25) / 127.0|' include/omx-clap/stage.h ;; \
	    controller) sed -e 's|== CLAP_NOTE_DIALECT_MIDI2 \&\&$$|== CLAP_NOTE_DIALECT_MIDI2 \&\& s->n_notes > 999 \&\&|' include/omx-clap/stage.h ;; \
	    downgrade) sed -e 's|v7 ? v7 : 1u|v7|' include/omx-clap/stage.h ;; \
	    frame) sed -e 's|omx_clap_ump_note_expr(s, n, time, CLAP_NOTE_EXPRESSION_TUNING|omx_clap_ump_note_expr(s, n, 0, CLAP_NOTE_EXPRESSION_TUNING|' include/omx-clap/stage.h ;; \
	    mt2) sed -e 's|(uint8_t)(words\[0\] \& 0x7fu) }|(uint8_t)(words[0] \& 0x3fu) }|' include/omx-clap/stage.h ;; \
	    esac > build/ump-sabotage/omx-clap/stage.h; \
	    ! cmp -s include/omx-clap/stage.h build/ump-sabotage/omx-clap/stage.h || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    rm -f build/ump-sabotage/test; \
	    $(CC) -Ibuild/ump-sabotage -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror $(WRAP_ALLOC) -o build/ump-sabotage/test $< src/abi_guard.S -lm || \
	        { echo "sabotage $$arm: the copy did not build"; exit 1; }; \
	    if ./build/ump-sabotage/test > build/ump-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q '^FAIL tests/clap_stage_test.c' build/ump-sabotage/$$arm.log || { echo "sabotage $$arm: no FAIL line"; exit 1; }; \
	    echo "sabotage $$arm: red as it should ($$(grep -c '^FAIL' build/ump-sabotage/$$arm.log) FAIL lines)"; \
	done

# the dry of a mono output is the fold of its inputs, (L+R)/2 (omx_clap_dry_fold): each arm breaks it in a copy of stage.h
# and tests/clap_stage_test goes red on its dry mono checks: the gain 1 (L+R, the old level), the wide path's dry the
# first input alone, the ring fed the first input (the delayed dry), the two-leg lane never folded, omx_clap_io_lane's
# one leg the first input
test-dry-fold-sabotage: tests/clap_stage_test.c include/omx-clap/stage.h include/omx-clap/hosted_stage.h src/abi_guard.S
	mkdir -p build/dry-fold-sabotage/omx-clap
	for arm in gain left ring lane io; do \
	    case $$arm in \
	    gain) sed -e 's|const float gain = 1.0f / (float)n_in;|const float gain = 1.0f;|' include/omx-clap/stage.h ;; \
	    left) sed -e 's|omx_clap_dry_fold(ins, n_in, outs\[0\], 0u, n);|memcpy(outs[0], ins[0], n * sizeof(float));|' include/omx-clap/stage.h ;; \
	    ring) sed -e 's|omx_clap_dry_fold(ins, n_in, held, done, m);|memcpy(held, ins[0] + done, m * sizeof(float));|' include/omx-clap/stage.h ;; \
	    lane) sed -e 's|return r != NULL \&\& r == s->h.out_r \&\&|return r != NULL \&\& r == NULL \&\&|' include/omx-clap/stage.h ;; \
	    io) sed -e 's|omx_clap_dry_fold(inputs, s->h.n_in, outputs\[0\], 0u, n);|memcpy(outputs[0], inputs[0], n * sizeof(float));|' include/omx-clap/stage.h ;; \
	    esac > build/dry-fold-sabotage/omx-clap/stage.h; \
	    ! cmp -s include/omx-clap/stage.h build/dry-fold-sabotage/omx-clap/stage.h || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    rm -f build/dry-fold-sabotage/test; \
	    $(CC) -Ibuild/dry-fold-sabotage -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror $(WRAP_ALLOC) -o build/dry-fold-sabotage/test $< src/abi_guard.S -lm || \
	        { echo "sabotage $$arm: the copy did not build"; exit 1; }; \
	    if ./build/dry-fold-sabotage/test > build/dry-fold-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q '^FAIL tests/clap_stage_test.c.*dry mono' build/dry-fold-sabotage/$$arm.log || { echo "sabotage $$arm: no dry mono FAIL line"; exit 1; }; \
	    echo "sabotage $$arm: red as it should ($$(grep -c '^FAIL' build/dry-fold-sabotage/$$arm.log) FAIL lines)"; \
	done

# a release that comes while the plugin is out of processing waits for the next block (omx_clap_notes_end): each arm breaks
# it in a copy of stage.h and tests/clap_stage_test goes red on t_releases_wait: every note forgotten, every note kept,
# the kept ones left at their frame, kept after a block that ran too, and each body without it
test-releases-sabotage: tests/clap_stage_test.c include/omx-clap/stage.h include/omx-clap/hosted_stage.h src/abi_guard.S
	mkdir -p build/releases-sabotage/omx-clap
	for arm in forget all frame twice run ports direct; do \
	    case $$arm in \
	    forget) sed -e 's|if (!omx_clap_note_is_release(\&s->notes\[i\]))|if (1)|' include/omx-clap/stage.h ;; \
	    all) sed -e 's|if (!omx_clap_note_is_release(\&s->notes\[i\]))|if (0)|' include/omx-clap/stage.h ;; \
	    frame) sed -e 's|s->notes\[kept++\].header.time = 0;|kept++;|' include/omx-clap/stage.h ;; \
	    twice) sed -e 's/n = st == OMX_CLAP_PROCESSING || st == OMX_CLAP_STOPPING ? 0u : s->n_notes;/n = s->n_notes; (void)st;/' include/omx-clap/stage.h ;; \
	    run) sed -e '/^static inline void omx_clap_run_transport_status/,/^}/s|omx_clap_notes_end(s);|s->n_notes = s->n_sysex = 0;|' include/omx-clap/stage.h ;; \
	    ports) sed -e '/^static inline void omx_clap_run_ports_transport/,/^}/s|omx_clap_notes_end(s);|s->n_notes = s->n_sysex = 0;|' include/omx-clap/stage.h ;; \
	    direct) sed -e '/^static inline int omx_clap_run_direct_status/,/^}/s|omx_clap_notes_end(s);|s->n_notes = s->n_sysex = 0;|' include/omx-clap/stage.h ;; \
	    esac > build/releases-sabotage/omx-clap/stage.h; \
	    ! cmp -s include/omx-clap/stage.h build/releases-sabotage/omx-clap/stage.h || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    rm -f build/releases-sabotage/test; \
	    $(CC) -Ibuild/releases-sabotage -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror $(WRAP_ALLOC) -o build/releases-sabotage/test $< src/abi_guard.S -lm || \
	        { echo "sabotage $$arm: the copy did not build"; exit 1; }; \
	    if ./build/releases-sabotage/test > build/releases-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q '^FAIL tests/clap_stage_test.c.*: run[a-z_]*: ' build/releases-sabotage/$$arm.log || { echo "sabotage $$arm: no FAIL line of the releases"; exit 1; }; \
	    echo "sabotage $$arm: red as it should ($$(grep -c '^FAIL' build/releases-sabotage/$$arm.log) FAIL lines)"; \
	done

# the sabotage of each guard: a report with no once-a-second limit, one that writes a count already written, one that
# loses a count to a plain increment: each reds the test. The plain increment is a load, the test's rendezvous and a
# store, so the test forces the interleaving that loses a note instead of hoping the scheduler finds it
test-xrun-report-sabotage: tests/xrun_report_test.c src/xrun_report.h
	mkdir -p build/xrun-report-sabotage
	for arm in rate repeat atomic; do \
	    case $$arm in \
	    rate) sed -e 's|now_ms - report->written_at_ms < XRUN_REPORT_MIN_INTERVAL_MS|now_ms == (uint64_t)-1|' src/xrun_report.h ;; \
	    repeat) sed -e 's|if (seen == report->written)|if (0)|' src/xrun_report.h ;; \
	    atomic) sed -e 's|atomic_fetch_add_explicit(&report->count, 1, memory_order_relaxed);|uint_fast64_t seen = atomic_load_explicit(\&report->count, memory_order_relaxed); xrun_report_test_interleave(); atomic_store_explicit(\&report->count, seen + 1, memory_order_relaxed);|' src/xrun_report.h ;; \
	    esac > build/xrun-report-sabotage/xrun_report.h; \
	    ! cmp -s src/xrun_report.h build/xrun-report-sabotage/xrun_report.h || { echo "sabotage $$arm changed nothing"; exit 1; }; \
	    $(CC) -Ibuild/xrun-report-sabotage $(CFLAGS) -Werror -pthread -o build/xrun-report-sabotage/test $<; \
	    if ./build/xrun-report-sabotage/test > build/xrun-report-sabotage/$$arm.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q '^FAIL' build/xrun-report-sabotage/$$arm.log || { echo "sabotage $$arm: no FAIL line"; exit 1; }; \
	    [ $$arm != atomic ] || grep -q '^FAIL two notes whose load and store interleave' build/xrun-report-sabotage/$$arm.log || \
	        { echo "sabotage atomic: the forced interleaving did not red"; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the host's clap.gui with no display (tests/window_test.c), src/window.c compiled into the test without xcb: the
# plugin's request_show before it has a window answers false and makes none (#230); an embedded window's plugin is given
# its output's scale again on the tick after a display says it may have changed, only when it did, a floating one's
# never (#229)
WINDOW_TEST_CC = $(CC) -Iinclude -Isrc $(INCS) $(CFLAGS) -Werror

test-window: tests/window_test
	./tests/window_test

tests/window_test: tests/window_test.c src/window.c src/window.h include/omx-clap/host.h $(CORE_SO)
	$(WINDOW_TEST_CC) -o $@ $< $(CORE_LINK_TEST) -ldl -lpthread -lm

# the sabotage of each, in a copy of src/window.c: request_show answering true with no window, the tick that never gives
# the scale again, a floating window given one, an unchanged scale given again, a window the plugin destroyed whose gui
# the host does not, the windows of a lost display kept: each reds the test on its own line
test-window-sabotage: tests/window_test.c src/window.c src/window.h include/omx-clap/host.h $(CORE_SO)
	rm -rf build/window-sabotage
	for arm in show rescale floating unchanged destroyed lost; do \
	    dir=build/window-sabotage/$$arm; mkdir -p $$dir/src $$dir/tests; \
	    cp src/window.c src/window.h $$dir/src/; cp tests/window_test.c $$dir/tests/; \
	    case $$arm in \
	    show) sed -i -e '/^static bool host_request_show/,/^}/ s#^        return false;$$#        return true;#' $$dir/src/window.c; \
	        want="FAIL request_show before the plugin has a window answers false" ;; \
	    rescale) sed -i -e 's#^    if (g_scale_moved)$$#    if (0)#' $$dir/src/window.c; \
	        want="FAIL the output's scale became 2.0 and a display said so" ;; \
	    floating) sed -i -e 's#^    if (w->floating || !w->api->scale#    if (!w->api->scale#' $$dir/src/window.c; \
	        want="FAIL a floating window's plugin is never given a scale" ;; \
	    unchanged) sed -i -e 's#^    if (!(scale > 0.0) || scale == w->scale)$$#    if (!(scale > 0.0))#' $$dir/src/window.c; \
	        want="FAIL a display said it moved and the scale is still 2.0" ;; \
	    destroyed) sed -i -e '/^static void window_requests/,/^}/ s#^            window_drop(w);$$#            w->created = 0, atomic_store(\&w->in, NULL), (*w->api->open)--;#' $$dir/src/window.c; \
	        want="FAIL closed and destroyed: the plugin's gui destroyed once" ;; \
	    lost) sed -i -e '/^void window_idle/,/^}/ s#^    windows_lost();$$#    ;#' $$dir/src/window.c; \
	        want="FAIL the display is lost: both its windows' plugins have their gui destroyed" ;; \
	    esac; \
	    ! cmp -s src/window.c $$dir/src/window.c || { echo "FAIL the $$arm sabotage changed nothing"; exit 1; }; \
	    $(WINDOW_TEST_CC) -o $$dir/test $$dir/tests/window_test.c $(CORE_LINK_TEST) -ldl -lpthread -lm || exit 1; \
	    ! ./$$dir/test > $$dir/log 2>&1 || { echo "FAIL the $$arm sabotage left the test green"; exit 1; }; \
	    grep -q -F "$$want" $$dir/log || { echo "FAIL the $$arm sabotage did not red: $$want"; cat $$dir/log; exit 1; }; \
	    echo "ok   the $$arm sabotage reds: $$want"; \
	done

# the host's read of a plugin's held meters (docs/meters.md), through the host's own effects.c, which the test includes: a
# burst between two reads reaches output_set for a plugin that holds and is missed, and named unheld, for one that does
# not; a reduction recovers by elapsed time; the clip word stays lit until cleared; a stopped monitor, and one whose
# connection ended, is read zero times
EFFECTS_METER_LINK = src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CRYPTO_LIBS) $(CORE_LINK) $(PROTOCOL_LIBS) \
    $(PIN_LIBS) $(LDFLAGS) $(LIBS) $(X11_LIBS) $(ALSA_LIBS)
EFFECTS_METER_CC = $(CC) -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(INCS) $(CFLAGS) -Werror

test-effects-meter: tests/effects_meter_test
	./tests/effects_meter_test

tests/effects_meter_test: tests/effects_meter_test.c src/effects.c src/effects.h src/meter_reader.h include/omx-clap/host.h tests/test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -o $@ $< $(EFFECTS_METER_LINK)

# a CLAP parameter named by its contract's symbol as well as its id (param_get, param_set, param_info and the curve verbs'
# reads), through the host's own effects.c, against tests/fake.clap's passthrough
test-effects-param-symbol: tests/effects_param_symbol_test tests/fake.clap
	./tests/effects_param_symbol_test tests/fake.clap

tests/effects_param_symbol_test: tests/effects_param_symbol_test.c src/effects.c src/effects.h include/omx-clap/host.h tests/test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -o $@ $< $(EFFECTS_METER_LINK)

# a tick that waits for no block, a control read beside another's write, a preset loaded with no block dry (plugin-hostd#198),
# through the host's own effects.c, against the LV2 fixture
test-effects-scene-load: tests/effects_scene_load_test build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
	./tests/effects_scene_load_test build/lv2/omx-host-fixture.lv2

tests/effects_scene_load_test: tests/effects_scene_load_test.c src/effects.c src/effects.h src/slot_table.h include/omx-clap/host.h tests/test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -o $@ $< $(EFFECTS_METER_LINK)

# the instances' table in a process whose memory is locked: a slot nobody opened takes no memory and cannot be written
test-slot-table: tests/slot_table_test
	./tests/slot_table_test

tests/slot_table_test: tests/slot_table_test.c src/slot_table.h
	$(CC) -Isrc $(PROTOCOL_CFLAGS) $(CFLAGS) -Werror -o $@ $<

# a state_save or a preset_save without room on the disk leaves the file of the save before, through the host's own effects.c
test-effects-file-replace: tests/effects_file_replace_test tests/fake_state.clap
	rm -rf build/effects-file-replace && mkdir -p build/effects-file-replace
	./tests/effects_file_replace_test $(abspath tests/fake_state.clap) $(abspath build/effects-file-replace)

tests/effects_file_replace_test: tests/effects_file_replace_test.c src/effects.c src/effects.h include/omx-clap/host.h tests/test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -o $@ $< $(EFFECTS_METER_LINK)

# a transport that plays for hours: the loop wakes for its anchor and the tick moves it on, through the host's own effects.c
test-effects-transport: tests/effects_transport_test
	./tests/effects_transport_test

tests/effects_transport_test: tests/effects_transport_test.c src/effects.c src/effects.h src/host_transport.h include/omx-clap/host.h tests/test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -o $@ $< $(EFFECTS_METER_LINK)

# deadline: the loop is not woken for the anchor; tick: the tick does not move it; publish: the audio threads are not told
test-effects-transport-sabotage: tests/effects_transport_test
	@rm -rf build/effects-transport-sabotage
	@set -e; for arm in deadline tick publish; do \
	    dir=build/effects-transport-sabotage/$$arm; mkdir -p $$dir/src $$dir/tests; \
	    cp src/*.h src/effects.c $$dir/src/; cp tests/effects_transport_test.c tests/test_util.h tests/test_instances.h $$dir/tests/; \
	    case $$arm in \
	    deadline) sed -i -e 's|if (g_intent.rolling && transport_clock(&frame, &rate))|if (0 \&\& transport_clock(\&frame, \&rate))|' $$dir/src/effects.c; want='FAIL one that plays has a deadline' ;; \
	    tick) sed -i -e 's|^    transport_idle();$$|    (void)transport_idle;|' $$dir/src/effects.c; want='FAIL the tick moved it' ;; \
	    publish) sed -i -e '/^static void transport_idle/,/^}/ s|host_transport_publish(&g_transport, &g_intent);|(void)now;|' $$dir/src/effects.c; want='FAIL after 13 hours they are on beat' ;; \
	    esac; \
	    if cmp -s src/effects.c $$dir/src/effects.c; then echo "sabotage $$arm changed nothing"; exit 1; fi; \
	    $(CC) -I$$dir/src -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(INCS) $(CFLAGS) -Werror -o $$dir/test $$dir/tests/effects_transport_test.c $(EFFECTS_METER_LINK) || exit 1; \
	    if ./$$dir/test > $$dir/out.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q "^$$want" $$dir/out.log || { echo "sabotage $$arm: not the line it names"; cat $$dir/out.log; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# an LV2 add reads its own plugin's description and no other of the bundle's, through the host's own effects.c
test-effects-lv2-add-reads: tests/effects_lv2_add_reads_test build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
	rm -rf build/effects-lv2-add-reads && mkdir -p build/effects-lv2-add-reads
	./tests/effects_lv2_add_reads_test build/lv2 build/effects-lv2-add-reads

tests/effects_lv2_add_reads_test: tests/effects_lv2_add_reads_test.c src/effects.c src/effects.h include/omx-clap/host.h include/omx-clap/lv2.h lv2/tests/lv2_test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -Ilv2/tests -o $@ $< $(EFFECTS_METER_LINK)

# each arm goes red on the line that names it: whole, the entry describes every plugin of the bundle, as it did; twice, a
# plugin that is listed is listed again; any, a bundle without the plugin answers for it
test-effects-lv2-add-reads-sabotage: tests/effects_lv2_add_reads_test.c src/effects.c lv2/clap/lv2_clap.c build/lv2/omx-host-fixture.lv2/omx-host-fixture.so $(CORE_SO) $(LV2_LIB) src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(PROTOCOL_LIB)
	rm -rf build/effects-lv2-add-reads-sabotage
	for arm in whole twice any; do \
	    dir=build/effects-lv2-add-reads-sabotage/$$arm; \
	    mkdir -p $$dir/work; \
	    case $$arm in \
	    whole) line="FAIL and the add opens 0 files of the bundle's other plugins"; \
	        edit='s|^    listed = slot_list(slot, uri);|    slot_list(slot, NULL); listed = slot_list(slot, uri);|' ;; \
	    twice) line='FAIL it lists the 40 others, each with its name and its class'; \
	        edit='s|^        if (slot_descriptor(slot, of))|        if (0)|' ;; \
	    any) line='contract: POST failed: !uri || slot_descriptor(slot, uri)'; \
	        edit='s|^    return found ? 0 : 1;|    return 0;|' ;; \
	    esac; \
	    sed -e "$$edit" lv2/clap/lv2_clap.c > $$dir/lv2_clap.c; \
	    if cmp -s lv2/clap/lv2_clap.c $$dir/lv2_clap.c; then echo "sabotage $$arm changed nothing"; exit 1; fi; \
	    $(CC) -Ilv2/clap -Iinclude -Isrc -Ilv2/core -DOMX_ABI_LV2 $(LV2_CFLAGS) $(CFLAGS) -c -o $$dir/lv2_clap.o $$dir/lv2_clap.c || exit 1; \
	    $(EFFECTS_METER_CC) -Ilv2/tests -o $$dir/test tests/effects_lv2_add_reads_test.c $$dir/lv2_clap.o $(EFFECTS_METER_LINK) || exit 1; \
	    if ./$$dir/test build/lv2 $$dir/work > $$dir/out.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -qF "$$line" $$dir/out.log || { echo "sabotage $$arm: no line that names it"; tail -5 $$dir/out.log; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# a preset loaded by its URI opens that preset's file alone, whatever the bundle holds, through the host's own effects.c with
# the lilv that counts the files it reads (build/lv2/lilv-count.so); the listing still reads each one for its label
test-effects-preset-find: tests/effects_preset_find_test build/lv2/lilv-count.so build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
	rm -rf build/effects-preset-find && mkdir -p build/effects-preset-find
	./tests/effects_preset_find_test build/lv2 build/effects-preset-find

tests/effects_preset_find_test: tests/effects_preset_find_test.c src/effects.c src/effects.h include/omx-clap/host.h include/omx-clap/lv2.h lv2/tests/lv2_test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -Ilv2/tests -o $@ $< $(EFFECTS_METER_LINK)

# each arm goes red on the line that names it: reads, the walk by URI reads each preset's file, as the listing it replaced
# did; link, the key compared as it came, its directory not resolved; labels, the listing gives a preset's URI for its label;
# again, no file is kept from a load; changed, a kept file is taken as it was; asked, the world is asked at every load;
# bundles, it is not asked when a bundle came since; bound, the kept files are never let go;
# ahead, no preset is made ahead of a load; pause, one is made while commands come; due, no tick is asked for them; room, they
# take more than half the bound; large, a large file is read ahead;
# nothing, a preset whose file is gone is taken as an empty state: the postcondition of lv2_plugin_preset_text stops it
test-effects-preset-find-sabotage: tests/effects_preset_find_test.c src/effects.c lv2/core/lv2_world.c build/lv2/lilv-count.so build/lv2/omx-host-fixture.lv2/omx-host-fixture.so $(CORE_SO) $(LV2_LIB) src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(PROTOCOL_LIB)
	rm -rf build/effects-preset-find-sabotage
	for arm in reads link labels again changed bound made asked bundles madebound nothing ahead pause due room large; do \
	    dir=build/effects-preset-find-sabotage/$$arm; \
	    mkdir -p $$dir/src $$dir/tests $$dir/work; \
	    cp src/*.h src/effects.c lv2/core/lv2_world.c $$dir/src/; cp tests/effects_preset_find_test.c tests/test_instances.h $$dir/tests/; \
	    case $$arm in \
	    reads) line='a preset by a file: URI through a link: 1 preset files read'; \
	        sed -i -e 's|^            walked++;|            L.lilv_world_load_resource(g.world, preset); walked++;|' $$dir/src/lv2_world.c ;; \
	    link) line='a preset by a file: URI through a link: the load answers'; \
	        sed -i -e 's|^        lv2_uri_canonical(key, want, sizeof(want));|        snprintf(want, sizeof(want), "%s", key);|' $$dir/src/effects.c ;; \
	    labels) line='every one of them with its label'; \
	        sed -i -e 's|^        label = first_string(labels);|        label = NULL;|' $$dir/src/lv2_world.c ;; \
	    again) line='the first large file again: 0 preset files read'; \
	        sed -i -e 's/^    keep = all \&\& bytes/    keep = 0 \&\& bytes/' $$dir/src/lv2_world.c ;; \
	    changed) line='a preset whose file changed: the gain is'; \
	        sed -i -e 's/^    same = a->dev == b->dev.*/    same = 1 ||/' $$dir/src/lv2_world.c ;; \
	    bound) line='the first large file, let go for the second: 1 preset files read'; \
	        sed -i -e 's/^            preset_files_trim(bytes, PRESET_FILES_KEPT_MAX_BYTES);/            ;/' $$dir/src/lv2_world.c ;; \
	    made) line='a kept preset after another bundle: no state made again'; \
	        sed -i -e 's/^    made = all \&\& files/    made = 0 \&\& files/' $$dir/src/lv2_world.c ;; \
	    asked) line='the first preset again: the world is not asked'; \
	        sed -i -e 's/^    if (same)$$/    if (0)/' $$dir/src/lv2_world.c ;; \
	    bundles) line='a kept preset after another bundle: the world is asked again'; \
	        sed -i -e 's/ && (.at)->loads == g.loads ?/ ?/' $$dir/src/lv2_world.c ;; \
	    madebound) line='the second long state, let go for the third: made again'; \
	        sed -i -e 's/^        presets_made_trim(PRESETS_MADE_MAX_BYTES - bytes);/        ;/' $$dir/src/lv2_world.c ;; \
	    ahead) line='made ahead: 32 presets, one a tick'; \
	        sed -i -e 's/^            free(lv2_plugin_preset_text(.*/            ;/' $$dir/src/lv2_world.c ;; \
	    pause) line='made ahead: none is made just after a command'; \
	        sed -i -e 's/^    if (presets_wait_ms() > 0)/    if (0)/' $$dir/src/effects.c ;; \
	    due) line='made ahead: a tick is due for them'; \
	        sed -i -e 's/^    if (presets_left(effect))/    if (0)/' $$dir/src/effects.c ;; \
	    room) line='long states ahead: made up to half the bound'; \
	        sed -i -e 's/ || presets_made_bytes() >= PRESETS_READY_MAX_BYTES)/)/' $$dir/src/lv2_world.c ;; \
	    large) line='large files: left to their first load'; \
	        sed -i -e 's/ && preset_files_bytes(files) <= PRESET_READY_FILES_MAX_BYTES)/)/' $$dir/src/lv2_world.c ;; \
	    nothing) line='contract: POST failed: !out || (out.0. && (holds'; \
	        sed -i -e 's/^    if (!holds \&\& (/    if (0 \&\& (/' $$dir/src/lv2_world.c ;; \
	    esac; \
	    if cmp -s src/effects.c $$dir/src/effects.c && cmp -s lv2/core/lv2_world.c $$dir/src/lv2_world.c; then echo "sabotage $$arm changed nothing"; exit 1; fi; \
	    $(CC) -Iinclude -Isrc -Ilv2/core -DOMX_ABI_LV2 $(LV2_CFLAGS) $(CFLAGS) -Wno-unused-function -c -o $$dir/lv2_world.o $$dir/src/lv2_world.c || exit 1; \
	    $(CC) -I$$dir/src -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(INCS) $(CFLAGS) -Ilv2/tests -o $$dir/test $$dir/tests/effects_preset_find_test.c $$dir/lv2_world.o $(EFFECTS_METER_LINK) || exit 1; \
	    if ./$$dir/test build/lv2 $$dir/work > $$dir/out.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q -e "^FAIL $$line" -e "^$$line" $$dir/out.log || { echo "sabotage $$arm: no FAIL line that names it"; grep '^FAIL' $$dir/out.log; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the words of the host's own verbs are plugin-hostd-protocol's: track_info's name, and the quoted words of the replies, read back
# by strarr_split; through the host's own main.c and effects.c
test-host-words: tests/host_words_test
	./tests/host_words_test

tests/host_words_test: tests/host_words_test.c src/main.c src/effects.c src/effects.h src/host_verbs.h src/layout_pin.h tests/test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -Wno-missing-field-initializers -o $@ $< $(EFFECTS_METER_LINK)

# every number of the host and of the scanner, in and out, when a plugin gives the process a language with a decimal comma
# (tests/host_numbers_test.c over the host's own two ports, tests/host_numbers.sh). Exit 2, NOT RUN, where the machine can
# make no such language
HOST_NUMBERS_NEEDS = tests/fake_mover.clap tests/fake_curve.clap build/lv2/omx-held-fixture.lv2/omx-held-fixture.so $(SCAN_PROG)
# the scanner reads the scan domain at start-up: this tree's, installed or not
test-host-numbers test-host-numbers-sabotage: export OMX_CONTRACT_PATH = $(abspath contract.d)
test-host-numbers: tests/host_numbers_test $(HOST_NUMBERS_NEEDS)
	sh tests/host_numbers.sh $(PROTOCOL_COMMA) ./tests/host_numbers_test ./$(SCAN_PROG)

tests/host_numbers_test: tests/host_numbers_test.c src/main.c src/effects.c src/effects.h src/host_verbs.h src/layout_pin.h tests/test_util.h src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(LV2_LIB) $(CORE_SO) $(PROTOCOL_LIB)
	$(EFFECTS_METER_CC) -Wno-missing-field-initializers -o $@ $< $(EFFECTS_METER_LINK)

# the sabotage: a numbers.h that reads and prints in the process's language, given to one source at a time, each whose
# numbers the test asks for; each reds the test on a line that names it. Both programs are linked from their objects here,
# the core's with them, so that the arm's object stands in the place of the good one
NUMBERS_ARMS = tests/host_numbers_test src/preset_file src/clap_host lv2/clap/lv2_clap src/scan src/scan_fields
NUMBERS_ARM_CC = $(CC) -Ibuild/host-numbers-sabotage/include -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(DOMAIN_CFLAGS) $(INCS) $(CFLAGS)
NUMBERS_OBJ = src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o src/lv2_locate.o $(LV2_CORE_OBJ) $(LV2_CLAP_OBJ) $(CORE_OBJ)
NUMBERS_LIBS = $(CRYPTO_LIBS) $(PROTOCOL_LIBS) $(PIN_LIBS) $(DOMAIN_LIBS) $(LDFLAGS) $(LIBS) $(X11_LIBS) $(ALSA_LIBS)
test-host-numbers-sabotage: $(HOST_NUMBERS_NEEDS) $(NUMBERS_OBJ) $(SCAN_OBJ) $(PROTOCOL_LIB) tests/host_numbers_test.c src/main.c src/effects.c
	rm -rf build/host-numbers-sabotage
	mkdir -p build/host-numbers-sabotage/include/plugin-hostd-protocol
	sed 's|= uselocale(point);|= uselocale((locale_t)0);|' $(firstword $(wildcard $(addsuffix /plugin-hostd-protocol/numbers.h,$(PROTOCOL_INCLUDE_DIRS)))) > build/host-numbers-sabotage/include/plugin-hostd-protocol/numbers.h
	test $$(grep -c '= uselocale((locale_t)0);' build/host-numbers-sabotage/include/plugin-hostd-protocol/numbers.h) = 2
	$(EFFECTS_METER_CC) -Wno-missing-field-initializers -c -o build/host-numbers-sabotage/host.o tests/host_numbers_test.c
	for arm in $(NUMBERS_ARMS); do \
	    dir=build/host-numbers-sabotage/$$(basename $$arm); mkdir -p $$dir; abi=; host=build/host-numbers-sabotage/host.o; \
	    case $$arm in \
	    tests/*) line='FAIL comma language: test_transport'; host=$$dir/arm.o ;; \
	    src/preset_file) line='FAIL the file preset.json is the same' ;; \
	    src/clap_host) line='FAIL comma language: param_info 4 makeup' ;; \
	    lv2/*) line='FAIL comma language: test_text'; abi=-DOMX_ABI_LV2 ;; \
	    src/scan) line="FAIL the scanner's --json is the same" ;; \
	    src/scan_fields) line="FAIL the scanner's --fields is the same" ;; \
	    esac; \
	    $(NUMBERS_ARM_CC) $$abi -Wno-missing-field-initializers -c -o $$dir/arm.o $$arm.c || exit 1; \
	    $(CC) $(CFLAGS) -o $$dir/host $$host $$(echo '$(NUMBERS_OBJ) ' | sed "s|$$arm\.o |$$dir/arm.o |") $(NUMBERS_LIBS) || exit 1; \
	    $(CC) $(CFLAGS) -o $$dir/scan $$(echo '$(SCAN_OBJ) $(LV2_CORE_OBJ) $(LV2_CLAP_OBJ) $(CORE_OBJ) ' | sed "s|$$arm\.o |$$dir/arm.o |") $(NUMBERS_LIBS) || exit 1; \
	    sh tests/host_numbers.sh $(PROTOCOL_COMMA) $$dir/host $$dir/scan > $$dir/out.log 2>&1; rc=$$?; \
	    if [ $$rc = 2 ]; then grep 'NOT RUN' $$dir/out.log; exit 2; fi; \
	    if [ $$rc = 0 ]; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -qF "$$line" $$dir/out.log || { echo "sabotage $$arm: no line that names it"; grep -a '^FAIL' $$dir/out.log | head -5; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the sabotage of each guard, in a copy of the sources: a reduction that is not stepped by elapsed time, a clip word that
# is not latched, a clear that clears nothing, a stopped monitor that is still read, a monitor that outlives its
# connection, a read that is not once per tick: each reds the test
test-effects-meter-sabotage: tests/effects_meter_test.c src/effects.c src/meter_reader.h $(CORE_SO) $(LV2_LIB) src/lv2_locate.o src/preset_file.o src/window.o src/ump_input.o src/rack_order.o src/wait_ready.o $(PROTOCOL_LIB)
	rm -rf build/effects-meter-sabotage
	for arm in step latch clear stop connection tick; do \
	    mkdir -p build/effects-meter-sabotage/$$arm/src build/effects-meter-sabotage/$$arm/tests; \
	    cp src/*.h src/effects.c build/effects-meter-sabotage/$$arm/src/; cp tests/effects_meter_test.c tests/test_util.h tests/test_instances.h build/effects-meter-sabotage/$$arm/tests/; \
	    dir=build/effects-meter-sabotage/$$arm; \
	    case $$arm in \
	    step) sed -i -e 's|return omx_meter_view_gr(&tap->gr, deepest, dt, sr, METER_GR_RELEASE_POLE);|(void)dt; (void)sr; return deepest;|' $$dir/src/meter_reader.h ;; \
	    latch) sed -i -e 's|return tap->clip_latched ? 1.0f : 0.0f;|return raw >= 0.5 ? 1.0f : 0.0f;|' $$dir/src/meter_reader.h ;; \
	    clear) sed -i -e '/static inline void meter_tap_clip_clear/,/^}/ s|tap->clip_latched = 0;|(void)tap;|' $$dir/src/meter_reader.h ;; \
	    stop) sed -i -e '/^static void output_stop/,/^}/ s|output->monitored = 0;|output->monitored = 1;|' $$dir/src/effects.c ;; \
	    connection) sed -i -e 's|return conn->fd >= 0 \&\& now.fd == conn->fd \&\& now.cookie == conn->cookie;|return conn->fd >= 0 \&\& now.fd == conn->fd;|' $$dir/src/meter_reader.h ;; \
	    tick) sed -i -e 's|#define METER_READ_INTERVAL_MS  (1000 / METER_READ_HZ)|#define METER_READ_INTERVAL_MS  (1000 / METER_READ_HZ + 1)|' $$dir/src/meter_reader.h ;; \
	    esac; \
	    if cmp -s src/meter_reader.h $$dir/src/meter_reader.h && cmp -s src/effects.c $$dir/src/effects.c; then echo "sabotage $$arm changed nothing"; exit 1; fi; \
	    $(CC) -I$$dir/src -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(INCS) $(CFLAGS) -Werror -o $$dir/test $$dir/tests/effects_meter_test.c $(EFFECTS_METER_LINK) || exit 1; \
	    if ./$$dir/test > $$dir/out.log 2>&1; then echo "sabotage $$arm: test stayed green"; exit 1; fi; \
	    grep -q '^FAIL' $$dir/out.log || { echo "sabotage $$arm: no FAIL line"; exit 1; }; \
	    echo "sabotage $$arm: red as it should"; \
	done

# the idle tick of the host is omx-dsp's declared host read rate, read from its installed definitions: src/main.c names no
# number of its own for it
test-meter-rate-source:
	@grep -q '^#define IDLE_INTERVAL_MS METER_READ_INTERVAL_MS$$' src/main.c || { echo "FAIL src/main.c does not take its idle interval from meter_reader.h"; false; }
	@grep -q 'OMX_METER_VIEW_HOST_READ_HZ' src/meter_reader.h || { echo "FAIL meter_reader.h does not read omx-dsp's hostReadHz"; false; }
	@! grep -n -E '^#define (METER_READ_HZ|METER_READ_INTERVAL_MS) +[0-9]' src/meter_reader.h || { echo "FAIL the host read rate is a number of our own"; false; }
	@echo "ok   the idle interval is omx-dsp's hostReadHz"

# a host that crashes dies of the same signal and writes no core (checked where the machine writes cores at all)
test-quiet-death: tests/quiet_death_test
	./tests/quiet_death_test

tests/quiet_death_test: tests/quiet_death_test.c src/quiet_death.h
	$(CC) -Iinclude -Isrc $(CFLAGS) -Werror -o $@ $<

# --wrap sees no call that link-time optimisation has already resolved inside one unit: the wrapped tests build without it
WRAP_ALLOC = -fno-lto -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free

tests/clap_stage_test: tests/clap_stage_test.c include/omx-clap/stage.h include/omx-clap/hosted_stage.h src/abi_guard.S
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror $(WRAP_ALLOC) -o $@ $< src/abi_guard.S -lm

tests/clap_core_test: tests/clap_core_test.c $(CORE_SO)
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror $(WRAP_ALLOC) -o $@ $< $(CORE_LINK_TEST) -lpthread -lm

# defines calloc to fail one size on demand, which the core links from it: no --wrap, no link-time optimisation, no builtin
tests/clap_untrusted_test: tests/clap_untrusted_test.c src/layout_pin.h $(CORE_SO)
	$(CC) $(CLAP_CFLAGS) $(PIN_CFLAGS) $(CFLAGS) -Werror -fno-lto -fno-builtin-calloc -o $@ $< $(CORE_LINK_TEST) $(PIN_LIBS) -lpthread -lm

tests/clap_untrusted_asan: tests/clap_untrusted_test.c $(CORE_SRC) $(CORE_HEADERS)
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror -fno-omit-frame-pointer \
	    -fsanitize=address,undefined -fno-sanitize-recover=all -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -DOMX_UNTRUSTED_ASAN -o $@ $< $(CORE_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

# the core compiled into the test, so it holds the unoffered table's flag where it lives: the library exports nothing for it
tests/clap_unoffered_test: tests/clap_unoffered_test.c $(CORE_SRC) $(CORE_HEADERS) src/abi_guard.S
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O2 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

tests/clap_state_busy_test: tests/clap_state_busy_test.c $(CORE_SRC) $(CORE_HEADERS) src/abi_guard.S
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O2 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

tests/clap_host_test: tests/clap_host_test.c $(CORE_SO)
	$(CC) $(INCS) $(CFLAGS) -Werror -o $@ $< $(CORE_LINK_TEST) $(PIN_LIBS) -lpthread -lm

tests/clap_chain_test: tests/clap_chain_test.c include/omx-clap/chain.h tests/test_util.h $(CORE_SO)
	$(CC) $(INCS) $(CFLAGS) -Werror -o $@ $< $(CORE_LINK_TEST) -lpthread -lm

tests/idle_hold_test: tests/idle_hold_test.c $(CORE_SO)
	$(CC) $(INCS) $(CFLAGS) -Werror -o $@ $< $(CORE_LINK_TEST) -lpthread -lm

tests/clap_ext_test: tests/clap_ext_test.c $(CORE_SO)
	$(CC) $(INCS) $(CFLAGS) -Werror -o $@ $< $(CORE_LINK_TEST) -ldl -lpthread -lm

# the thread pool (#395) through the core, against fake_pool's tasks: serial unless granted, spread across the helpers
# when granted, every task done before request_exec returns
tests/thread_pool_test: tests/thread_pool_test.c tests/test_util.h $(CORE_SO)
	$(CC) $(INCS) $(CFLAGS) -Werror -o $@ $< $(CORE_LINK_TEST) -ldl -lpthread -lm

test-thread-pool: tests/thread_pool_test tests/fake_pool.clap
	./tests/thread_pool_test $(abspath tests/fake_pool.clap)

# ---- omx-dsp-rt-gate: the one static real-time gate (omx-dsp's omx-dsp-rt-gate(1), spec 7.13) -----------------------------
# The gate reads the units the way the compiler sees them (-O0 -fno-inline -fcallgraph-info) and derives the roots from
# the ABI tables they fill. This tree binds the host side of CLAP and LV2 (--abi clap:host --abi lv2:host): try_push,
# in_events.size and get, request_exec, tail.changed, request_flush, schedule_work and log.printf are audio, the respond
# LV2 work is handed is worker. It binds its own embedding API too (--abi omx-clap-core, omx-dsp's omx-clap-core.abi):
# the audio-role predicates and the log sink its embedder hands it are called through their fields, as audio. omx-dsp's
# package omx-dsp-rt-gate installs the gate (a BuildRequires); OMX_RT_GATE=<path> names one built from
# an omx-dsp checkout.
#   rt-gate-graphs           the call graph of every compiled unit of the core and the LV2 adapter, the graphs this tree
#                            ships (make install-rt-gate-graphs, part of make install: $(DATADIR)/omx-clap/rt-gate/graphs,
#                            in the -devel package) for a plugin's run to join
#   test-rt-gate-control     tests/rt_gate/host_roots.c: every host root derived, clean green, a malloc, a lock or a
#                            sleep planted in try_push and a malloc in respond each red
#   test-rt-gate-sabotage    the gate's tables emptied in a copy: it judges nothing (exit 2), never a pass
#   test-rt-gate             the core's and the adapter's real-time units, the units that hold no root joined by graph
OMX_RT_GATE ?= omx-dsp-rt-gate
RT_GATE_GRAPHS = build/rt-gate/graphs
RT_GATE_FLAGS = -std=gnu99 -D_GNU_SOURCE -pthread -fPIC -fvisibility=hidden -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(DSP_CFLAGS) \
    $(CLAP_CFLAGS) $(CRYPTO_CFLAGS) $(PIN_CFLAGS) $(LV2_CFLAGS) -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u \
    -DOMX_RT_GATE_VIEW
# the units that store a host root, judged; the rest of the core and the adapter joined by their graphs
RT_GATE_UNITS = src/clap_host.c lv2/core/lv2_instance.c lv2/core/lv2_features.c
RT_GATE_JOINED = $(filter-out $(RT_GATE_UNITS),$(CORE_SRC) $(LV2_CORE_SRC) $(LV2_CLAP_SRC))
RT_GATE_ABIS = --abi clap:host --abi lv2:host --abi omx-clap-core
# the host roots spec 7.13 declares, <role>:<ABI field>: each must be derived from the core's own units, or the gate
# judges less than the host hands a plugin
RT_GATE_HOST_ROOTS = audio:clap_output_events.try_push audio:clap_input_events.size audio:clap_input_events.get \
    audio:clap_host_thread_pool.request_exec audio:clap_host_tail.changed audio:clap_host_params.request_flush \
    audio:LV2_Worker_Schedule.schedule_work audio:LV2_Log_Log.printf worker:LV2_Worker_Interface.work
# omx-dsp's graphs, joined beside this tree's: the installed ones, unless OMX_RT_GATE_DSP_GRAPHS names others
OMX_RT_GATE_DSP_GRAPHS ?= $(abspath $(dir $(shell command -v $(OMX_RT_GATE) 2>/dev/null))../share/omx-dsp/rt-gate/graphs)

.PHONY: rt-gate-graphs install-rt-gate-graphs test-rt-gate-control test-rt-gate-sabotage test-rt-gate
rt-gate-graphs:
	rm -rf $(RT_GATE_GRAPHS) && mkdir -p build/rt-gate
	$(OMX_RT_GATE) --write-graphs $(RT_GATE_GRAPHS) -- $(CC) $(RT_GATE_FLAGS) $(CORE_SRC) $(LV2_CORE_SRC) $(LV2_CLAP_SRC)
	test -s $(RT_GATE_GRAPHS)/clap_host.ci || { echo "rt-gate-graphs: the gate wrote no clap_host.ci" >&2; exit 1; }

install-rt-gate-graphs: rt-gate-graphs
	install -d $(DESTDIR)$(DATADIR)/$(CORE)/rt-gate/graphs
	install -m 644 $(RT_GATE_GRAPHS)/*.ci $(DESTDIR)$(DATADIR)/$(CORE)/rt-gate/graphs/

test-rt-gate-control:
	./tests/rt_gate/control.sh $(OMX_RT_GATE) $(CC)

test-rt-gate-sabotage:
	./tests/rt_gate/sabotage.sh $(OMX_RT_GATE) $(CC)

# the control loop's wake judged as what it is: its sem_post made an eventfd write in a copy, which the gate reads red
.PHONY: test-rt-gate-wake-sabotage
test-rt-gate-wake-sabotage:
	./tests/rt_gate/wake_sabotage.sh

test-rt-gate: test-rt-gate-control
	rm -rf build/rt-gate/join && mkdir -p build/rt-gate
	$(OMX_RT_GATE) --write-graphs build/rt-gate/join -- $(CC) $(RT_GATE_FLAGS) $(RT_GATE_JOINED)
	$(OMX_RT_GATE) $(RT_GATE_ABIS) --graphs build/rt-gate/join --graphs $(OMX_RT_GATE_DSP_GRAPHS) --list-roots \
	    -- $(CC) $(RT_GATE_FLAGS) $(RT_GATE_UNITS) > build/rt-gate/core.out; rc=$$?; cat build/rt-gate/core.out; exit $$rc
	@missing=; for r in $(RT_GATE_HOST_ROOTS); do \
	  grep -q "^ROOT [^ ]*\[$${r%%:*}\] $${r#*:} " build/rt-gate/core.out || missing="$$missing $$r"; done; \
	  [ -z "$$missing" ] || { echo "FAIL the gate derived no root from the core's units for$$missing"; exit 1; }
	@echo "ok   every host root spec 7.13 declares derived from the core's units ($(words $(RT_GATE_HOST_ROOTS)) fields)"

# what one block of fake_pool's tasks costs, pool off against pool on (docs/thread-pool.md, Measured): a measurement
tests/thread_pool_bench: tests/thread_pool_bench.c $(CORE_SO)
	$(CC) $(INCS) $(CFLAGS) -Werror -o $@ $< $(CORE_LINK_TEST) -ldl -lpthread -lm

# what a chain of 8 members costs per frame, and a hash of its output over a fixed input: a measurement
tests/chain_bench: tests/chain_bench.c include/omx-clap/chain.h $(CORE_SO)
	$(CC) $(INCS) $(CFLAGS) -Werror -o $@ $< $(CORE_LINK_TEST) -ldl -lpthread -lm

.PHONY: bench-chain
bench-chain: tests/chain_bench tests/fake.clap tests/fake_compressor.clap
	./tests/chain_bench $(abspath tests/fake.clap) $(abspath tests/fake_compressor.clap)

# the same under ThreadSanitizer, the core and the fixture both built with it: the helpers' tasks, the hand-out word, the
# completion count and the pool's start and end against the audio thread and the control thread (needs libtsan)
tests/thread_pool_tsan: tests/thread_pool_test.c tests/test_util.h $(CORE_SRC) $(CORE_HEADERS)
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -Wno-tsan -fsanitize=thread -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $< $(CORE_SRC) $(CRYPTO_LIBS) src/abi_guard.S -ldl -lpthread -lm

tests/fake_pool_tsan.clap: tests/fake_pool.c
	$(CC) $(CLAP_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -fPIC -fvisibility=hidden -pthread -Wall -Wextra -Werror -fsanitize=thread -shared -o $@ $< -lm

test-thread-pool-tsan: tests/thread_pool_tsan tests/fake_pool_tsan.clap
	TSAN_OPTIONS=halt_on_error=1 ./tests/thread_pool_tsan $(abspath tests/fake_pool_tsan.clap)

# the sabotage of the completion wait: a pool whose request returns once the audio thread has taken its own tasks, not
# waiting for the helpers' to end, must make the test's "every task done before request_exec returned" go red
test-thread-pool-sabotage: tests/thread_pool_test.c tests/test_util.h $(CORE_SRC) $(CORE_HEADERS) tests/fake_pool.clap
	mkdir -p build/thread-pool-sabotage
	sed -e 's|^    while (atomic_load_explicit(&g_done, memory_order_acquire) < num)$$|    while (0)|' src/thread_pool.c > build/thread-pool-sabotage/thread_pool.c
	! cmp -s src/thread_pool.c build/thread-pool-sabotage/thread_pool.c
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O2 -g -std=gnu99 -D_GNU_SOURCE -pthread -Wall -Wextra -Werror \
	    -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o build/thread-pool-sabotage/test $< \
	    $(filter-out src/thread_pool.c,$(CORE_SRC) $(CRYPTO_LIBS)) build/thread-pool-sabotage/thread_pool.c src/abi_guard.S -ldl -lpthread -lm
	! ./build/thread-pool-sabotage/test $(abspath tests/fake_pool.clap) > build/thread-pool-sabotage/log 2>&1
	grep -q '^FAIL 40 requests, every task done before request_exec returned' build/thread-pool-sabotage/log || \
	    { n=$$(nproc); if [ "$$n" -lt 2 ]; then echo "skip one core: the sabotage needs a helper"; else cat build/thread-pool-sabotage/log; exit 1; fi; }
	@echo "ok   the completion wait removed, the test goes red on it"

# the plugin's resource hints (#323) through the core, against fake_ext's declaration of two
tests/resource_hints_test: tests/resource_hints_test.c tests/test_util.h $(CORE_SO)
	$(CC) $(INCS) $(CFLAGS) -Werror -o $@ $< $(CORE_LINK_TEST) -ldl -lpthread -lm

# the library as a program outside this tree sees it: installed into a prefix of its own, found through its pkg-config file
# and linked by that alone, with the defaults; the export list and the libraries it names are read off the file
test-core: tests/core_link_test tests/fake.clap tests/fake_synth.clap tests/fault-1.clap $(CORE_SO)
	sh tests/exports.sh $(CORE_FILE) $(CORE_MAP) include/omx-clap/host.h include/omx-clap/chain.h include/omx-clap/abi_guard.h include/omx-clap/fault_trap.h include/omx-clap/stage.h
	for h in $(CORE_HEADERS); do echo "#include <omx-clap/$$(basename $$h)>" | $(CC) -x c -fsyntax-only -Wall -Wextra -Werror -std=gnu99 -Iinclude -Isrc $(CLAP_CFLAGS) $(DSP_CFLAGS) - || exit 1; done; echo "ok   each installed header compiles on its own"
	@echo "the RT headers reach nothing that loads, allocates or waits:"; ! grep -n -E '#include <(dlfcn|pthread|stdlib|unistd|stdio)\.h>|clap_entry|dlopen|malloc|calloc' include/omx-clap/hosted_stage.h include/omx-clap/stage.h include/omx-clap/msgring.h && echo "ok   hosted_stage.h, omx-clap/stage.h and omx-clap/msgring.h include none of dlfcn, pthread, stdlib, unistd, stdio and name no clap_entry, dlopen or allocator"
	./tests/core_link_test $(abspath $(CORE_LINK_FIXTURES))

tests/core_link_test: tests/core_link_test.c $(CORE_SO) omx-clap.pc.in
	rm -rf build/stage
	$(MAKE) install-lib PREFIX=$(CURDIR)/build/stage/usr LIBDIR=$(CURDIR)/build/stage/usr/lib
	$(PKG_CONFIG) --exists clap || printf 'Name: clap\nDescription: the headers named by CLAP_CFLAGS\nVersion: 1\nCflags: $(CLAP_CFLAGS)\n' > build/stage/usr/lib/pkgconfig/clap.pc
	export PKG_CONFIG_PATH=$(CURDIR)/build/stage/usr/lib/pkgconfig$${PKG_CONFIG_PATH:+:$$PKG_CONFIG_PATH}; $(PKG_CONFIG) --print-errors --exists omx-clap \
	    || { echo "core_link_test: the installed packages do not meet the Requires of the staged omx-clap.pc (pkg-config's words above): a stale set, not a link error" >&2; exit 1; }
	export PKG_CONFIG_PATH=$(CURDIR)/build/stage/usr/lib/pkgconfig$${PKG_CONFIG_PATH:+:$$PKG_CONFIG_PATH}; $(CC) -O2 -Wall -Wextra -Werror -std=gnu99 -D_GNU_SOURCE -DOMX_EXPECT_VERSION_NUM=$(VERSION_NUM)u -o $@ $< \
	    $$($(PKG_CONFIG) --cflags --libs omx-clap) -Wl,-rpath,$(CURDIR)/build/stage/usr/lib -lpthread -lm

# what one stage block costs, as the header is and with the six in_cycle stores relaxed (omx_clap_run's two,
# omx_clap_run_ports' two and omx_clap_run_direct_status' two): a measurement
bench-stage: tests/stage_bench.c include/omx-clap/stage.h include/omx-clap/hosted_stage.h include/omx-clap/hosted_stage_limits.h include/omx-clap/midi.h include/omx-clap/msgring.h include/omx-clap/abi_guard.h include/omx-clap/fault_trap.h src/abi_guard.S
	mkdir -p build/bench-relaxed/omx-clap
	sed -e 's/atomic_store(&s->in_cycle, \([01]\));/atomic_store_explicit(\&s->in_cycle, \1, memory_order_relaxed);/' include/omx-clap/stage.h > build/bench-relaxed/omx-clap/stage.h
	test $$(grep -c 'in_cycle, [01], memory_order_relaxed' build/bench-relaxed/omx-clap/stage.h) -eq 6
	cp include/omx-clap/hosted_stage.h include/omx-clap/hosted_stage_limits.h include/omx-clap/host_limits.h include/omx-clap/midi.h include/omx-clap/abi_guard.h include/omx-clap/msgring.h include/omx-clap/fault_trap.h build/bench-relaxed/omx-clap/
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -DBENCH_LABEL='"seq_cst"' -o build/stage_bench_seq_cst $< src/abi_guard.S -lm
	$(CC) -Ibuild/bench-relaxed $(CLAP_CFLAGS) $(CFLAGS) -Werror -DBENCH_LABEL='"relaxed"' -o build/stage_bench_relaxed $< src/abi_guard.S -lm
	for i in 1 2 3; do ./build/stage_bench_seq_cst; ./build/stage_bench_relaxed; done

tests/fake.clap: tests/fake_plugin.c include/omx-clap/ext.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/fake_mover.clap: tests/fake_mover.c include/omx-clap/ext.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/fake_panel.clap: tests/fake_panel.c include/omx-clap/ext.h include/omx-clap/meters.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/fake_synth.clap: tests/fake_synth.c
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $< -lm

tests/fake_ext.clap: tests/fake_ext.c
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/fake_curve.clap: tests/fake_curve.c include/omx-clap/ext.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/fake_tool.clap: tests/fake_tool.c
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/fake_pool.clap: tests/fake_pool.c
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $< -lm

tests/fake_compressor.clap: tests/fake_compressor.c include/omx-clap/meters.h
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $< -lm

# a plugin state past 1 MiB saved and loaded again by omx-clap-host over jack: OPNplug's LV2 state is 1.2 MB of Turtle,
# LSP Multi-Sampler x48's 1.1 MB (tests/jack_state_size_e2e.sh)
.PHONY: test-jack-state-size
test-jack-state-size: $(PROG) tests/fake_state.clap
	./tests/jack_state_size_e2e.sh

tests/fake_state.clap: tests/fake_state.c
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

# the window fixture opens a connection of its own to the display, as a plugin's window does (#180)
tests/fake_gui.clap: tests/fake_gui.c
	$(CC) $(CLAP_CFLAGS) $(shell $(PKG_CONFIG) --cflags xcb) $(CFLAGS) -Werror -shared -o $@ $< $(shell $(PKG_CONFIG) --libs xcb)

# the same fixture with a Wayland window too, an xdg-shell toplevel on a connection of its own (#329); xdg-shell's
# client glue is generated by wayland-scanner from wayland-protocols
XDG_SHELL_XML = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
WAYLAND_SCANNER = $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)
build/wl/xdg-shell-client-protocol.h: $(XDG_SHELL_XML)
	@mkdir -p build/wl
	$(WAYLAND_SCANNER) client-header $< $@
build/wl/xdg-shell-protocol.c: $(XDG_SHELL_XML)
	@mkdir -p build/wl
	$(WAYLAND_SCANNER) private-code $< $@
tests/fake_gui_wl.clap: tests/fake_gui.c build/wl/xdg-shell-client-protocol.h build/wl/xdg-shell-protocol.c
	$(CC) -DFAKE_GUI_WAYLAND -Ibuild/wl $(CLAP_CFLAGS) $(shell $(PKG_CONFIG) --cflags xcb wayland-client) $(CFLAGS) -Werror -shared \
	    -o $@ $< build/wl/xdg-shell-protocol.c $(shell $(PKG_CONFIG) --libs xcb wayland-client)

tests/crash.clap: tests/crash_plugin.c tests/crash_plugin.h
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/clap_scan_test: tests/clap_scan_test.c tests/crash_plugin.h
	$(CC) $(CFLAGS) -Werror -o $@ $<

# no mod-host verb is refused by a list of this host's own: the protocol library's list does it (tests/unsupported_copy_check.sh,
# with its self test), read from the protocol's <plugin-hostd-protocol/mod_host.h>
PROTOCOL_MOD_HOST_H = $(firstword $(wildcard $(addsuffix /plugin-hostd-protocol/mod_host.h,$(PROTOCOL_INCLUDE_DIRS))))
# SHA-256 is libcrypto's: no source carries one of its own (tests/no_sha256_copy.sh, with its self test)
.PHONY: test-no-sha256-copy
test-no-sha256-copy:
	bash tests/no_sha256_copy.sh --self-test
	bash tests/no_sha256_copy.sh .

# the parameter unit codes are this tree's (include/omx-clap/param_units.h, the render of the omx-param-contract domain) and the JSON
# string writer is omx-contract's (<omx-contract/json_write.h>): no other source under src/, lv2/ or tools/ spells a units row or an escape loop of its own
# (tests/no_contract_copy.py, with its self test)
.PHONY: test-no-contract-copy
test-no-contract-copy:
	python3 tests/no_contract_copy.py --self-test
	python3 tests/no_contract_copy.py .

# the protocol is plugin-hostd-protocol's: none of its tables or headers is back here under any name, nothing declares
# what protocol.h declares, no rendered verb table, no verbs item and no item of its domains host and hosting-verb is
# here (ruling R5; tests/no_protocol_copy.py, with its self test)
.PHONY: check-no-protocol-copy
check-no-protocol-copy:
	python3 tests/no_protocol_copy.py --self-test
	python3 tests/no_protocol_copy.py .

.PHONY: test-unsupported-copy
test-unsupported-copy:
	@test -n "$(PROTOCOL_MOD_HOST_H)" || { echo "test-unsupported-copy: no plugin-hostd-protocol/mod_host.h under the protocol's include path" >&2; exit 1; }
	bash tests/unsupported_copy_check.sh --self-test $(PROTOCOL_MOD_HOST_H)
	bash tests/unsupported_copy_check.sh $(PROTOCOL_MOD_HOST_H) src

# the command socket's framing, in a PipeWire of its own: tests/socket_conformance.py against the host (#103)
# first the readiness wait of the conformance script against stand-in daemons (#479): a daemon that starts slowly passes,
# one that drops the next client after a partial disconnect fails, one that never answers is named
test-socket: $(PROG)
	python3 -I tests/socket_conformance_test.py
	./tests/socket_e2e.sh

# the host over jack, in a PipeWire of its own: every command on the wire and the ports it makes
test-jack: $(PROG) tests/fake.clap tests/jack_latency_probe tests/jack_meter_source tests/jack_synth_probe
	CLAP_TEST_PLUGIN=$(CLAP_TEST_PLUGIN) ./tests/jack_e2e.sh

# the same with no omx-delay.clap ("-"): every step but its arm, on the fake plugins; test-jack's piece CI runs
# (tests/desk_only.tsv)
.PHONY: test-jack-fake-arms
test-jack-fake-arms: $(PROG) tests/fake.clap tests/jack_latency_probe tests/jack_meter_source tests/jack_synth_probe
	CLAP_TEST_PLUGIN=- ./tests/jack_e2e.sh

tests/jack_latency_probe: tests/jack_latency_probe.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack)

# the auxiliary ports over jack against the fake plugins alone (#92): a side chain heard, an auxiliary output read, both
# after the buffer size changes, a bypassed plugin's auxiliary output silent; CI runs it, omx-delay is not needed
test-jack-fake: $(PROG) tests/fake.clap tests/jack_meter_source tests/jack_synth_probe
	./tests/jack_fake_e2e.sh

# a plugin's own window over clap.gui and X11 (#180), in a PipeWire and an Xvfb of their own: shown, resized, hidden,
# removed open, refused by code with no display while the audio runs on; needs xcb, Xvfb, xdotool and ss
test-jack-window: $(PROG) tests/fake_gui.clap tests/fake.clap tests/jack_meter_source tests/jack_synth_probe
	./tests/jack_window_e2e.sh

# a plugin's own window over clap.gui and Wayland first (#329), in a PipeWire, a headless weston and an Xvfb of their
# own: Wayland taken when both displays are there and mapped by weston, X11 for a plugin with no Wayland window,
# no-display with neither; and the host as X11=0 builds it, links no xcb and still shows the Wayland window; needs
# wayland-client, wayland-protocols, weston, Xvfb, xdotool and ss
test-jack-window-wl: $(PROG) $(NOX11_PROG) tests/fake_gui_wl.clap tests/fake.clap tests/jack_meter_source tests/jack_synth_probe
	OMX_CLAP_HOST_NOX11=$(NOX11_PROG) ./tests/jack_window_wl_e2e.sh

# an instrument over jack in the same kind of namespace: MIDI into midi_in, the level that comes out, the silence after the
# note off, and a note that goes on through a preset load
test-jack-synth: $(PROG) tests/fake_synth.clap tests/fake.clap tests/jack_synth_probe build/lv2/omx-held-fixture.lv2/omx-held-fixture.so
	OMX_REPLY_HOST_NOTE_QUEUE_FULL_RESP='$(call host_declared,OMX_REPLY_HOST_NOTE_QUEUE_FULL_RESP)' ./tests/jack_synth_e2e.sh

# MPE under a private JACK2 server on the dummy driver (#322): a lower zone, two notes on member channels bent
# apart, read from the host's note trace (OMX_CLAP_NOTE_TRACE) and the probe's pitches, at 48, 96 and 192 kHz; Surge XT
# when installed, Pianoteq's LV2 when MPE_PIANOTEQ_LV2 names its bundle's directory
test-jack-mpe: $(PROG) tests/fake_synth.clap tests/jack_mpe_probe build/lv2/omx-midi-echo.lv2/omx-midi-echo.so
	./tests/jack_mpe_e2e.sh

tests/jack_mpe_probe: tests/jack_mpe_probe.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack) -lm

# the transport over jack in the same kind of namespace: set_bpm, set_bpb, transport and transport_sync against a CLAP
# transport probe, then with -t the JACK transport located, started and stopped by tests/jack_transport_ctl
test-jack-transport: $(PROG) tests/fake_transport.clap tests/jack_transport_ctl
	./tests/jack_transport_e2e.sh

# the host started with no HOME (#357, #358), in the same kind of namespace with a passwd of its own: HOME unset or
# empty is set from passwd before any plugin, one line says so, and a passwd with no home refuses the start by name.
# The reader aborts at instantiate with no HOME, so it lives outside build/lv2, where no other test meets it
test-home-env: $(PROG) build/lv2-home/omx-home-reader.lv2/omx-home-reader.so
	./tests/home_env_e2e.sh

# each piece of the fallback broken in a copy of the tree (the call, the setenv, the refusal), test-home-env red on it
test-home-env-sabotage: $(PROG) build/lv2-home/omx-home-reader.lv2/omx-home-reader.so
	./tests/home_env_sabotage.sh

tests/fake_transport.clap: tests/fake_transport.c
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/jack_transport_ctl: tests/jack_transport_ctl.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack)

# a plugin's note output over jack in the same kind of namespace: one note into midi_in of a fake arpeggiator, the same in
# the MIDI dialect and the LV2 midi echo, and every message on midi_out at its frame
test-jack-notes-out: $(PROG) tests/fake_synth.clap tests/jack_notes_out_probe build/lv2/omx-midi-echo.lv2/omx-midi-echo.so
	./tests/jack_notes_out_e2e.sh

tests/jack_notes_out_probe: tests/jack_notes_out_probe.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack)

# the MIDI 2.0 input from the ALSA sequencer, end to end (plugin-hostd#363): jackd with the dummy driver, the host with
# OMX_CLAP_UMP_INPUT=alsa, the logging fixture in three dialects and a virtual UMP MIDI 2.0 device playing into their
# sequencer ports; every event read back value for value and frame for frame. Needs /dev/snd/seq on a kernel that takes
# UMP clients, jackd (jack2) and alsa-lib (tests/desk_only.tsv); JACK2_LIBDIR, links to jack2's libjack and
# libjackserver alone, where the default ones are PipeWire's
test-jack-ump-alsa: $(PROG) tests/fake_event_log.clap tests/ump_seq_send
	./tests/jack_ump_alsa_e2e.sh

# the same nine packets from PipeWire's JACK raw UMP port (--ump-input=jack), in a PipeWire of its own; exact frames
test-jack-ump-pw: $(PROG) tests/fake_event_log.clap tests/jack_ump_probe
	./tests/jack_ump_pw_e2e.sh

tests/jack_ump_probe: tests/jack_ump_probe.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack)

tests/fake_event_log.clap: tests/fake_event_log.c
	$(CC) $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $<

tests/ump_seq_send: tests/ump_seq_send.c
	$(CC) $(ALSA_CFLAGS) $(CFLAGS) -Werror -o $@ $< $(ALSA_LIBS)

tests/jack_synth_probe: tests/jack_synth_probe.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack) -lm

# the control thread woken by work, never by a clock (docs/control-loop.md, plugin-hostd#377), in the same kind of
# namespace: 0 wake-ups idle over 10 s, the monitored output's deadline only while it is monitored, and a parameter event
# of the audio thread on the feedback socket within the old tick's 20 ms
.PHONY: test-control-wake
test-control-wake: $(PROG) tests/fake.clap tests/fake_compressor.clap tests/fake_mover.clap
	./tests/control_wake_e2e.sh

# its sabotage: the audio thread's wake, a monitored output's deadline, the wake itself, the wake's take, each broken in
# a copy of the tree (build/sabotage-control-wake-*) and caught by the step that names it; a copy with nothing broken
# stays green
.PHONY: test-control-wake-sabotage
test-control-wake-sabotage: $(PROG) tests/fake.clap tests/fake_compressor.clap tests/fake_mover.clap
	./tests/control_wake_sabotage.sh

# the wake's unit alone: in every order of a wake's two steps and a take's two no wake is lost and the loop comes to rest
WRAP_WAKE = -fno-lto -Wl,--wrap=read,--wrap=write
WAKE_ORDERS_DEPS = tests/control_wake_test.c tests/test_util.h src/control_wake.c src/control_wake.h include/omx-clap/host.h
.PHONY: test-wake-orders test-wake-orders-sabotage
test-wake-orders: tests/control_wake_test
	./tests/control_wake_test

tests/control_wake_test: $(WAKE_ORDERS_DEPS)
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror $(WRAP_WAKE) -o $@ $< src/control_wake.c -lpthread -lm

# its sabotage: the take no longer looks for a wake that fell between its two steps, and the order CEWR goes red
test-wake-orders-sabotage: $(WAKE_ORDERS_DEPS)
	mkdir -p build/wake-orders-sabotage
	sed -e 's|^    if (atomic_load_explicit(&g_pending, memory_order_acquire))$$|    if (0)|' src/control_wake.c > build/wake-orders-sabotage/control_wake.c
	! cmp -s src/control_wake.c build/wake-orders-sabotage/control_wake.c
	$(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(CFLAGS) -Werror $(WRAP_WAKE) -o build/wake-orders-sabotage/test $< build/wake-orders-sabotage/control_wake.c -lpthread -lm
	! ./build/wake-orders-sabotage/test > build/wake-orders-sabotage/log 2>&1
	grep -q '^FAIL CEWR: the next wake wakes the loop' build/wake-orders-sabotage/log || { cat build/wake-orders-sabotage/log; exit 1; }
	@echo "ok   a wake between the take's two steps given up, the test goes red on it"

# the meters over jack in the same kind of namespace: monitor_output on each derived symbol and the output_set lines the
# feedback socket carries, a constant input fed by jack_meter_source
test-jack-meters: $(PROG) tests/fake_compressor.clap tests/fake.clap tests/jack_meter_source
	./tests/jack_meters_e2e.sh

# layout pinning over jack in the same kind of namespace: pin_expect before add, a layout that matches loads, one that
# differs is destroyed before activate with nothing processed, a scheme this host does not know is refused
test-jack-pin: $(PROG) tests/fake.clap tests/clap_layout_pin
	$(HOST_PIN_DECLARED) ./tests/jack_pin_e2e.sh

# track_info, remote pages and param_info over jack in the same kind of namespace: what the plugin's clap.track-info
# reads, its two remote pages, remote_pages_changed on the feedback socket, every call on the thread that ran init
test-jack-info: $(PROG) tests/fake.clap
	$(HOST_INFO_DECLARED) $(PHD_NODE_DECLARED) ./tests/jack_info_e2e.sh

# --thread-pool over jack (#395): on makes one helper per core but one and they run the plugin's tasks, qualified (the
# default) and off make none, and removing the plugin ends them
test-jack-pool: $(PROG) tests/fake_pool.clap
	./tests/jack_pool_e2e.sh

# the xruns line over jack in the same kind of namespace (#371): the xrun callback the host registered, called by a
# preloaded test double (PipeWire's libjack calls it only when the driver reports an xrun, which a private daemon with no
# sound card never does), and the line on the feedback port: its grammar, its count, its once a second
# the abi_clobber line over jack: a plugin that returns with a callee-saved register changed, said once on the feedback
# socket, the host alive (tests/jack_abi_e2e.sh)
test-jack-abi: $(PROG) tests/fake.clap
	OMX_HOST_EVENTS_ABI_CLOBBER='$(call host_declared,OMX_HOST_EVENTS_ABI_CLOBBER)' ./tests/jack_abi_e2e.sh

# the host told to end (SIGTERM, SIGINT, SIGHUP) closes every JACK client it opened: one that dies without
# jack_client_close strands the mutexes of jackd's metadata environment for good (tests/jack_close_e2e.sh)
.PHONY: test-jack-close
test-jack-close: $(PROG) tests/jack_xrun_shim.so tests/fake.clap
	./tests/jack_close_e2e.sh

test-jack-xruns: $(PROG) tests/jack_xrun_shim.so tests/fake.clap tests/fake_state.clap
	OMX_HOST_EVENTS_XRUNS='$(call host_declared,OMX_HOST_EVENTS_XRUNS)' ./tests/jack_xruns_e2e.sh

# the client a host kept waiting opens before its first plugin, through the end of its server and the start of another
.PHONY: test-jack-kept
test-jack-kept: $(PROG) tests/jack_xrun_shim.so tests/fake.clap
	./tests/jack_kept_e2e.sh

# the sabotage of the host's side of it: each guard of src/effects.c broken in a copy of the tree, the test red on the check
# that names it
test-jack-xruns-sabotage: $(PROG) tests/jack_xrun_shim.so
	./tests/jack_xruns_sabotage.sh

tests/jack_xrun_shim.so: tests/jack_xrun_shim.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -shared -o $@ $< $(shell $(PKG_CONFIG) --libs jack) -ldl -pthread

# the audio role over jack2, whose libjack calls a client's thread-init callback on its other threads too: the host names
# the thread that runs the cycle, never the last one thread-init was called on (tests/jack_thread_role_e2e.sh)
.PHONY: test-jack-thread-role
test-jack-thread-role: $(PROG) tests/jack_thread_init_shim.so tests/fake.clap
	./tests/jack_thread_role_e2e.sh

tests/jack_thread_init_shim.so: tests/jack_thread_init_shim.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -shared -o $@ $< $(shell $(PKG_CONFIG) --libs jack) -ldl -pthread

# a plugin that moves its own parameter over jack in the same kind of namespace: param_gesture and param_set on the
# feedback port, in order, and the values read again when there were more than the ring holds
test-jack-params: $(PROG) tests/fake_mover.clap
	./tests/jack_params_e2e.sh

# the sabotage of tests/host_ready_wait.sh (#191): a host that never logs ready!, a port a listener already held,
# and a host merely slow inside the longer bound; no jack or namespace needed, so this runs everywhere test-jack-params does not
test-jack-params-ready-sabotage: tests/host_ready_wait.sh tests/jack_params_ready_sabotage.sh
	./tests/jack_params_ready_sabotage.sh

tests/clap_layout_pin: tests/clap_layout_pin.c src/layout_pin.h include/omx-clap/raw.h include/omx-clap/abi_guard.h src/abi_guard.S
	$(CC) -Iinclude -Isrc $(PIN_CFLAGS) $(CLAP_CFLAGS) $(CFLAGS) -Werror -o $@ $< src/abi_guard.S $(PIN_LIBS) -ldl

# the same behind plugin-hostd (the daemon hashes the .clap and sends pin_expect), and a chain behind it with its crash
# drill (#104, docs/chain.md), are plugin-hostd's tests (tests/clap-host/hostd_pin_e2e.sh, hostd_chain_e2e.sh there), run
# against the installed omx-clap-host and the fixtures omx-clap-host-tests installs (TEST_FIXTURES)

# the verbs the installed declarations name for this host, against its socket and its registration table, in a PipeWire
# of its own (tests/host_verbs_e2e.sh): data/ installed into build/verbs-contract as the package installs it, unless
# OMX_CONTRACT_PATH names the contract directories to read (the packaging job's installed one)
HOST_VERBS_CONTRACT = $(abspath build/verbs-contract)
# the plugin-hostd-protocol tree whose domain plugin-hostd-protocol (contract.d/plugin-hostd-protocol/plugin-hostd-protocol.json, the protocol's
# words, chain of omx-clap-host among them) is installed beside this package: the checkout of PROTOCOL_DIR, or the
# release checkout CI names
# the omx-contract command whose reader rebuilds a domain's items (tests/host_verbs_check.py): the installed one, else
# the checkout of OMX_CONTRACT_DIR
OMX_CONTRACT_CLIDIR ?= $(or $(shell $(PKG_CONFIG) --variable=clidir omx-contract 2>/dev/null),$(abspath $(OMX_CONTRACT_DIR)))
export OMX_CONTRACT_CLIDIR
PROTOCOL_CONTRACT_DIR ?= $(PROTOCOL_DIR)
# where plugin-hostd-protocol's domains are (plugin-hostd-protocol, and host and hosting-verb, the host words and the hosts
# a verb names, which it owns since ruling R5): the checkout's contract.d, or, with no checkout named
# (plugin-hostd-protocol-devel installed, so PROTOCOL_DIR is unset), omx-contract's contract directory, where
# plugin-hostd-protocol-contract installs them
PROTOCOL_DOMAINS ?= $(if $(PROTOCOL_CONTRACT_DIR),$(PROTOCOL_CONTRACT_DIR)/contract.d,$(shell $(PKG_CONFIG) --variable=contractdir omx-contract 2>/dev/null))
# the domain plugin-hostd-protocol itself
PROTOCOL_DOMAIN ?= $(PROTOCOL_DOMAINS)/plugin-hostd-protocol
.PHONY: test-host-verbs test-host-verbs-sabotage test-host-verbs-domains host-verbs-contract
host-verbs-contract:
	rm -rf $(HOST_VERBS_CONTRACT)
	@# the catalogs go into the build tree too, as test-contract's do: the test runs as any user, never root
	$(MAKE) --no-print-directory install-contract DESTDIR= CONTRACTDIR=$(HOST_VERBS_CONTRACT) DATADIR=$(abspath $(HOST_VERBS_CONTRACT))-share
	@# every other package that names omx-clap-host in its words (the domain plugin-hostd-protocol: chain,
	@# preset_list, ...) is read too, installed as its package installs it: the domain alone, named after its package,
	@# with no owner manifest beside it (omx-contract's reader reads a domain as the package of its name)
	@# since ruling R5 the verbs omx-clap-host answers are that domain's too, and the host words their codes name (host)
	@# and the hosts a verb names (hosting-verb) are plugin-hostd-protocol's domains beside it, installed the same way
	@test -n "$(INSTALL_CONTRACT_DIR)" && test -f $(PROTOCOL_DOMAIN)/plugin-hostd-protocol.json || { echo "host-verbs-contract: no domain plugin-hostd-protocol at $(PROTOCOL_DOMAIN) (a checkout named by PROTOCOL_CONTRACT_DIR, or plugin-hostd-protocol-contract installed), whose words declare the verbs of omx-clap-host" >&2; exit 1; }
	@for d in host hosting-verb; do test -f $(PROTOCOL_DOMAINS)/$$d/$$d.json || { echo "host-verbs-contract: no domain $$d at $(PROTOCOL_DOMAINS)/$$d (plugin-hostd-protocol's, ruling R5)" >&2; exit 1; }; done
	for d in plugin-hostd-protocol host hosting-verb; do sh $(INSTALL_CONTRACT_DIR) --domain $(PROTOCOL_DOMAINS)/$$d $(HOST_VERBS_CONTRACT) plugin-hostd-protocol || exit 1; done
	@# the two packages' contract directories read as one, this package's data and the domains of the words that moved
	@# (omx-clap, hosting) beside plugin-hostd-protocol's (plugin-hostd-protocol, host, hosting-verb): a word both declare
	@# is refused by name (contract.item.duplicate)
	node $(OMX_CONTRACT_CLIDIR)/bin/omx-contract.mjs validate --contract-dir $(HOST_VERBS_CONTRACT) $(foreach d,omx-clap hosting plugin-hostd-protocol host hosting-verb,--with-domain $(HOST_VERBS_CONTRACT)/$(d))
test-host-verbs: $(PROG) tests/fake.clap tests/fake_synth.clap $(if $(OMX_CONTRACT_PATH),,host-verbs-contract)
	OMX_CONTRACT_PATH=$(or $(OMX_CONTRACT_PATH),$(HOST_VERBS_CONTRACT)) $(HOST_VERBS_DECLARED) ./tests/host_verbs_e2e.sh

# where test-host-verbs reads plugin-hostd-protocol's declarations from (tests/protocol_declarations.sh, its PROTOCOL_GIT the
# one place the repository is named): the installed build's tag or commit resolves there; a version with no tag and no
# commit is red with its ::error:: line, never an empty answer (the arm a lagging source turned the step red on)
.PHONY: test-protocol-declarations
test-protocol-declarations:
	@set -e; t=$$(mktemp -d); trap 'rm -rf "$$t"' EXIT; \
	  d=$$(DEVEL_PR= tests/protocol_declarations.sh "$$t/ok"); \
	  test "$$d" = "$$t/ok" && git -C "$$d" rev-parse -q --verify HEAD >/dev/null \
	    || { echo "FAIL the installed plugin-hostd-protocol's declarations do not resolve"; exit 1; }; \
	  echo "ok   the installed plugin-hostd-protocol's declarations resolve ($$(git -C "$$d" rev-parse --short HEAD))"; \
	  if out=$$(DEVEL_PR= tests/protocol_declarations.sh "$$t/none" 0.0.0-none 1 2>"$$t/err"); then \
	    echo "FAIL a version with no tag answered [$$out]"; exit 1; fi; \
	  grep -q '::error::plugin-hostd-protocol 0.0.0-none has no tag' "$$t/err" \
	    || { echo "FAIL a version with no tag was refused for another reason:"; cat "$$t/err"; exit 1; }; \
	  echo "ok   a version with no tag and no commit is red, never an empty answer"

# where that guard reads plugin-hostd-protocol's verbs: the domain plugin-hostd-protocol, every domain through omx-contract's
# rebuild (tests/host_verbs_domains.py); no socket, no PipeWire
test-host-verbs-domains: host-verbs-contract
	python3 -I tests/host_verbs_domains.py --contract-path $(HOST_VERBS_CONTRACT)

# the sabotage of that guard (tests/host_verbs_sabotage.sh): a format and what the host owes a verb changed in a copy of
# the declarations, a handler deleted and a verb with no declaration registered in a copy of the sources; each red
test-host-verbs-sabotage: $(PROG) tests/fake.clap tests/fake_synth.clap $(if $(OMX_CONTRACT_PATH),,host-verbs-contract)
	OMX_CONTRACT_PATH=$(or $(OMX_CONTRACT_PATH),$(HOST_VERBS_CONTRACT)) $(HOST_VERBS_DECLARED) ./tests/host_verbs_sabotage.sh

# what the tests read of the verbs omx-clap-host answers, from the header over plugin-hostd-protocol's renders
# (src/host_verbs.h, which includes <plugin-hostd-protocol/host_verbs.h> and its vocabulary) and the layout
# scheme from plugin-db's pin.h: a test names no code or verb of its own
HASH := \#
host_declared = $(shell printf '$(HASH)include "host_verbs.h"\n$(HASH)include <plugin-db/pin.h>\n%s\n' $(1) | $(CC) -Iinclude -Isrc $(CLAP_CFLAGS) $(PROTOCOL_CFLAGS) $(PIN_CFLAGS) -E -P - | tail -n 1 | sed -e 's/^[("]//' -e 's/[)"]$$//')
HOST_PIN_DECLARED = $(foreach n,OMX_REPLY_HOST_PIN_ABSENT_RESP OMX_REPLY_HOST_PIN_LAYOUT_MISMATCH_RESP OMX_VERB_PIN_EXPECT PHD_PIN_LAYOUT_SCHEME,$(n)='$(call host_declared,$(n))')
HOST_INFO_DECLARED = $(foreach n,OMX_REPLY_HOST_NO_PARAM_CONTRACT_RESP OMX_HOST_EVENTS_REMOTE_PAGES_CHANGED,$(n)='$(call host_declared,$(n))')
# plugin-hostd-protocol's render of the verbs this host answers (ruling R5), on the protocol's include path
PROTOCOL_HOST_VERBS_H = $(firstword $(wildcard $(addsuffix /plugin-hostd-protocol/host_verbs.h,$(PROTOCOL_INCLUDE_DIRS))))
HOST_VERBS_DECLARED = PHD_PIN_LAYOUT_SCHEME='$(call host_declared,PHD_PIN_LAYOUT_SCHEME)' HOST_VERBS_HEADER='$(PROTOCOL_HOST_VERBS_H)'
# what the tests read of the daemon's protocol, from plugin-hostd-protocol's header
phd_declared = $(shell printf '$(HASH)include <plugin-hostd-protocol/surface.h>\n$(HASH)include <plugin-db/pin.h>\n%s\n' $(1) | $(CC) $(PROTOCOL_CFLAGS) $(PIN_CFLAGS) -E -P - | tail -n 1 | sed -e 's/^[("]//' -e 's/[)"]$$//')
PHD_NODE_DECLARED = $(foreach n,PHD_NODE_METADATA_PRETTY_NAME_KEY PHD_NODE_METADATA_PRETTY_NAME_FORMAT PHD_NODE_METADATA_INSTANCE_KEY PHD_NODE_METADATA_INSTANCE_FORMAT PHD_NODE_METADATA_LABELLED_NAME_FORMAT PHD_NODE_LABEL_MAX OMX_VERB_NODE_LABEL OMX_REPLY_PLUGIN_HOSTD_LABEL_INVALID_RESP,$(n)='$(call phd_declared,$(n))')

tests/jack_meter_source: tests/jack_meter_source.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack)

# omx-delay four ways, bit for bit, in a PipeWire of its own: its LV2 bundle through mod-host, its CLAP twin through this
# host, the LV2 bundle through this host's adapter, and through the adapter in process; omx-delay from the omx-plugins
# packages unless the script's variables say otherwise (tests/clap_lv2_identity.sh)
test-identity: $(PROG) tests/jack_identity build/bench/inproc
	@$(call run_or_skip_clap_test_plugin,./tests/clap_lv2_identity.sh)

# a chain of plugins in one JACK client against the same plugins one client each in series, bit for bit, and the latency
# the chain reports their sum (#302): the fake plugins of this tree; PLUGINS=bench/plugins.tsv for the omx-plugins set
test-chain-identity: $(PROG) tests/jack_identity tests/jack_latency_probe tests/fake.clap tests/fake_compressor.clap
	PLUGINS=$${PLUGINS:-tests/chain_fixture.tsv} ./tests/chain_identity.sh

# the chain line in one JACK client (#104, docs/chain.md): three instances
# one node, its output the same instances one client each in series bit for bit, changed while it runs, every refusal
# changing nothing (tests/chain_host_e2e.sh)
test-chain-host: $(PROG) tests/jack_identity tests/jack_latency_probe tests/fake.clap tests/fake_compressor.clap tests/fault-14.clap \
    build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
	./tests/chain_host_e2e.sh

# a chain whose members have ports of their own on one client (chain_ports, docs/chain.md): the sound, the latency, the
# notes and the names against the same plugins one client each, on a private server (JACK_SERVER=pipewire or jackd: the
# one whose libjack the host loads)
MEMBER_PORTS_FILES = tests/jack_identity tests/jack_latency_probe tests/jack_synth_probe tests/fake.clap \
    tests/fake_compressor.clap tests/fault-14.clap tests/fake_synth.clap tests/jack_xrun_shim.so \
    build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
test-member-ports: $(PROG) $(MEMBER_PORTS_FILES)
	./tests/member_ports_e2e.py

# its links, its members and the buffer size changed over and over, the host under ThreadSanitizer
test-member-ports-tsan: build/tsan/omx-clap-host $(MEMBER_PORTS_FILES)
	./tests/chain_host_tsan.sh $(abspath build/tsan/omx-clap-host) $(abspath build/tsan) ports

# an instrument heads a chain (#300): a synth then a gain in one client, the note measured at the chain's outputs, and the
# refusals of an instrument after the head by name
test-chain-instrument: $(PROG) tests/fake_synth.clap tests/fault-14.clap tests/jack_synth_probe tests/jack_meter_source
	./tests/chain_instrument_e2e.sh

# the chain's members walked by JACK's buffer-size callback while the control thread joins, frees, adds and lets go
# of members, the host and the core built under ThreadSanitizer: g_chain_members orders every walk against every change,
# so it reports nothing (tests/chain_host_e2e.sh with CHAIN_HOST_STRESS rounds, the quantum changed all along)
build/tsan/omx-clap-host: $(SRC) $(CORE_SRC) $(CORE_HEADERS) src/effects.h $(LV2_LIB) $(PROTOCOL_LIB)
	mkdir -p build/tsan
	$(CC) -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(LV2_CFLAGS) $(INCS) $(X11_CFLAGS) $(ALSA_CFLAGS) $(ALSA_DEFINE) $(DSP_CFLAGS) -O1 -g -std=gnu99 -D_GNU_SOURCE -pthread -fsanitize=thread -Wno-tsan \
	    -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u -o $@ $(SRC) $(CORE_SRC) src/abi_guard.S $(LV2_LIB) \
	    $(CRYPTO_LIBS) $(PROTOCOL_LIBS) $(PIN_LIBS) $(LIBS) $(X11_LIBS) $(ALSA_LIBS)

test-chain-host-tsan: build/tsan/omx-clap-host tests/jack_identity tests/jack_latency_probe tests/fake.clap tests/fake_compressor.clap tests/fault-14.clap \
    build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
	./tests/chain_host_tsan.sh $(abspath build/tsan/omx-clap-host) $(abspath build/tsan)

# each guard of the host's chain broken in a copy of the tree, the test seen red on the check that names it
test-chain-host-sabotage:
	./tests/chain_host_sabotage.sh

# the chain e2e against a chain host that stops answering mid-run: it must end on its own, red, and name the line
test-chain-host-stall: $(PROG) tests/jack_identity tests/jack_latency_probe tests/fake.clap tests/fake_compressor.clap tests/fault-14.clap \
    build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
	./tests/chain_host_stall.sh

tests/jack_identity: tests/jack_identity.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack) -lm

# the feeder records the window it plays wherever "go" lands in a cycle: its callbacks driven with no server
# (omx-clap#56)
tests/jack_identity_align_test: tests/jack_identity_align_test.c tests/jack_identity.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack) $(CFLAGS) -Werror -Itests -o $@ $< $(shell $(PKG_CONFIG) --libs jack) -lm

test-identity-align: tests/jack_identity_align_test
	tests/jack_identity_align_test

# LV2 parity: every LV2 plugin that mod-host and this host both add, through both from the same cycles of one input,
# compared (tests/lv2_parity.py; the desk run is tests/lv2_parity.sh). The feeder is the graph's clock as well
tests/jack_parity: tests/jack_parity.c
	$(CC) $(shell $(PKG_CONFIG) --cflags jack libpipewire-0.3) $(CFLAGS) -Werror -o $@ $< $(shell $(PKG_CONFIG) --libs jack libpipewire-0.3) -lm

# the parity rules on fake recordings, then each rule broken on purpose and seen red (numpy)
test-parity-self:
	python3 tests/lv2_parity.py --self-test

# the CLAP coverage probe's rules: scan parsing, the host loop against a fake host, classify, each broken once and seen red
test-clap-coverage-self:
	python3 -I tests/clap_coverage.py --self-test

# beside other tests (make -j4): free_port answers a port whose feed port is free too, and a sabotaged run that dies
# is named broken, never green (tests/clap_coverage_ports_test.py)
test-clap-coverage-ports:
	python3 -I tests/clap_coverage_ports_test.py

# docs/clap-compatibility.md against the installed CLAP headers and this tree: every id they spell a row, every cell that
# says supported naming a test that exists (tests/clap_doc_check.sh, with its sabotage arms)
.PHONY: test-clap-doc-check test-clap-coverage-ports
test-clap-doc-check:
	bash tests/clap_doc_check.sh
	bash tests/clap_doc_check.sh --self-test

# every CLAP plugin installed on this machine added on this tree's omx-clap-host, in a private namespace with a PipeWire
# of its own: the answer per plugin and the extensions it asked for that the host did not offer. Desk only, never in CI
CLAP_COVERAGE_OUT = build/clap-coverage
# the folders scanned: unset, the declared CLAP list (domain search-paths, read by clap_coverage.py)
CLAP_COVERAGE_DIRS =
.PHONY: test-clap-coverage-self clap-coverage
clap-coverage: $(PROG) $(SCAN_PROG)
	mkdir -p $(CLAP_COVERAGE_OUT)
	nice -n 10 python3 -I tests/clap_coverage.py scan $(if $(CLAP_COVERAGE_DIRS),--dirs $(CLAP_COVERAGE_DIRS)) --out $(CLAP_COVERAGE_OUT)
	nice -n 10 python3 -I tests/clap_coverage.py host --sandbox --out $(CLAP_COVERAGE_OUT) --omx-clap-host ./$(PROG)
	python3 -I tests/clap_coverage.py classify --out $(CLAP_COVERAGE_OUT)


# ---- the LV2 adapter's tests ----

# the fixture bundles, built into build/lv2: their TTL beside a binary of their own, every symbol a test reads exported
LV2_FIXTURE_DIR = lv2/tests/fixtures
# the fault fixtures and the worker-gain bundle: tests/fixtures.mk, the one makefile the devel package ships too, builds
# them from the sources named here into this tree
FIXTURES_CFLAGS = $(CFLAGS)
include tests/fixtures.mk
LV2_BUNDLES = build/lv2/omx-host-fixture.lv2/omx-host-fixture.so build/lv2/omx-worker-gain.lv2/omx-worker-gain.so \
              build/lv2/omx-lv2-fakes.lv2/omx-lv2-fakes.so build/lv2/omx-patch-fixture.lv2/omx-patch-fixture.so \
              build/lv2/omx-patch-order.lv2/omx-patch-order.so \
              build/lv2/omx-property-fixture.lv2/omx-property-fixture.so \
              build/lv2/omx-midi-echo.lv2/omx-midi-echo.so \
              build/lv2/omx-time-probe.lv2/omx-time-probe.so \
              build/lv2/omx-sidechain-fixture.lv2/omx-sidechain-fixture.so \
              build/lv2/omx-direct-fixture.lv2/omx-direct-fixture.so \
              build/lv2/omx-feature-probe.lv2/omx-feature-probe.so \
              build/lv2/omx-path-fixture.lv2/omx-path-fixture.so \
              build/lv2/omx-atom-fixture.lv2/omx-atom-fixture.so \
              build/lv2/omx-cv-fixture.lv2/omx-cv-fixture.so \
              build/lv2/omx-event-fixture.lv2/omx-event-fixture.so \
              build/lv2/omx-ll-midi-fixture.lv2/omx-ll-midi-fixture.so \
              build/lv2/omx-restate-fixture.lv2/omx-restate-fixture.so \
              build/lv2/omx-held-fixture.lv2/omx-held-fixture.so \
              build/lv2/omx-layout-fixture.lv2/omx-layout-fixture.so \
              build/lv2/omx-fault.lv2/omx-fault.so

# the fixture bundles through the parity runner end to end, in a PipeWire of its own, at 48 and 96 kHz; mod-host
# needed. After LV2_BUNDLES: a rule's prerequisites are read where the rule stands, and above it they were empty
test-parity-lv2: $(PROG) tests/jack_parity $(LV2_BUNDLES)
	./tests/lv2_parity_fixture.sh

# the resource hints' LV2 face (#323), outside build/lv2: the refused bundle is malformed on purpose, and lv2_validate
# knows no omxres property (plugin-hostd-protocol's omx-resource-hints.ttl does not validate on its own), so neither is validated
LV2_HINTS_BUNDLES = build/lv2-hints/omx-hints-fixture.lv2/omx-hints-fixture.so build/lv2-hints/omx-hints-refused.lv2/omx-hints-refused.so

# the HOME reader of test-home-env (#357), outside build/lv2: it aborts at instantiate when HOME is unset or empty
build/lv2-home/omx-home-reader.lv2/omx-home-reader.so: $(LV2_FIXTURE_DIR)/lv2_home_reader.c $(wildcard $(LV2_FIXTURE_DIR)/omx-home-reader.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-home-reader.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $<

build/lv2-hints/omx-hints-fixture.lv2/omx-hints-fixture.so: $(LV2_FIXTURE_DIR)/lv2_hints_fixture.c $(LV2_FIXTURE_DIR)/lv2_hints_fixture.h $(wildcard $(LV2_FIXTURE_DIR)/omx-hints-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-hints-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $<

build/lv2-hints/omx-hints-refused.lv2/omx-hints-refused.so: $(LV2_FIXTURE_DIR)/lv2_hints_fixture.c $(LV2_FIXTURE_DIR)/lv2_hints_fixture.h $(wildcard $(LV2_FIXTURE_DIR)/omx-hints-refused.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-hints-refused.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -DHINTS_REFUSED -o $@ $<

build/lv2/omx-host-fixture.lv2/omx-host-fixture.so: $(LV2_FIXTURE_DIR)/lv2_host_fixture.c $(wildcard $(LV2_FIXTURE_DIR)/omx-host-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-host-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-time-probe.lv2/omx-time-probe.so: $(LV2_FIXTURE_DIR)/lv2_time_probe.c $(LV2_FIXTURE_DIR)/lv2_time_probe.h $(wildcard $(LV2_FIXTURE_DIR)/omx-time-probe.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-time-probe.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-direct-fixture.lv2/omx-direct-fixture.so: $(LV2_FIXTURE_DIR)/lv2_direct_fixture.c $(LV2_FIXTURE_DIR)/lv2_direct_fixture.h $(wildcard $(LV2_FIXTURE_DIR)/omx-direct-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-direct-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-sidechain-fixture.lv2/omx-sidechain-fixture.so: $(LV2_FIXTURE_DIR)/lv2_sidechain_fixture.c $(wildcard $(LV2_FIXTURE_DIR)/omx-sidechain-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-sidechain-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-path-fixture.lv2/omx-path-fixture.so: $(LV2_FIXTURE_DIR)/lv2_path_fixture.c $(LV2_FIXTURE_DIR)/lv2_path_probe.h $(wildcard $(LV2_FIXTURE_DIR)/omx-path-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-path-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-atom-fixture.lv2/omx-atom-fixture.so: $(LV2_FIXTURE_DIR)/lv2_atom_fixture.c $(LV2_FIXTURE_DIR)/lv2_atom_probe.h $(wildcard $(LV2_FIXTURE_DIR)/omx-atom-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-atom-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-cv-fixture.lv2/omx-cv-fixture.so: $(LV2_FIXTURE_DIR)/lv2_cv_fixture.c $(wildcard $(LV2_FIXTURE_DIR)/omx-cv-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-cv-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-event-fixture.lv2/omx-event-fixture.so: $(LV2_FIXTURE_DIR)/lv2_event_fixture.c $(LV2_FIXTURE_DIR)/lv2_event_fixture.h $(wildcard $(LV2_FIXTURE_DIR)/omx-event-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-event-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-restate-fixture.lv2/omx-restate-fixture.so: $(LV2_FIXTURE_DIR)/lv2_restate_fixture.c $(LV2_FIXTURE_DIR)/lv2_restate_fixture.h $(wildcard $(LV2_FIXTURE_DIR)/omx-restate-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-restate-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $<

build/lv2/omx-held-fixture.lv2/omx-held-fixture.so: $(LV2_FIXTURE_DIR)/lv2_held_fixture.c $(LV2_FIXTURE_DIR)/lv2_held_fixture.h $(wildcard $(LV2_FIXTURE_DIR)/omx-held-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-held-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $<

build/lv2/omx-ll-midi-fixture.lv2/omx-ll-midi-fixture.so: $(LV2_FIXTURE_DIR)/lv2_ll_midi_fixture.c $(LV2_FIXTURE_DIR)/lv2_ll_midi_fixture.h lv2/core/lv2_ll_midi.h $(wildcard $(LV2_FIXTURE_DIR)/omx-ll-midi-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-ll-midi-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-layout-fixture.lv2/omx-layout-fixture.so: $(LV2_FIXTURE_DIR)/lv2_layout_fixture.c $(wildcard $(LV2_FIXTURE_DIR)/omx-layout-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-layout-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-feature-probe.lv2/omx-feature-probe.so: $(LV2_FIXTURE_DIR)/lv2_feature_probe.c $(LV2_FIXTURE_DIR)/lv2_feature_probe.h $(wildcard $(LV2_FIXTURE_DIR)/omx-feature-probe.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-feature-probe.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -fvisibility=hidden -o $@ $< -lm

build/lv2/omx-lv2-fakes.lv2/omx-lv2-fakes.so: $(LV2_FIXTURE_DIR)/lv2_fakes.c $(LV2_FIXTURE_DIR)/lv2_fakes.h $(wildcard $(LV2_FIXTURE_DIR)/omx-lv2-fakes.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-lv2-fakes.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -fvisibility=hidden -o $@ $< -lm

build/lv2/omx-patch-fixture.lv2/omx-patch-fixture.so: $(LV2_FIXTURE_DIR)/lv2_patch_fixture.c $(wildcard $(LV2_FIXTURE_DIR)/omx-patch-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-patch-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

# the order twins: the patch fixture's binary again, beside the TTL that groups and orders its parameters in the shapes
# the LV2 specifications do not define (omx-patch-order.lv2/manifest.ttl says which; test-lv2-validate holds them)
build/lv2/omx-patch-order.lv2/omx-patch-order.so: $(LV2_FIXTURE_DIR)/lv2_patch_fixture.c $(wildcard $(LV2_FIXTURE_DIR)/omx-patch-order.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-patch-order.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

# the file and text properties of stage 3 (lv2-as-clap-adapter spec §10.3, #15)
build/lv2/omx-property-fixture.lv2/omx-property-fixture.so: $(LV2_FIXTURE_DIR)/lv2_property_fixture.c $(wildcard $(LV2_FIXTURE_DIR)/omx-property-fixture.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-property-fixture.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

build/lv2/omx-midi-echo.lv2/omx-midi-echo.so: $(LV2_FIXTURE_DIR)/lv2_midi_echo.c $(wildcard $(LV2_FIXTURE_DIR)/omx-midi-echo.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-midi-echo.lv2/*.ttl $(@D)/
	$(CC) $(LV2_FIXTURE_CFLAGS) -o $@ $< -lm

LV2_TEST_CFLAGS = -Iinclude -Isrc -Ilv2/core -Ilv2/clap -Ilv2/tests $(LV2_CFLAGS) $(CFLAGS) -Werror -ffp-contract=off
LV2_WRAP = -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free
# lv2_run_test's lock witness (#63): the wraps only its own link line carries, since only it defines them
LV2_LOCK_WRAP = -Wl,--wrap=pthread_mutex_lock,--wrap=pthread_mutex_trylock

lv2/tests/lv2_run_test: lv2/tests/lv2_run_test.c $(LV2_CORE_LIB) lv2/tests/lv2_test_util.h $(LV2_FIXTURE_DIR)/lv2_fakes.h
	$(CC) $(LV2_TEST_CFLAGS) -o $@ $< $(LV2_CORE_LIB) $(LV2_WRAP) $(LV2_LOCK_WRAP) -ldl -lpthread -lm

lv2/tests/lv2_host_test: lv2/tests/lv2_host_test.c $(LV2_CORE_LIB) lv2/tests/lv2_test_util.h $(LV2_FIXTURE_DIR)/lv2_worker_gain.h $(LV2_FIXTURE_DIR)/lv2_event_fixture.h $(LV2_FIXTURE_DIR)/lv2_ll_midi_fixture.h
	$(CC) $(LV2_TEST_CFLAGS) -o $@ $< $(LV2_CORE_LIB) -Wl,--wrap=strdup,--wrap=free -ldl -lpthread -lm

# the preset listing reads each presets file once (lv2_preset_list_test): lilv as the adapter loads it, through a library
# that counts the files lilv_world_load_resource parses and finds the rest of lilv through its DT_NEEDED; the test links
# no lilv, the adapter dlopens this one by its lilv_soname. lilv is linked --no-as-needed: the shim calls none of it
# directly (dlsym RTLD_NEXT), so a toolchain that links --as-needed by default (Debian's) dropped liblilv from DT_NEEDED,
# and the adapter found no lilv in it (hosting.no-realisation); the recipe checks the entry is there
LILV_LIBS ?= $(shell $(PKG_CONFIG) --libs lilv-0 2>/dev/null)
build/lv2/lilv-count.so: $(LV2_FIXTURE_DIR)/lv2_lilv_count.c
	@mkdir -p $(@D)
	$(CC) -shared -fPIC -D_GNU_SOURCE -Wall -Wextra -Werror $(LV2_CFLAGS) -o $@ $< -Wl,--no-as-needed $(LILV_LIBS) -Wl,--as-needed -ldl
	@readelf -d $@ | grep -q 'NEEDED.*liblilv' || { echo "FAIL $@ names no liblilv in DT_NEEDED"; rm -f $@; exit 1; }

build/lv2/lv2_preset_list_test: lv2/tests/lv2_preset_list_test.c $(LV2_CORE_LIB) lv2/tests/lv2_test_util.h
	@mkdir -p $(@D)
	$(CC) $(LV2_TEST_CFLAGS) -o $@ $< $(LV2_CORE_LIB) -ldl -lpthread -lm

lv2/tests/lv2_patch_test: lv2/tests/lv2_patch_test.c $(LV2_CORE_LIB) lv2/tests/lv2_test_util.h
	$(CC) $(LV2_TEST_CFLAGS) -o $@ $< $(LV2_CORE_LIB) -ldl -lpthread -lm

lv2/tests/lv2_features_test: lv2/tests/lv2_features_test.c $(LV2_CORE_LIB) lv2/tests/lv2_test_util.h $(LV2_FIXTURE_DIR)/lv2_feature_probe.h
	$(CC) $(LV2_TEST_CFLAGS) -o $@ $< $(LV2_CORE_LIB) -ldl -lpthread -lm

# lv2/core: the run half against the console's fakes, the bundle half and the providers against real bundles; no lilv
# is linked into either test, and lv2/core names no CLAP header
test-lv2-core: lv2/tests/lv2_run_test lv2/tests/lv2_host_test lv2/tests/lv2_patch_test lv2/tests/lv2_features_test build/lv2/lv2_preset_list_test build/lv2/lilv-count.so $(LV2_BUNDLES)
	@! grep -n -E '#include [<"]clap' lv2/core/*.c lv2/core/*.h && echo "ok   lv2/core includes no CLAP header"
	@! readelf -d lv2/tests/lv2_run_test lv2/tests/lv2_host_test lv2/tests/lv2_patch_test lv2/tests/lv2_features_test build/lv2/lv2_preset_list_test | grep -q 'liblilv' && echo "ok   no test links lilv: the host dlopens it"
	./lv2/tests/lv2_run_test build/lv2/omx-lv2-fakes.lv2
	./lv2/tests/lv2_host_test build/lv2 $(LILV_LIB)
	./lv2/tests/lv2_patch_test build/lv2
	./build/lv2/lv2_preset_list_test build/lv2
	./lv2/tests/lv2_features_test build/lv2/omx-feature-probe.lv2/omx-feature-probe.so

# the MIDI output path under AddressSanitizer: lv2/core and the echo fixture built with it; a read past the adapter's own
# buffer is a report that ends the test. Needs libasan, as test-untrusted-asan does.
LV2_ASAN_DIR = build/lv2-asan
LV2_ASAN_FLAGS = -DDEBUG -fsanitize=address -fno-omit-frame-pointer -g -O1 -fPIC -D_GNU_SOURCE -std=gnu99 -Wall -Wextra -Werror -ffp-contract=off $(LV2_CFLAGS) $(DSP_CFLAGS)

$(LV2_ASAN_DIR)/omx-midi-echo.lv2/omx-midi-echo.so: $(LV2_FIXTURE_DIR)/lv2_midi_echo.c $(wildcard $(LV2_FIXTURE_DIR)/omx-midi-echo.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/omx-midi-echo.lv2/*.ttl $(@D)/
	$(CC) $(LV2_ASAN_FLAGS) -shared -o $@ $< -lm

$(LV2_ASAN_DIR)/lv2_asan_test: lv2/tests/lv2_asan_test.c $(LV2_CORE_SRC) lv2/core/lv2_core.h
	@mkdir -p $(@D)
	$(CC) $(LV2_ASAN_FLAGS) -Iinclude -Isrc -Ilv2/core -o $@ lv2/tests/lv2_asan_test.c $(LV2_CORE_SRC) src/abi_guard.S -ldl -lpthread -lm

# the bundle half under it too: the host test with the whole of lv2/core in the same build, run against the regular bundles
$(LV2_ASAN_DIR)/lv2_host_test: lv2/tests/lv2_host_test.c $(LV2_CORE_SRC) lv2/core/lv2_core.h lv2/tests/lv2_test_util.h $(LV2_FIXTURE_DIR)/lv2_worker_gain.h $(LV2_FIXTURE_DIR)/lv2_event_fixture.h $(LV2_FIXTURE_DIR)/lv2_ll_midi_fixture.h
	@mkdir -p $(@D)
	$(CC) $(LV2_ASAN_FLAGS) -Iinclude -Isrc -Ilv2/core -Ilv2/clap -Ilv2/tests -o $@ lv2/tests/lv2_host_test.c $(LV2_CORE_SRC) src/abi_guard.S -Wl,--wrap=strdup,--wrap=free -ldl -lpthread -lm

test-lv2-asan: $(LV2_ASAN_DIR)/lv2_asan_test $(LV2_ASAN_DIR)/omx-midi-echo.lv2/omx-midi-echo.so $(LV2_ASAN_DIR)/lv2_host_test $(LV2_BUNDLES)
	ASAN_OPTIONS=detect_leaks=1 ./$(LV2_ASAN_DIR)/lv2_asan_test $(LV2_ASAN_DIR)
	ASAN_OPTIONS=detect_leaks=1 ./$(LV2_ASAN_DIR)/lv2_host_test build/lv2 $(LILV_LIB)
.PHONY: test-lv2-asan

# the sabotage of the worker drain: lv2/core with the drain calls struck must leave a request and a response queued at
# deactivate and at reset, and the host test must say so at the drain checks and nowhere else
LV2_DRAIN_SAB = build/lv2-drain-sabotage
test-lv2-drain-sabotage: lv2/tests/lv2_host_test.c $(LV2_CORE_SRC) lv2/core/lv2_core.h lv2/tests/lv2_test_util.h $(LV2_FIXTURE_DIR)/lv2_worker_gain.h $(LV2_FIXTURE_DIR)/lv2_event_fixture.h $(LV2_FIXTURE_DIR)/lv2_ll_midi_fixture.h $(LV2_BUNDLES)
	mkdir -p $(LV2_DRAIN_SAB)/core
	cp lv2/core/*.c lv2/core/*.h $(LV2_DRAIN_SAB)/core/
	sed -i -e '/^    worker_drain(in);$$/d' $(LV2_DRAIN_SAB)/core/lv2_instance.c
	! cmp -s lv2/core/lv2_instance.c $(LV2_DRAIN_SAB)/core/lv2_instance.c
	$(CC) -g -O1 -fPIC -D_GNU_SOURCE -std=gnu99 -Wall -Wextra -Werror -ffp-contract=off $(LV2_CFLAGS) $(DSP_CFLAGS) -Wno-unused-function -Iinclude -Isrc -I$(LV2_DRAIN_SAB)/core -Ilv2/clap -Ilv2/tests -o $(LV2_DRAIN_SAB)/lv2_host_test lv2/tests/lv2_host_test.c \
	    $(addprefix $(LV2_DRAIN_SAB)/core/,$(notdir $(LV2_CORE_SRC))) src/abi_guard.S -Wl,--wrap=strdup,--wrap=free -ldl -lpthread -lm
	! ./$(LV2_DRAIN_SAB)/lv2_host_test build/lv2 $(LILV_LIB) > $(LV2_DRAIN_SAB)/log 2>&1
	grep -q '^FAIL worker drain (deactivate)' $(LV2_DRAIN_SAB)/log
	grep -q '^FAIL worker drain (reset)' $(LV2_DRAIN_SAB)/log
	! grep '^FAIL' $(LV2_DRAIN_SAB)/log | grep -qv 'worker drain'
.PHONY: test-lv2-drain-sabotage

# omx-clap#3: lv2_instance_activate and the first run after it (lv2_instance_run_begin/run_end) meet on the instance's
# activation handshake; raced from two threads under the thread sanitizer, a report of a race on in->handle,
# in->audio or the worker rings fails the build instead of passing silently
LV2_TSAN_DIR = build/lv2-tsan
LV2_TSAN_FLAGS = -DDEBUG -fsanitize=thread -fno-omit-frame-pointer -g -O1 -fPIC -D_GNU_SOURCE -std=gnu99 -Wall -Wextra -Werror -Wno-tsan -ffp-contract=off $(LV2_CFLAGS) $(DSP_CFLAGS)

$(LV2_TSAN_DIR)/lv2_activate_run_race_test: lv2/tests/lv2_activate_run_race_test.c $(LV2_CORE_SRC) lv2/core/lv2_core.h
	@mkdir -p $(@D)
	$(CC) $(LV2_TSAN_FLAGS) -Iinclude -Isrc -Ilv2/core -o $@ $< $(LV2_CORE_SRC) src/abi_guard.S -ldl -lpthread -lm

test-lv2-tsan: $(LV2_TSAN_DIR)/lv2_activate_run_race_test $(LV2_BUNDLES)
	TSAN_OPTIONS=halt_on_error=1 ./$(LV2_TSAN_DIR)/lv2_activate_run_race_test build/lv2
.PHONY: test-lv2-tsan

.PHONY: test-lv2 test-lv2-plain test-package test-lv2-core test-lv2-clap test-lv2-link install-lv2
# the LV2 adapter's plain tier, and with it its sanitizer tiers (address, thread), which CI runs in a job with their
# environment
test-lv2-plain: test-lv2-core test-lv2-clap test-lv2-param-order test-lv2-link test-lv2-validate test-lv2-drain-sabotage test-fault-trap test-fault-trap-sabotage
test-lv2: test-lv2-plain test-lv2-asan test-lv2-tsan
# what a package build runs (the spec's %check, debian/rules' dh_auto_test): the plain tier, no sanitizer; a package
# build has no libtsan and may not map ThreadSanitizer's address space (#32, tests/package-check-plain.sh)
test-package: test-fake test-lv2-plain

lv2/tests/lv2_clap_test: lv2/tests/lv2_clap_test.c $(LV2_LIB) $(CORE_SO) lv2/tests/lv2_test_util.h $(LV2_FIXTURE_DIR)/lv2_direct_fixture.h $(LV2_FIXTURE_DIR)/lv2_fakes.h $(LV2_FIXTURE_DIR)/lv2_event_fixture.h $(LV2_FIXTURE_DIR)/lv2_ll_midi_fixture.h $(LV2_FIXTURE_DIR)/lv2_hints_fixture.h $(LV2_FIXTURE_DIR)/lv2_restate_fixture.h $(LV2_FIXTURE_DIR)/lv2_held_fixture.h
	$(CC) $(LV2_TEST_CFLAGS) $(CLAP_CFLAGS) -o $@ $< $(LV2_LIB) $(CRYPTO_LIBS) $(CORE_LINK_TEST) $(LV2_WRAP) -Wl,--wrap=pthread_create -ldl -lpthread -lm

# the in-process stage's fault trap (include/omx-clap/fault_trap.h, #319) against omx-fault.lv2, every arm in a child of its own: a
# guard-page overrun and a division by zero CONTAINED (the faulting instance dry, the other at -20 dB for every block
# after), a wild store and the host's own fault NOT
lv2/tests/lv2_fault_trap_test: lv2/tests/lv2_fault_trap_test.c $(LV2_LIB) $(CORE_SO) $(LV2_FIXTURE_DIR)/lv2_fault.h
	$(CC) $(LV2_TEST_CFLAGS) -I$(LV2_FIXTURE_DIR) $(CLAP_CFLAGS) -o $@ $< $(LV2_LIB) $(CRYPTO_LIBS) $(CORE_LINK_TEST) -ldl -lpthread -lm

.PHONY: test-fault-trap test-fault-trap-sabotage
test-fault-trap: lv2/tests/lv2_fault_trap_test build/lv2/omx-fault.lv2/omx-fault.so
	./lv2/tests/lv2_fault_trap_test build/lv2

# the trap broken in a copy of its source, the test built on it with the core's sources: each copy must go red.
# no-trap: built -DOMX_NO_TRAP, nothing installed, the contained faults kill their child. any-address: the region test
# dropped, so the wild store is swallowed too
FAULT_SAB_DIR = build/fault-trap-sabotage
test-fault-trap-sabotage: lv2/tests/lv2_fault_trap_test.c src/fault_trap.c $(CORE_SRC) $(CORE_HEADERS) $(LV2_LIB) build/lv2/omx-fault.lv2/omx-fault.so
	@mkdir -p $(FAULT_SAB_DIR)/any-address
	sed -e 's|if (sig == SIGFPE \|\| (a >= f->lo \&\& a < f->hi))|if (1)|' src/fault_trap.c > $(FAULT_SAB_DIR)/any-address/fault_trap.c
	! cmp -s src/fault_trap.c $(FAULT_SAB_DIR)/any-address/fault_trap.c
	for arm in no-trap any-address; do \
	    src=src/fault_trap.c; def=; \
	    if [ $$arm = no-trap ]; then def=-DOMX_NO_TRAP; else src=$(FAULT_SAB_DIR)/any-address/fault_trap.c; fi; \
	    $(CC) $(LV2_TEST_CFLAGS) -I$(LV2_FIXTURE_DIR) $(CLAP_CFLAGS) $$def -DOMX_CLAP_VERSION='"$(VERSION)"' -DOMX_CLAP_VERSION_NUM=$(VERSION_NUM)u \
	        -o $(FAULT_SAB_DIR)/$$arm.test lv2/tests/lv2_fault_trap_test.c $(filter-out src/fault_trap.c,$(CORE_SRC)) $$src src/abi_guard.S \
	        $(LV2_LIB) $(CRYPTO_LIBS) -ldl -lpthread -lm || exit 1; \
	    if ./$(FAULT_SAB_DIR)/$$arm.test build/lv2 > $(FAULT_SAB_DIR)/$$arm.log 2>&1; then \
	        echo "FAIL fault-trap sabotage $$arm: the test stayed green"; exit 1; fi; \
	    echo "ok   fault-trap sabotage $$arm: red ($$(grep -c '^FAIL' $(FAULT_SAB_DIR)/$$arm.log) checks failed)"; \
	done

# lv2/clap: the CLAP face of the adapter, and the arms whose body is libomx-clap's run through it
# lv2_param_order's out-of-memory path: its allocation failing answers -1 and leaks nothing (lv2_param_order.h)
lv2/tests/lv2_param_order_test: lv2/tests/lv2_param_order_test.c lv2/core/lv2_param_order.h lv2/core/lv2_core.h
	$(CC) -Iinclude -Isrc -Ilv2/core -DOMX_ABI_LV2 $(LV2_CFLAGS) $(CFLAGS) -Werror -o $@ lv2/tests/lv2_param_order_test.c
.PHONY: test-lv2-param-order
test-lv2-param-order: lv2/tests/lv2_param_order_test
	./lv2/tests/lv2_param_order_test

# the data bundle that gives Pianoteq 9 Zynthian's order: a copy of zynthian-sys's, no plugin of its own, its priorities
# joining the plugin's own data through rdfs:seeAlso (lv2_param_order.h)
LV2_LAYOUT_BUNDLES = build/lv2/zynthian-pianoteq-layout.lv2/manifest.ttl
build/lv2/zynthian-pianoteq-layout.lv2/manifest.ttl: $(wildcard $(LV2_FIXTURE_DIR)/zynthian-pianoteq-layout.lv2/*.ttl)
	@mkdir -p $(@D)
	cp $(LV2_FIXTURE_DIR)/zynthian-pianoteq-layout.lv2/*.ttl $(@D)/

test-lv2-clap: lv2/tests/lv2_clap_test $(LV2_BUNDLES) $(LV2_HINTS_BUNDLES) $(LV2_LAYOUT_BUNDLES)
	./lv2/tests/lv2_clap_test build/lv2

# each guard of the no-copy adapter broken in a copy of the sources, tests/lv2_direct_sabotage.sh
.PHONY: test-lv2-direct-sabotage
test-lv2-direct-sabotage:
	bash tests/lv2_direct_sabotage.sh

# each guard of a value stated after a restore broken in a copy of the sources, tests/lv2_restate_sabotage.sh
.PHONY: test-lv2-restate-sabotage
test-lv2-restate-sabotage:
	bash tests/lv2_restate_sabotage.sh

# each guard of a note held over a state broken in a copy of the sources, tests/lv2_held_sabotage.sh
.PHONY: test-lv2-held-sabotage
test-lv2-held-sabotage:
	bash tests/lv2_held_sabotage.sh

# the adapter's cost per process() call at 96 and 192 kHz, quantum 128: figures printed, nothing judged
lv2/tests/lv2_cost: lv2/tests/lv2_cost.c $(LV2_LIB) lv2/tests/lv2_test_util.h include/omx-clap/raw.h
	$(CC) $(LV2_TEST_CFLAGS) $(CLAP_CFLAGS) -o $@ $< $(LV2_LIB) $(CRYPTO_LIBS) -ldl -lpthread -lm

# the adapter as a program outside this tree sees it: installed into a prefix of its own, found through its pkg-config
# file and linked by that alone
lv2/tests/lv2_link_test: lv2/tests/lv2_link_test.c $(LV2_LIB) omx-clap-lv2.pc.in omx-clap.pc.in include/omx-clap/raw.h
	rm -rf build/lv2-stage
	$(MAKE) install-lib install-lv2 PREFIX=$(CURDIR)/build/lv2-stage/usr LIBDIR=$(CURDIR)/build/lv2-stage/usr/lib
	$(PKG_CONFIG) --exists clap || printf 'Name: clap\nDescription: the headers named by CLAP_CFLAGS\nVersion: 1\nCflags: $(CLAP_CFLAGS)\n' > build/lv2-stage/usr/lib/pkgconfig/clap.pc
	export PKG_CONFIG_PATH=$(CURDIR)/build/lv2-stage/usr/lib/pkgconfig$${PKG_CONFIG_PATH:+:$$PKG_CONFIG_PATH}; $(CC) -O2 -Wall -Wextra -Werror -std=gnu99 -D_GNU_SOURCE -o $@ $< \
	    $$($(PKG_CONFIG) --cflags --libs omx-clap-lv2)

test-lv2-link: lv2/tests/lv2_link_test build/lv2/omx-host-fixture.lv2/omx-host-fixture.so
	./lv2/tests/lv2_link_test $(abspath build/lv2/omx-host-fixture.lv2)

# an LV2 plugin through the host over jack in the same kind of namespace: the fixture bundles on LV2_PATH, lv2:<uri> and the
# bare URI, the adapter's refusals with their codes in the reply, the control ports by symbol, lv2:enabled as the bypass,
# state, presets by URI and remove; the host links the adapter and not lilv
test-jack-lv2: $(PROG) $(LV2_BUNDLES) tests/fake.clap tests/jack_meter_source tests/jack_synth_probe
	@! readelf -d $(PROG) | grep -q 'liblilv' && echo "ok   $(PROG) does not link lilv: the adapter dlopens it"
	./tests/jack_lv2_e2e.sh

# patch_set and patch_get, sabotaged: the verbs unregistered and the numeric property's parameter path dropped, each
# arm red on the check that names it, the tree's own test-jack-lv2 green first
test-jack-lv2-patch-sabotage:
	bash tests/patch_verbs_sabotage.sh

# the fixture bundle three ways, bit for bit, in a PipeWire of its own: through mod-host, through this host's adapter
# (add lv2:<uri>) and through the adapter in process; IDENTITY_ARMS="lv2 inproc" where mod-host is not installed
test-identity-lv2: $(PROG) tests/jack_identity build/bench/inproc $(LV2_BUNDLES)
	IDENTITY_FIXTURE=1 ./tests/clap_lv2_identity.sh

lv2-cost: lv2/tests/lv2_cost build/lv2/omx-lv2-fakes.lv2/omx-lv2-fakes.so
	./lv2/tests/lv2_cost build/lv2/omx-lv2-fakes.lv2
.PHONY: lv2-cost

# the stage-2 oracle's kinds, each needing a fixture: exits 1 and names the missing ones. Not in test-lv2 until all five have one.
lv2-stage2-kinds:
	@bash lv2/tests/stage2_kinds.sh
	@mkdir -p build/lv2/empty-fixtures && if STAGE2_FIXTURES=$(abspath build/lv2/empty-fixtures) bash lv2/tests/stage2_kinds.sh >/dev/null 2>&1; then \
	    echo "FAIL lv2-stage2-kinds passes with no fixture at all: the check's exit status is not trusted"; exit 1; fi; \
	echo "ok   the kinds check fails on an empty fixture tree"
.PHONY: lv2-stage2-kinds

# the fixture bundles against the LV2 specifications, with lv2_validate (the lv2 package's) when it is installed; the
# Pianoteq layout bundle is data about another bundle's parameters, undefined without it, so it is not validated alone;
# the order twins' bundle holds two shapes the specifications do not define on purpose, and lv2_validate must report
# those and nothing else (lv2/tests/lv2_validate_offspec.sh)
test-lv2-validate: $(LV2_BUNDLES)
	@if command -v lv2_validate >/dev/null && command -v sord_validate >/dev/null; then \
	    for b in build/lv2/*.lv2; do case $$b in *zynthian-pianoteq-layout.lv2|*omx-patch-order.lv2) continue;; esac; lv2_validate $$b/*.ttl 2>&1 | tail -1 | tee build/lv2/validate.txt; grep -q '^Found 0 errors' build/lv2/validate.txt || exit 1; done; \
	    ./lv2/tests/lv2_validate_offspec.sh build/lv2/omx-patch-order.lv2 || exit 1; \
	    echo "ok   every fixture bundle validates"; \
	else echo "lv2_validate or sord_validate is not installed: the fixture bundles were not validated"; fi
.PHONY: test-lv2-validate

# ---- the hosting-paths bench (https://openmixer.org/notes/hosting-paths-compared) ----

# the probe (source and recorder over jack), the in-process host (a PipeWire filter over the core and the adapter) and
# the bench-only bridge that hands omx-clap-host LV2 plugins through the adapter; none of them is installed
PIPEWIRE_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags libpipewire-0.3 2>/dev/null)
PIPEWIRE_LIBS ?= $(shell $(PKG_CONFIG) --libs libpipewire-0.3 2>/dev/null)
BENCH_TOOLS = build/bench/probe build/bench/inproc build/bench/omx-lv2-bridge.clap

build/bench/probe: bench/probe.c
	@mkdir -p $(@D)
	$(CC) $(JACK_CFLAGS) $(CFLAGS) -Werror -o $@ $< $(JACK_LIBS) -lm

build/bench/inproc: bench/inproc.c $(LV2_LIB) $(CORE_SO)
	@mkdir -p $(@D)
	$(CC) -Iinclude -Isrc -Ilv2/core -Ilv2/clap $(CLAP_CFLAGS) $(PIPEWIRE_CFLAGS) $(CFLAGS) -o $@ $< $(LV2_LIB) $(CRYPTO_LIBS) $(CORE_LINK_TEST) $(PIPEWIRE_LIBS) -ldl -lpthread -lm

build/bench/omx-lv2-bridge.clap: bench/lv2_bridge.c $(LV2_LIB)
	@mkdir -p $(@D)
	$(CC) -Ilv2/core -Ilv2/clap $(CLAP_CFLAGS) $(CFLAGS) -Werror -shared -o $@ $< $(LV2_LIB) $(CRYPTO_LIBS) -ldl -lpthread -lm

bench-tools: $(PROG) $(BENCH_TOOLS) tests/fault-0.clap tests/fault-14.clap build/lv2/omx-lv2-fakes.lv2/omx-lv2-fakes.so
.PHONY: bench bench-tools

# every path at every rate and quantum, BENCH_REPS times for BENCH_SECONDS each, then the crash drill; results under
# BENCH_OUT. Runs in private PipeWire graphs only (each run a namespace of its own); never against a live graph.
BENCH_PATHS ?= modhost clap adapter inproc-clap inproc-lv2
BENCH_RATES ?= 48000 96000
BENCH_QUANTA ?= 64 128 256 512
BENCH_REPS ?= 3
BENCH_SECONDS ?= 60
BENCH_OUT ?= build/bench/results
BENCH_IDLE_HOLD ?= default
BENCH_CRASH ?= 1
bench: bench-tools
	BENCH_PATHS="$(BENCH_PATHS)" BENCH_RATES="$(BENCH_RATES)" BENCH_QUANTA="$(BENCH_QUANTA)" BENCH_REPS=$(BENCH_REPS) \
	    BENCH_SECONDS=$(BENCH_SECONDS) BENCH_IDLE_HOLD=$(BENCH_IDLE_HOLD) BENCH_CRASH=$(BENCH_CRASH) ./bench/bench.sh $(BENCH_OUT)

# ---- the libFuzzer harnesses (fuzz/README.md) ----

# One harness per reader of bytes from disk: the preset file (fuzz_preset), the state body it carries (fuzz_state) and
# the manifest.ttl the host reads without lilv (fuzz_manifest); clang with libFuzzer, AddressSanitizer and
# UndefinedBehaviorSanitizer, into build/fuzz/. A harness links its own file, the allocation count (fuzz/alloc.c) and
# the reader's source, compiled with fuzz/alloc.h forced on it; nothing else. The ordinary build is not touched.
#   make fuzz                    build every harness
#   make fuzz-run FUZZ_TIME=60   fuzz each from its seed corpus; red on any crash, the input left in fuzz/findings/
#   make fuzz-sabotage           each mutant of fuzz/sabotage/ must make its harness abort at the check it names
#   make fuzz-records            each check's mutant: and input: record, alone, must make that check abort on that seed
#   make fuzz-coverage           the coverage witness: llvm-cov over the corpus, held to fuzz/coverage-floor.txt
#   make fuzz-coverage-self      the seed floor's own guards, sabotaged, each must turn it red; needs no build
#   make fuzz-static             each harness linked fully static with a plain driver, over its corpus
#   make fuzz-corpus            write fuzz/corpus/ again from the fixtures; fuzz-corpus-check: it is what they give
FUZZ_CC        ?= clang
FUZZ_TIME      ?= 60
FUZZ_BUILD     := build/fuzz
FUZZ_HARNESSES := preset state manifest
FUZZ_SAN       := -fsanitize=address,undefined -fno-sanitize-recover=all
FUZZ_CFLAGS    := -O1 -g -std=gnu99 -D_GNU_SOURCE -Wall -Wextra -Werror -fno-omit-frame-pointer
FUZZ_READER_preset   := src/preset_file.c
FUZZ_READER_state    := src/preset_file.c
FUZZ_READER_manifest := src/lv2_locate.c
FUZZ_DEPS      := fuzz/fuzz.h fuzz/alloc.h fuzz/alloc.c src/preset_file.c src/preset_file.h src/lv2_locate.c src/lv2_locate.h

# $(1): the flags of the build; the reader is instrumented for the fuzzer's feedback without linking it
define fuzz_build
	@mkdir -p $(@D)
	$(FUZZ_CC) $(1) -fsanitize=fuzzer-no-link -Iinclude -Isrc $(PROTOCOL_CFLAGS) -include fuzz/alloc.h -c -o $@.reader.o $(FUZZ_READER_$*)
	$(FUZZ_CC) $(1) -fsanitize=fuzzer -Iinclude -Isrc -Ifuzz $(PROTOCOL_CFLAGS) -o $@ $< fuzz/alloc.c $@.reader.o -lm
endef

$(FUZZ_BUILD)/fuzz_%: fuzz/fuzz_%.c $(FUZZ_DEPS)
	$(call fuzz_build,$(FUZZ_CFLAGS) $(FUZZ_SAN))

fuzz: $(FUZZ_HARNESSES:%=$(FUZZ_BUILD)/fuzz_%)

fuzz-run: fuzz
	FUZZ_BUILD=$(FUZZ_BUILD) FUZZ_TIME=$(FUZZ_TIME) fuzz/run.sh $(FUZZ_HARNESSES)

fuzz-sabotage:
	FUZZ_BUILD=$(FUZZ_BUILD) MAKE="$(MAKE)" fuzz/sabotage.sh

# each record built plain and native with fuzz/standalone.c, no sanitizer, as OSS Verify's coverage build is
fuzz-records:
	FUZZ_BUILD=$(FUZZ_BUILD) FUZZ_CC=$(FUZZ_CC) PROTOCOL_CFLAGS='$(PROTOCOL_CFLAGS)' fuzz/records.sh

# the coverage witness: the same harnesses without sanitizers, instrumented for llvm-cov, each run once over its seed
# corpus; the llvm-cov and llvm-profdata of FUZZ_CC's own LLVM
FUZZ_COV_BUILD := $(FUZZ_BUILD)/cov
FUZZ_COV_FLAGS := -O0 -g -std=gnu99 -D_GNU_SOURCE -Wall -Wextra -Werror -fprofile-instr-generate -fcoverage-mapping
LLVM_COV       ?= llvm-cov
LLVM_PROFDATA  ?= llvm-profdata

$(FUZZ_COV_BUILD)/fuzz_%: fuzz/fuzz_%.c $(FUZZ_DEPS)
	$(call fuzz_build,$(FUZZ_COV_FLAGS))

fuzz-coverage: $(FUZZ_HARNESSES:%=$(FUZZ_COV_BUILD)/fuzz_%)
	@set -e; for h in $(FUZZ_HARNESSES); do \
	  rm -f $(FUZZ_COV_BUILD)/$$h.profraw; \
	  LLVM_PROFILE_FILE=$(FUZZ_COV_BUILD)/$$h.profraw $(FUZZ_COV_BUILD)/fuzz_$$h -runs=0 fuzz/corpus/$$h/ \
	      >$(FUZZ_COV_BUILD)/$$h.log 2>&1 || \
	    { cat $(FUZZ_COV_BUILD)/$$h.log; echo "fuzz-coverage: fuzz_$$h failed on its own corpus"; exit 1; }; \
	  $(LLVM_PROFDATA) merge -sparse $(FUZZ_COV_BUILD)/$$h.profraw -o $(FUZZ_COV_BUILD)/$$h.profdata; \
	done
	@LLVM_COV=$(LLVM_COV) LLVM_PROFDATA=$(LLVM_PROFDATA) fuzz/coverage.sh $(FUZZ_COV_BUILD) $(FUZZ_HARNESSES)

# the seed floor's own two guards, against itself: an empty fuzz/reach.txt and an entry naming a harness the run does
# not know must each turn it red; needs no build
fuzz-coverage-self:
	fuzz/coverage.sh --self-test

# the same harnesses driven by fuzz/standalone.c instead of libFuzzer and linked fully static, each run over its corpus:
# the build a verifier that brings its own driver takes. Needs the static libc (glibc-static)
FUZZ_STATIC_BUILD := $(FUZZ_BUILD)/static
FUZZ_STATIC_FLAGS := -O2 -g -std=gnu99 -D_GNU_SOURCE -Wall -Wextra -Werror

$(FUZZ_STATIC_BUILD)/fuzz_%: fuzz/fuzz_%.c fuzz/standalone.c $(FUZZ_DEPS)
	@mkdir -p $(@D)
	$(FUZZ_CC) $(FUZZ_STATIC_FLAGS) -Iinclude -Isrc $(PROTOCOL_CFLAGS) -include fuzz/alloc.h -c -o $@.reader.o $(FUZZ_READER_$*)
	$(FUZZ_CC) $(FUZZ_STATIC_FLAGS) -static -Iinclude -Isrc -Ifuzz $(PROTOCOL_CFLAGS) -o $@ $< fuzz/alloc.c fuzz/standalone.c $@.reader.o -lm

fuzz-static: $(FUZZ_HARNESSES:%=$(FUZZ_STATIC_BUILD)/fuzz_%)
	@set -e; for h in $(FUZZ_HARNESSES); do \
	  echo "fuzz_$$h, static: $$($(FUZZ_STATIC_BUILD)/fuzz_$$h fuzz/corpus/$$h/*)"; done

# the seed corpus is written from the tree's own fixtures (fuzz/gen-corpus.c), never from a network, and committed
$(FUZZ_BUILD)/gen-corpus: fuzz/gen-corpus.c fuzz/fuzz.h src/preset_file.c src/preset_file.h src/lv2_locate.h
	@mkdir -p $(@D)
	$(FUZZ_CC) -O1 -g -std=gnu99 -Wall -Wextra -Werror -Iinclude -Isrc $(PROTOCOL_CFLAGS) -isystem $(OMX_CONTRACT_DIR)/include -o $@ fuzz/gen-corpus.c src/preset_file.c -lm

fuzz-corpus: $(FUZZ_BUILD)/gen-corpus
	rm -rf fuzz/corpus
	$(FUZZ_BUILD)/gen-corpus fuzz/corpus

fuzz-corpus-check: $(FUZZ_BUILD)/gen-corpus
	@set -e; tmp=$$(mktemp -d); trap 'rm -rf $$tmp' EXIT; \
	$(FUZZ_BUILD)/gen-corpus $$tmp/corpus; diff -r $$tmp/corpus fuzz/corpus; echo "the seed corpus is current"

.PHONY: fuzz fuzz-run fuzz-sabotage fuzz-records fuzz-coverage fuzz-coverage-self fuzz-static fuzz-corpus fuzz-corpus-check

# no test or bench writes its own NUL-framed send, and none reads the Python client from plugin-hostd's tree: the clients
# above are the one (tests/protocol_client_check.sh, which proves it can see each before it looks)
.PHONY: test-protocol-client
test-protocol-client:
	sh tests/protocol_client_check.sh

# the preset verbs and bundle_add over the socket (docs/presets.md): fake_synth's preset-discovery factory, preset files,
# and the LV2 fixture bundles through the adapter, in a private PipeWire (tests/jack_presets_e2e.sh)
.PHONY: test-jack-presets
test-jack-presets: $(PROG) $(SCAN_PROG) tests/fake_synth.clap tests/fake_mover.clap tests/fake_ext.clap build/lv2/omx-host-fixture.lv2/omx-host-fixture.so build/lv2/omx-path-fixture.lv2/omx-path-fixture.so \
                   build/lv2/omx-property-fixture.lv2/omx-property-fixture.so build/lv2/omx-patch-fixture.lv2/omx-patch-fixture.so
	OMX_REPLY_HOST_NO_PARAM_CONTRACT_RESP='$(call host_declared,OMX_REPLY_HOST_NO_PARAM_CONTRACT_RESP)' bash tests/jack_presets_e2e.sh

.PHONY: test-state-busy
test-state-busy: tests/clap_state_busy_test tests/fake_state.clap
	./tests/clap_state_busy_test $(abspath tests/fake_state.clap)

# the guarded plugin call against plugins that break the calling convention (tests/abi_guard_test.c), and its cost per
# call (tests/abi_guard_bench.c, not a gate: it prints)
tests/abi_guard_test: tests/abi_guard_test.c src/abi_guard.S include/omx-clap/abi_guard.h
	$(CC) $(CFLAGS) -o $@ tests/abi_guard_test.c src/abi_guard.S

tests/abi_guard_bench: tests/abi_guard_bench.c src/abi_guard.S include/omx-clap/abi_guard.h
	$(CC) $(CFLAGS) -o $@ tests/abi_guard_bench.c src/abi_guard.S

# what the host adds per call and per sample on an empty plugin, split by guard (tests/hosted_cost_bench.c, not a gate:
# it prints); -O2, the level an engine compiles the inline body at
tests/hosted_cost_bench: tests/hosted_cost_bench.c $(CORE_SO)
	$(CC) $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) -O2 -g -std=gnu99 -D_GNU_SOURCE -pthread -Iinclude -Isrc -o $@ $< $(CORE_LINK_TEST) -lm

# the same bench with its LV2 and mixed chains: a binary of its own, as test-hosted-clamp holds the plain one to no libm
tests/hosted_cost_bench_lv2: tests/hosted_cost_bench.c $(CORE_SO) $(LV2_LIB) include/omx-clap/chain.h
	$(CC) $(CLAP_CFLAGS) $(DSP_CFLAGS) $(PIN_CFLAGS) $(LV2_CFLAGS) -DHOSTED_COST_LV2 -O2 -g -std=gnu99 -D_GNU_SOURCE -pthread -Iinclude -Isrc -Ilv2/core -Ilv2/clap -o $@ $< $(LV2_LIB) $(CRYPTO_LIBS) $(CORE_LINK_TEST) -ldl -lm

# every plugin of an LV2 directory through the adapter: one line per plugin, tests/lv2_direct_identity.sh compares two trees'
lv2/tests/lv2_direct_identity: lv2/tests/lv2_direct_identity.c $(LV2_LIB) include/omx-clap/raw.h
	$(CC) $(LV2_TEST_CFLAGS) $(CLAP_CFLAGS) -o $@ $< $(LV2_LIB) $(CRYPTO_LIBS) -ldl -lpthread -lm

tests/hosted_clamp_test: tests/hosted_clamp_test.c include/omx-clap/hosted_stage.h
	$(CC) $(CLAP_CFLAGS) $(DSP_CFLAGS) -O2 -g -std=gnu99 -D_GNU_SOURCE -Iinclude -Isrc -o $@ $< -lm

.PHONY: test-hosted-clamp
test-hosted-clamp: tests/hosted_clamp_test tests/hosted_cost_bench
	tests/hosted_clamp_test
	tests/hosted_clamp_no_libm.sh tests/hosted_cost_bench

# a chain of empty plugins costs no more on silence than on the tone: the silence the host reads for a plugin's sleep is
# read only for a plugin that can sleep on it (tests/hosted_cost_bench.c --silence-gate)
.PHONY: test-silence-cost
test-silence-cost: tests/hosted_cost_bench
	tests/hosted_cost_bench --silence-gate

.PHONY: test-abi-guard bench-abi-guard
test-abi-guard: tests/abi_guard_test
	tests/abi_guard_test
	@set -e; o=$$(mktemp -d); trap 'rm -rf "$$o"' EXIT; \
	  sed 's/OMX_ABI_A(0.5)/OMX_ABI_A(5)/' tests/abi_guard_float_refused.c > $$o/int.c; \
	  $(CC) $(filter-out -MMD -MP,$(CFLAGS)) -Iinclude -Isrc -c -o $$o/int.o $$o/int.c \
	    || { echo "FAIL the control, an int through OMX_ABI_A, did not compile"; exit 1; }; \
	  if $(CC) $(filter-out -MMD -MP,$(CFLAGS)) -c -o $$o/double.o tests/abi_guard_float_refused.c 2> $$o/err; then \
	    echo "FAIL a double through OMX_ABI_A compiled"; exit 1; fi; \
	  grep -q omx_abi_float_refused $$o/err || { echo "FAIL the double was refused for another reason:"; cat $$o/err; exit 1; }; \
	  echo "ok   a double through OMX_ABI_A does not compile, refused by omx_abi_float_refused; an int does"

bench-abi-guard: tests/abi_guard_bench
	tests/abi_guard_bench

# no workflow sizes its parallel jobs from the host's nproc (tools/no-host-nproc.sh: its self-test, then the scan)
.PHONY: test-no-host-nproc
test-no-host-nproc:
	sh tools/no-host-nproc.sh --self-test
	sh tools/no-host-nproc.sh

# No packaging/deps.txt (owner ruling 2026-11-24): there is no floor to render. make deps-check runs Open-Mixer/.github's deps-render in
# its check mode, which then holds the spec, debian/control and workflows to its floors-only rule alone (name a checkout of
# that repository: make deps-check DOTGITHUB=<dir>).
DOTGITHUB ?=
.PHONY: deps-check
deps-check:
	@test -n "$(DOTGITHUB)" || { echo "$@: name a checkout of Open-Mixer/.github: make $@ DOTGITHUB=<dir>" >&2; exit 2; }
	$(DOTGITHUB)/.github/actions/deps-render/render.sh --check .

# The contract ratchet (omx-contract's omx-contract-ratchet, docs/contract-ratchet.md there; never a copy here, #324): every
# function of the tree a change touches, in C, JavaScript and Python, internal ones too, states PRE: and POST: (or doxygen's
# @pre and @post) in its doc comment and checks both, and a struct that keeps state its @invariant; judged against the merge
# base with devel (CONTRACT_BASE=<ref> names another), so only touched code is held to it and nothing is rewritten in bulk.
# OMX_CONTRACT_RATCHET=<command> runs another build of the tool.
OMX_CONTRACT_RATCHET ?= omx-contract-ratchet
.PHONY: contract-ratchet
contract-ratchet:
	$(OMX_CONTRACT_RATCHET) --self-test
	$(OMX_CONTRACT_RATCHET) .
