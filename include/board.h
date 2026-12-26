#pragma once
#include <stdbool.h>
#include <stdint.h>

extern uint64_t board_ram_base, board_ram_end;
bool board_memory_init(uintptr_t dtb);

void console_put(char c);
char console_get(void);
void interrupt_init(void);
uint32_t interrupt_ack(void);
void interrupt_finish(uint32_t token);
int is_timer_irq(uint32_t token);
