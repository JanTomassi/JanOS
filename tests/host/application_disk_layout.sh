#!/bin/sh
set -eu

normal_disk=$1
framebuffer_disk=$2
normal_listing=$(MTOOLS_SKIP_CHECK=1 mdir -i "$normal_disk" ::)
framebuffer_listing=$(MTOOLS_SKIP_CHECK=1 mdir -i "$framebuffer_disk" ::)

if printf '%s\n' "$normal_listing" | grep -q 'FBCLIENT'; then
  printf 'normal application disk unexpectedly contains FBCLIENT\n' >&2
  exit 1
fi
if ! printf '%s\n' "$normal_listing" | grep -q 'FBSERVER'; then
  printf 'normal application disk is missing FBSERVER\n' >&2
  exit 1
fi
if ! printf '%s\n' "$normal_listing" | grep -q 'RESMON'; then
  printf 'normal application disk is missing RESMON\n' >&2
  exit 1
fi
if ! printf '%s\n' "$framebuffer_listing" | grep -q 'FBCLIENT'; then
  printf 'framebuffer test disk is missing FBCLIENT\n' >&2
  exit 1
fi
if ! printf '%s\n' "$framebuffer_listing" | grep -q 'FBSERVER'; then
  printf 'framebuffer test disk is missing FBSERVER\n' >&2
  exit 1
fi
