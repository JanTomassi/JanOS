#include "abi.h"
#include "arch.h"
#include "kernel.h"

extern void pingpong(uint64_t), probe(uint64_t);
enum state { READY, SENDING, RECEIVING, DONE };
struct task {
	struct frame frame;
	enum state state;
	unsigned ticks;
	uint64_t message;
};
_Static_assert(TASK_COUNT == 2, "demo has one fixed pair of peers");
static struct task tasks[TASK_COUNT];
static unsigned current, transfers;
static bool probing;
static bool fault_seen;

static struct frame *schedule(void)
{
	if (tasks[current ^ 1].state == READY)
		current ^= 1;
	else if (tasks[current].state != READY) {
		if (tasks[0].state != DONE || tasks[1].state != DONE)
			panic("IPC deadlock");
		return 0;
	}
	arch_select(current);
	return &tasks[current].frame;
}

struct frame *on_tick(struct frame *frame)
{
	struct task *self = &tasks[current];
	self->frame = *frame;
	++self->ticks;
	return schedule();
}

struct frame *on_fault(uint64_t address, bool permission)
{
	if (!probing || !permission || address != (uintptr_t)tasks)
		panic("unexpected EL0 data abort");
	fault_seen = true;
	tasks[current].state = DONE;
	return schedule();
}

struct frame *on_syscall(struct frame *frame, uint64_t number, uint64_t arg)
{
	struct task *self = &tasks[current], *peer = &tasks[current ^ 1];
	if (number == SYS_TICKS) {
		arch_result(frame, self->ticks);
		return frame;
	}
	self->frame = *frame;
	arch_result(&self->frame, 0);
	switch (number) {
	case SYS_SEND:
		if (peer->state == RECEIVING) {
			arch_result(&peer->frame, arg);
			peer->state = READY;
			++transfers;
		} else {
			self->message = arg;
			self->state = SENDING;
		}
		break;
	case SYS_RECEIVE:
		if (peer->state == SENDING) {
			arch_result(&self->frame, peer->message);
			peer->state = READY;
			++transfers;
		} else {
			self->state = RECEIVING;
		}
		break;
	case SYS_EXIT:
		if (arg)
			panic("user self-test failed");
		self->state = DONE;
		break;
	default:
		panic("unexpected syscall in demo");
	}
	return schedule();
}

void run_demo(bool check_fault)
{
	current = transfers = 0;
	probing = check_fault;
	fault_seen = false;
	for (unsigned i = 0; i < TASK_COUNT; ++i) {
		struct task *t = &tasks[i];
		t->state = probing && i ? DONE : READY;
		t->ticks = 0;
		arch_reset_stack(i);
		arch_prepare(&t->frame, probing ? probe : pingpong,
			     probing ? (uintptr_t)tasks : i);
	}
	arch_select(0);
	arch_timer_start();
	arch_run(&tasks[0].frame);
	arch_timer_stop();
	if (probing) {
		if (!fault_seen)
			panic("missing fault");
		print("PASS EL0 kernel read denied\n");
	} else {
		if (!tasks[0].ticks || !tasks[1].ticks || transfers != 2 * ROUNDS)
			panic("incomplete pingpong");
		print("PASS timer preempted both tasks\nPASS pingpong: 128 transfers\n");
	}
}
