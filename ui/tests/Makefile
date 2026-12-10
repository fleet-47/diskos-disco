# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
# Off-device host tests for diskOS pure-logic modules (arch#5 harness).
# Native x86-64 build with sanitizers + CFG_* paths pointed at a temp dir. Does NOT touch the
# device build (separate dir, separate Makefile). Run: make -C tests run
CC ?= cc
CFLAGS := -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
TDIR := /tmp/diskos_cfgtest
DEFS := -DCFG_PATH='"$(TDIR)/diskos.conf"' -DCFG_DIR='"$(TDIR)"' \
        -DLEGACY_CONF='"$(TDIR)/nolegacy1"' -DLEGACY_SWIPE='"$(TDIR)/nolegacy2"'

config_test: ../config.c config_test.c ../config.h
	$(CC) $(CFLAGS) $(DEFS) -I.. ../config.c config_test.c -o $@

playstate_test: ../playstate.c playstate_test.c ../playstate.h
	$(CC) $(CFLAGS) -I.. ../playstate.c playstate_test.c -o $@

battcycle_test: ../battcycle.c battcycle_test.c ../battcycle.h
	$(CC) $(CFLAGS) -I.. ../battcycle.c battcycle_test.c -o $@

fileops_test: fileops_test.c ../fileops.c
	$(CC) $(CFLAGS) -D_GNU_SOURCE -DLV_CONF_INCLUDE_SIMPLE -ffunction-sections -fdata-sections -I.. $< -Wl,--gc-sections -pthread -o $@

apps_shortcut_test: apps_shortcut_test.c ../apps.c ../config.c ../md5.c
	$(CC) $(CFLAGS) $(subst diskos_cfgtest,diskos_shortcuttest,$(DEFS)) -D_GNU_SOURCE -DLV_CONF_INCLUDE_SIMPLE -ffunction-sections -fdata-sections -I.. $< ../config.c ../md5.c -Wl,--gc-sections -o $@

.PHONY: review
review: fileops_test apps_shortcut_test
	./fileops_test
	./apps_shortcut_test

# Reader document (reader_doc.c with reader_scan.c and reader_store.c) through its interface. Inputs stay outside
# the repo: make reader READER_BOOK=/path/book.md READER_SPEC=/path/spec-examples READER_STORE_DIR=/path/empty-dir
MD4C := ../vendor/lv_markdown/deps/md4c/md4c.c
READER_SRCS := ../reader_doc.c ../reader_scan.c ../reader_store.c
READER_HDRS := ../reader_doc.h ../reader_doc_int.h ../reader_scan.h ../reader_store.h
reader_doc_test: reader_doc_test.c $(READER_SRCS) $(READER_HDRS) $(MD4C)
	$(CC) $(CFLAGS) -I.. reader_doc_test.c $(READER_SRCS) $(MD4C) -o $@
reader_doc_small_test: reader_doc_test.c $(READER_SRCS) $(READER_HDRS) $(MD4C)
	$(CC) $(CFLAGS) -DREADER_SMALL -DRS_CHUNK_BYTES=512 -DRS_CHUNK_LINES=16 -DRS_SEGMENT_MAX=200 -DRS_CHECKPOINTS=4 -DRS_SCAN_SLICE=300 \
	  -DRD_SEAMS=2 -DRD_TOPS=4 -I.. reader_doc_test.c $(READER_SRCS) $(MD4C) -o $@
.PHONY: reader
reader: reader_doc_test reader_doc_small_test
	READER_BOOK="$(READER_BOOK)" READER_SPEC="$(READER_SPEC)" READER_DOC2="$(READER_DOC2)" READER_STORE_DIR="$(READER_STORE_DIR)" ./reader_doc_test
	READER_BOOK="$(READER_BOOK)" READER_SPEC="$(READER_SPEC)" READER_DOC2="$(READER_DOC2)" READER_STORE_DIR="$(READER_STORE_DIR)" ./reader_doc_small_test

.PHONY: run clean
run: config_test playstate_test battcycle_test
	./config_test
	@echo "--- playstate ---"
	./playstate_test
	@echo "--- battcycle ---"
	./battcycle_test

clean:
	rm -f config_test playstate_test battcycle_test fileops_test apps_shortcut_test reader_doc_test reader_doc_small_test
