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
static enum user_fault expected_fault;
static uintptr_t probe_address;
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

struct frame *on_fault(uint64_t address, enum user_fault reason)
{
	if (expected_fault == FAULT_OTHER || reason != expected_fault || address != probe_address)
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

static void run_pair(enum user_fault fault, uintptr_t address)
{
	current = transfers = 0;
	expected_fault = fault;
	probe_address = address;
	fault_seen = false;
	bool probing = fault != FAULT_OTHER;
	for (unsigned i = 0; i < TASK_COUNT; ++i) {
		struct task *t = &tasks[i];
		t->state = probing && i ? DONE : READY;
		t->ticks = 0;
		arch_reset_stack(i);
		arch_prepare(&t->frame, probing ? probe : pingpong,
			     probing ? address : i);
	}
	arch_select(0);
	arch_timer_start();
	arch_run(&tasks[0].frame);
	arch_timer_stop();
	if (probing && !fault_seen)
		panic("missing fault");
}

void run_probes(uintptr_t guard)
{
	run_pair(FAULT_PERMISSION, (uintptr_t)tasks);
	print("PASS EL0 kernel read denied\n");
	run_pair(FAULT_TRANSLATION, guard);
	print("PASS EL0 stack guard unmapped\n");
}

void run_demo(void)
{
	run_pair(FAULT_OTHER, 0);
	if (!tasks[0].ticks || !tasks[1].ticks || transfers != 2 * ROUNDS)
		panic("incomplete pingpong");
	print("PASS timer preempted both tasks\nPASS pingpong: 128 transfers\n");
}
