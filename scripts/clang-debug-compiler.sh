#!/bin/sh
# Clang for building the debug compiler (TINFOLD_CC). Compiles the same debug
# IR, with every Tinfold check, at -O1: that compiler runs four times faster.
# TINFOLD_BASE_CC names the C compiler to use.
for arg do
    shift
    [ "$arg" = -O0 ] && arg=-O1
    set -- "$@" "$arg"
done
exec "${TINFOLD_BASE_CC:-clang}" "$@"
