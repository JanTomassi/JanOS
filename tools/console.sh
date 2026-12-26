#!/bin/sh
set -eu

# Some Meson versions close stdin before invoking Ninja. Reattach the
# controlling terminal for interactive serial input and QEMU's Ctrl-a keys.
if [ -t 1 ] && ! [ -t 0 ]; then
    exec "$@" </dev/tty
fi
exec "$@"
