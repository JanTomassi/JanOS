#!/bin/sh
set -eu

output=$1
calc=$2
pingpong=$3
server=$4
procserv=$5
input=$6
shell=$7
resmon=$8
font=$9

rm -f "$output"
mkfs.fat -C -F 16 -S 512 -s 4 -R 4 -n JANOS -i 4A4E4F53 "$output" 16384 >/dev/null
MTOOLS_SKIP_CHECK=1 mcopy -i "$output" "$calc" ::CALC
MTOOLS_SKIP_CHECK=1 mcopy -i "$output" "$pingpong" ::PINGPONG
MTOOLS_SKIP_CHECK=1 mcopy -i "$output" "$server" ::FBSERVER
MTOOLS_SKIP_CHECK=1 mcopy -i "$output" "$procserv" ::PROCSERV
MTOOLS_SKIP_CHECK=1 mcopy -i "$output" "$input" ::INPUT
MTOOLS_SKIP_CHECK=1 mcopy -i "$output" "$shell" ::SHELL
MTOOLS_SKIP_CHECK=1 mcopy -i "$output" "$resmon" ::RESMON
MTOOLS_SKIP_CHECK=1 mcopy -i "$output" "$font" ::JANOS.PSF
fsck.fat -n "$output" >/dev/null
