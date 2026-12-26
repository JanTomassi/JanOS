#pragma once
#include <stdint.h>

void console_put(char c);
char console_get(void);
void interrupt_init(void);
uint32_t interrupt_ack(void);
void interrupt_finish(uint32_t token);
int is_timer_irq(uint32_t token);
