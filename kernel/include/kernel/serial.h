#pragma once

#include <kernel/display.h>
#include <stddef.h>
#include <stdint.h>

display_t init_serial();
/* Write diagnostic frames to the configured raw trace channel. */
void serial_write_raw(const uint8_t *buffer, size_t length);
