#pragma once

/* Bootstrap layout: bootstrap kernel in the first 2 MiB of RAM, low 1 GiB device block. */
#define BOARD_RAM_BASE 0x40000000ul
#define BOARD_DEVICE_BASE 0ul
#define BOARD_NAME "QEMU virt"
