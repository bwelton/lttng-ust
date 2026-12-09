# SPDX-License-Identifier: LGPL-2.1-only

AUTOMAKE_OPTIONS = subdir-objects

AM_CPPFLAGS += -I$(top_srcdir)/tests/utils
AM_CPPFLAGS += -DLTTNG_UST_APP_COMMAND_TEST

noinst_PROGRAMS = \
	test_ust_app_command \
	test_ust_app_command_live

test_ust_app_command_SOURCES = \
	test_ust_app_command.c \
	$(top_srcdir)/src/lib/lttng-ust/lttng-ust-app-command.c \
	$(top_srcdir)/src/lib/lttng-ust/lttng-ust-app-command.h
test_ust_app_command_LDADD = \
	$(top_builddir)/src/lib/lttng-ust-ctl/liblttng-ust-ctl.la \
	$(top_builddir)/tests/utils/libtap.a \
	-lurcu -lurcu-common

test_ust_app_command_live_SOURCES = test_ust_app_command_live.c
test_ust_app_command_live_CPPFLAGS = \
	$(AM_CPPFLAGS) \
	-DLTTNG_UST_TEST_LIBDIR=\"$(abs_top_builddir)/src/lib\"
test_ust_app_command_live_LDFLAGS = -Wl,--export-dynamic
test_ust_app_command_live_LDADD = \
	$(top_builddir)/src/lib/lttng-ust-ctl/liblttng-ust-ctl.la \
	$(top_builddir)/tests/utils/libtap.a \
	$(DL_LIBS) \
	-lurcu -lurcu-common
