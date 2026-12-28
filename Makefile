# SPDX-License-Identifier: AGPL-3.0-or-later
CC ?= cc
CFLAGS ?= -O3 -march=native -ffast-math -fno-finite-math-only
override CFLAGS += -std=gnu11 -Wall -Wextra -D_GNU_SOURCE -Idsp
SEARCH = dsp/pss.c dsp/sss.c dsp/fft.c dsp/mib.c dsp/fec.c dsp/snaps.c

all: build/lte_search build/lte_sib1 build/lte_inspect build/lte_fold build/lte_stack
build/lte_search: dsp/search.c $(SEARCH) dsp/lte.h dsp/cell_search.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ dsp/search.c $(SEARCH) -lm
build/lte_sib1: dsp/sib_main.c dsp/sib.c dsp/grant.c dsp/sib1.c dsp/si.c $(SEARCH) dsp/lte.h dsp/cell_search.h dsp/scan.h dsp/uper.h dsp/grant.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ dsp/sib_main.c dsp/sib.c dsp/grant.c dsp/sib1.c dsp/si.c $(SEARCH) -lm
build/lte_inspect: dsp/inspect.c $(SEARCH) dsp/lte.h dsp/cell_search.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ dsp/inspect.c $(SEARCH) -lm
build/lte_fold: dsp/fold.c dsp/clean.c $(SEARCH) dsp/lte.h dsp/cell_search.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ dsp/fold.c dsp/clean.c $(SEARCH) -lm
build/si.so: dsp/si.c dsp/sib1.c dsp/scan.h dsp/uper.h
	@mkdir -p build
	$(CC) $(CFLAGS) -shared -fPIC -o $@ dsp/si.c dsp/sib1.c
build/lte_stack: dsp/stack.c dsp/clean.c dsp/sib.c dsp/grant.c dsp/sib1.c $(SEARCH) dsp/lte.h dsp/scan.h dsp/uper.h dsp/grant.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ dsp/stack.c dsp/clean.c dsp/sib.c dsp/grant.c dsp/sib1.c $(SEARCH) -lm
build/lte_gen: tests/lte_gen.c tests/cell.c tests/cell.h dsp/grant.c dsp/grant.h $(SEARCH) dsp/lte.h dsp/cell_search.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ tests/lte_gen.c tests/cell.c dsp/grant.c $(SEARCH) -lm
build/cell.so: tests/cell.c tests/cell.h dsp/grant.c dsp/grant.h $(SEARCH) dsp/lte.h dsp/cell_search.h
	@mkdir -p build
	$(CC) $(CFLAGS) -shared -fPIC -o $@ tests/cell.c dsp/grant.c $(SEARCH) -lm
build/lte_air.so: tests/lte_gen.c tests/cell.c tests/cell.h dsp/grant.c dsp/grant.h $(SEARCH) dsp/lte.h dsp/cell_search.h
	@mkdir -p build
	$(CC) $(CFLAGS) -shared -fPIC -o $@ tests/lte_gen.c tests/cell.c dsp/grant.c $(SEARCH) -lm
build/pico_scan.so: tests/pico_host.c pico/scan.c pico/round.c pico/radio.c pico/sync.c pico/log.c pico/logger.c pico/upload.c pico/ident.c pico/decode.c dsp/grant.c dsp/fec.c dsp/mib.c dsp/sib1.c pico/ident.h pico/decode.h pico/scan.h pico/round.h pico/radio.h pico/sync.h pico/bus.h pico/log.h pico/logger.h pico/upload.h pico/battery.h
	@mkdir -p build
	$(CC) $(CFLAGS) -fwrapv -shared -fPIC -o $@ tests/pico_host.c pico/scan.c pico/round.c pico/radio.c pico/sync.c pico/log.c pico/logger.c pico/upload.c pico/ident.c pico/decode.c dsp/grant.c dsp/fec.c dsp/mib.c dsp/sib1.c -lm
# "make -j4 test": the groups run side by side
READER = pico/ident.c pico/decode.c dsp/grant.c dsp/fec.c dsp/mib.c dsp/sib1.c
build/pico_replay: tests/pico_replay.c $(READER) pico/ident.h pico/decode.h dsp/grant.h dsp/lte.h dsp/scan.h dsp/uper.h
	@mkdir -p build
	$(CC) $(CFLAGS) -fwrapv -o $@ tests/pico_replay.c $(READER) -lm
TESTS = test_makefile test_track test_sweep test_driver test_wifi test_firmware test_bcm43430 test_cyw43439 test_pico test_pico_scan.Scan test_pico_scan.Rounds test_pico_scan.Asking $(addprefix test_pico_scan.Identity.test_,operator_and_identity clock_begins_anew clock_slips gives_up_in_time whole_width_and_four_antennas weak_and_beside_another learns_from_strong_cells troubles) test_pico_log.Flash test_pico_log.Observing test_pico_log.Nowhere $(addprefix test_pico_log.Named.test_,reads_each_cell_once short_looks always_all_of_it upload not_for_ever trouble_while_reading) test_pico_log.Times test_pico_log.Which test_pico_log.ItsOwnUpload test_probe test_locate test_search.Identity test_search.Search \
	$(addprefix test_listen.Listen.test_,operator_and_identity cell_without_sib1 every_piece_as_often cells_as_typed) \
	test_neighbours.Parts $(addprefix test_neighbours.Whole.test_,whole weak_and_the_clocks_drift learns_from_late_recordings never_sent time_is_over silent_cell a_plain_scan_only_mentions_it count_of_frames_not_heard) \
	test_cell.Same $(addprefix test_cell.Read.test_,by_the_pi5 by_the_pico) \
	$(addprefix test_search.Scan.test_,band_7 long_captures_fail deaf_channel chip_with_another_sample_rate)
test: $(TESTS:%=run-%)
$(TESTS:%=run-%): run-%: build/lte_search build/lte_sib1 build/lte_inspect build/lte_fold build/lte_stack build/lte_gen build/lte_air.so build/pico_scan.so build/si.so build/cell.so
	@python3 -B -m unittest tests.$*
clean:
	rm -rf build
.PHONY: all test clean $(TESTS:%=run-%)
