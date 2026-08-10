# SPDX-License-Identifier: MIT
# Makefile.am

AUTOMAKE_OPTIONS = foreign
bin_PROGRAMS = erofs2tar

erofs2tar_SOURCES = main.c
erofs2tar_CFLAGS = -Wall -I$(top_srcdir)/include
erofs2tar_LDADD = $(top_builddir)/lib/liberofs.la $(LIBEROFS_LIBS)
