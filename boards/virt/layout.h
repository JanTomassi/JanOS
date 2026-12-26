#pragma once

/* Bootstrap layout: DTB-sized RAM at 1 GiB, device block below it. */
#define BOARD_RAM_BASE 0x40000000ul
#define BOARD_DEVICE_BASE 0ul
#define BOARD_NAME "QEMU virt"
