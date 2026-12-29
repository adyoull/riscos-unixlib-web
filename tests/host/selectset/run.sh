#!/bin/sh -e
# Copyright (c) 2026 Andrew Youll.
# Host test for P192: select's two conversions of fd_sets (__convert_fd_set
# and __return_fd_set, taken out of ul_select.c), every number of fds to 256,
# against the plain way of doing it.  run.sh old: as they were (must fail).
cd "$(dirname "$0")"
R=../../..; mkdir -p out
if [ "$1" = old ]; then git -C $R --no-optional-locks show v5.0.3.21-rc1-web89:libunixlib/unix/ul_select.c > out/s.c
else cp $R/libunixlib/unix/ul_select.c out/s.c; fi
sed -n '/^\/\* Convert a bit pattern/,/^\/\* Check the first NFDS/p' out/s.c | sed '$d' > out/part.c
${CC:-gcc} -O1 -g -Wall -D__ARM_EABI__ -fsanitize=address,undefined -Iout test_selectset.c -o out/t
out/t
