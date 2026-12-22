# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

all: left.o right.o

left.o right.o: source.c
	$(CC) -O2 -c $< -o $@

# P7 holds the object count and source fixed while varying worker concurrency.
objects := $(foreach tens,0 1 2 3,$(foreach units,0 1 2 3 4 5 6 7,job$(tens)$(units).o))
parallel: $(objects)

job%.o: source.c
	$(CC) -O2 -c $< -o $@
