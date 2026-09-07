#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <kernel/interrupt.h>

struct process;
struct wait_queue;

struct scheduler_stats {
	uint64_t total_ticks;
	uint64_t busy_ticks;
	uint64_t context_switches;
};

void scheduler_init(void);
void scheduler_process_ready(struct process *process);
void scheduler_tick(struct i386_trap_frame *frame);
void scheduler_lapic_timer(struct i386_trap_frame *frame);
void scheduler_ipi(struct i386_trap_frame *frame);
void scheduler_yield(struct i386_trap_frame *frame);
bool scheduler_block_current(struct wait_queue *queue, struct i386_trap_frame *frame);
bool scheduler_wake(struct process *process);
bool scheduler_set_affinity(struct process *process, uint8_t cpu);
uint32_t scheduler_tick_count(void);
void scheduler_get_stats(struct scheduler_stats *stats);
[[noreturn]] void scheduler_idle(void);
