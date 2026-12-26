#pragma once
#include <stdint.h>

#define TASK_COUNT 2

struct frame {
	uint64_t x[31], sp, pc, status;
};
_Static_assert(sizeof(struct frame) == 272, "vectors.S layout");

void arch_init(void);
void arch_select(unsigned task);
void arch_run(struct frame *initial);
void arch_timer_start(void);
void arch_timer_stop(void);
void arch_prepare(struct frame *frame, void (*entry)(uint64_t), uint64_t arg);
static inline void arch_result(struct frame *frame, uint64_t value)
{
	frame->x[0] = value;
}
void arch_reset_stack(unsigned task);
void arch_halt(void) __attribute__((noreturn));
