#include <kernel/scheduler.h>

#include <kernel/process/process.h>
#include <kernel/process/address_space.h>
#include <kernel/process/stack.h>
#include <kernel/spinlock.h>
#include <arch/i386/context.h>
#include <arch/i386/smp.h>
#include <kernel/vir_mem.h>
#include <kernel/trace.h>
#include <kernel/crash_dump.h>
#include <kernel/display.h>
#include <kernel/timer.h>
#include <list.h>
#include <kernel/ipc.h>

#define SCHEDULER_CPU_LIMIT 16
#define SCHEDULER_QUANTUM 10

static struct list_head runqueues[SCHEDULER_CPU_LIMIT];
static spinlock_t scheduler_lock = { 0 };
static spinlock_t scheduler_stats_lock = { 0 };
static bool initialized;
static uint32_t ticks[SCHEDULER_CPU_LIMIT];
static bool reschedule_pending[SCHEDULER_CPU_LIMIT];
static struct scheduler_stats scheduler_stats;
static uint32_t scheduler_tick_markers;

static void scheduler_record_tick(void)
{
	__atomic_add_fetch(&GLOBAL_TICK, (size_t)1, __ATOMIC_RELAXED);
	uint32_t marker = __atomic_add_fetch(&scheduler_tick_markers, 1,
		__ATOMIC_RELAXED);
	if (marker <= 4)
		kprintf("[timer] scheduler tick marker=%u global=%u cpu=%u\n", marker,
			(unsigned)timer_current_tick(), (unsigned)smp_current_cpu_index());
}

static void runqueue_enqueue(struct list_head *entry, struct list_head *queue)
{
	/* list_add inserts at the front; use the previous node for FIFO order. */
	list_add(entry, queue->prev);
}

void scheduler_init(void)
{
	if (initialized)
		return;
	spin_lock_init(&scheduler_lock);
	spin_lock_init(&scheduler_stats_lock);
	scheduler_stats = (struct scheduler_stats){ 0 };
	for (size_t i = 0; i < SCHEDULER_CPU_LIMIT; ++i)
		RESET_LIST_ITEM(&runqueues[i]);
	initialized = true;
}

void scheduler_process_ready(struct process *process)
{
	if (process == nullptr || process_get_state(process) != PROCESS_READY)
		return;
	scheduler_init();
	uint8_t cpu = process_cpu_affinity(process);
	if (cpu >= SCHEDULER_CPU_LIMIT)
		cpu = smp_current_cpu_index();
	if (cpu >= SCHEDULER_CPU_LIMIT)
		cpu = 0;
	if (process_cpu_affinity(process) == PROCESS_CPU_UNASSIGNED)
		(void)process_set_affinity(process, cpu);
	uint32_t flags = spin_lock_irqsave(&scheduler_lock);
	if (!process_is_queued(process)) {
		runqueue_enqueue(process_run_link(process), &runqueues[cpu]);
		process_set_queued(process, true);
	}
	spin_unlock_irqrestore(&scheduler_lock, flags);
	trace_emit(TRACE_THREAD_RUN, TRACE_FLAG_NONE, process_trace_context(process),
		process_pid(process), cpu, 0, 0, 0, 0);
	smp_send_scheduler_ipi(cpu);
}

static struct process *dequeue(uint8_t cpu)
{
	if (cpu >= SCHEDULER_CPU_LIMIT)
		return nullptr;
	while (runqueues[cpu].next != &runqueues[cpu]) {
		struct list_head *link = runqueues[cpu].next;
		list_rm(link);
		RESET_LIST_ITEM(link);
		struct process *process = process_from_run_link(link);
		process_set_queued(process, false);
		if (process_get_state(process) == PROCESS_READY)
			return process;
	}
	return nullptr;
}

static void frame_from_context(struct i386_trap_frame *frame,
                               const struct i386_context *context)
{
	uint32_t data_selector = (context->cs & 3u) == 3u ?
		I386_USER_DATA_SELECTOR : I386_KERNEL_DATA_SELECTOR;
	frame->gs = frame->fs = frame->es = frame->ds = data_selector;
	frame->edi = context->edi; frame->esi = context->esi; frame->ebp = context->ebp;
	frame->ebx = context->ebx; frame->edx = context->edx; frame->ecx = context->ecx;
	frame->eax = context->eax;
	frame->eip = context->eip; frame->cs = context->cs; frame->eflags = context->eflags;
	frame->useresp = context->useresp; frame->ss = context->ss;
}

static bool save_user_frame(struct process *process,
                            const struct i386_trap_frame *frame,
                            bool ipc_wait)
{
	if (process == nullptr || frame == nullptr || (frame->cs & 3u) != 3u)
		return false;
	struct i386_context saved = {
		.edi = frame->edi, .esi = frame->esi, .ebp = frame->ebp,
		.ebx = frame->ebx, .edx = frame->edx, .ecx = frame->ecx, .eax = frame->eax,
		.eip = frame->eip, .cs = frame->cs, .eflags = frame->eflags,
		.useresp = frame->useresp, .ss = frame->ss,
	};
	if (ipc_wait)
		return process_ipc_wait_save_context(process, &saved);
	process_save_context(process, &saved);
	return true;
}

static void schedule(struct i386_trap_frame *frame, uint32_t reason)
{
	struct cpu_info *cpu = smp_current_cpu();
	if (cpu == nullptr)
		return;
	uint8_t index = smp_current_cpu_index();
	if (index >= SCHEDULER_CPU_LIMIT)
		index = 0;
	uint32_t flags = spin_lock_irqsave(&scheduler_lock);
	struct process *current = cpu->current_process;
	process_pid_t old_pid = process_pid(current);
	enum process_state old_state = process_get_state(current);
	if (current != nullptr && !process_stack_check(process_kernel_stack(current))) {
		trace_emit(TRACE_GUARD_FAULT, TRACE_FLAG_ERROR,
			process_trace_context(current), 1, old_pid,
			(uint32_t)(uintptr_t)process_kernel_stack(current), 0, 0, 0);
		crash_dump_stack_failure((uintptr_t)__builtin_return_address(0));
		panic("Kernel stack canary corrupted for pid=%u\n", old_pid);
	}
	if (current != nullptr && process_get_state(current) == PROCESS_RUNNING &&
		frame != nullptr && (frame->cs & 3u) == 3u) {
		save_user_frame(current, frame, false);
		if ((reason == TRACE_SCHED_SWITCH_QUANTUM ||
			reason == TRACE_SCHED_SWITCH_YIELD) &&
			process_get_state(current) == PROCESS_RUNNING) {
			process_set_state(current, PROCESS_READY);
			uint8_t target = process_cpu_affinity(current);
			if (target >= SCHEDULER_CPU_LIMIT)
				target = index;
			runqueue_enqueue(process_run_link(current), &runqueues[target]);
			process_set_queued(current, true);
		}
	}
	struct process *next = dequeue(index);
	struct i386_context next_context;
	bool enter_direct = false;
	bool enter_idle = false;
	if (next != nullptr) {
		process_set_state(next, PROCESS_RUNNING);
		cpu->current_process = next;
		(void)address_space_activate(process_address_space(next));
		(void)i386_tss_set_current_kernel_stack((uintptr_t)process_stack_top(process_kernel_stack(next)));
		if (process_load_context(next, &next_context)) {
			if (frame != nullptr && (frame->cs & 3u) == 3u)
				frame_from_context(frame, &next_context);
			else
				enter_direct = true;
		}
	} else {
		/* A blocked or exited process must never remain current while idle. */
		cpu->current_process = nullptr;
		(void)i386_tss_set_current_kernel_stack((uintptr_t)cpu->stack_top);
		enter_idle = frame != nullptr && (frame->cs & 3u) == 3u;
	}
	process_pid_t new_pid = process_pid(next);
	enum process_state new_state = process_get_state(next);
	uint32_t stats_flags = spin_lock_irqsave(&scheduler_stats_lock);
	if (current != next)
		++scheduler_stats.context_switches;
	spin_unlock_irqrestore(&scheduler_stats_lock, stats_flags);
	spin_unlock_irqrestore(&scheduler_lock, flags);
	struct trace_context switch_context = next == nullptr ?
		process_trace_context(current) : process_trace_context(next);
	if (old_pid != new_pid)
		trace_emit(TRACE_CONTEXT_SWITCH, TRACE_FLAG_NONE, switch_context,
			old_pid, new_pid, index, reason, (uint32_t)old_state,
			(uint32_t)new_state);
	if (reason == TRACE_SCHED_SWITCH_QUANTUM && current != nullptr)
		trace_emit(TRACE_THREAD_PREEMPT, TRACE_FLAG_NONE,
			process_trace_context(current), old_pid, index, SCHEDULER_QUANTUM,
			0, 0, 0);
	if (reason == TRACE_SCHED_SWITCH_YIELD && current != nullptr)
		trace_emit(TRACE_THREAD_YIELD, TRACE_FLAG_NONE,
			process_trace_context(current), old_pid, index, 0, 0, 0, 0);
	if (current == nullptr && next != nullptr)
		trace_emit(TRACE_IDLE_EXIT, TRACE_FLAG_NONE, switch_context,
			index, new_pid, 0, 0, 0, 0);
	if (enter_direct)
		i386_context_enter_user(&next_context);
	if (enter_idle)
		scheduler_idle();
}

void scheduler_tick(struct i386_trap_frame *frame)
{
	if (!initialized)
		return;
	scheduler_record_tick();
	struct cpu_info *accounting_cpu = smp_current_cpu();
	struct process *accounting_process = accounting_cpu == nullptr ? nullptr :
		accounting_cpu->current_process;
	bool accounting_busy = accounting_process != nullptr &&
		process_get_state(accounting_process) == PROCESS_RUNNING;
	uint32_t stats_flags = spin_lock_irqsave(&scheduler_stats_lock);
	++scheduler_stats.total_ticks;
	if (accounting_busy)
		++scheduler_stats.busy_ticks;
	spin_unlock_irqrestore(&scheduler_stats_lock, stats_flags);
	process_account_cpu_tick(accounting_process);
	ipc_tick();
	/* A timer interrupt is also the local wakeup path when the CPU was idle. */
	struct cpu_info *current_cpu = smp_current_cpu();
	if (current_cpu != nullptr && current_cpu->current_process == nullptr) {
		schedule(frame, TRACE_SCHED_SWITCH_IDLE);
		return;
	}
	uint8_t cpu = smp_current_cpu_index();
	if (cpu >= SCHEDULER_CPU_LIMIT)
		cpu = 0;
	trace_emit(TRACE_SCHEDULE_POINT, TRACE_FLAG_NONE,
		process_trace_context(accounting_process), cpu, ticks[cpu],
		accounting_process == nullptr ? 0 : process_pid(accounting_process),
		reschedule_pending[cpu] ? 1 : 0, timer_current_tick(), 0);
	bool user_frame = frame != nullptr && (frame->cs & 3u) == 3u;
	if (reschedule_pending[cpu] && user_frame) {
		reschedule_pending[cpu] = false;
		schedule(frame, TRACE_SCHED_SWITCH_QUANTUM);
		return;
	}
	if (++ticks[cpu] >= SCHEDULER_QUANTUM) {
		ticks[cpu] = 0;
		/* Never change address space or current_process under a kernel frame. */
		if (user_frame)
			schedule(frame, TRACE_SCHED_SWITCH_QUANTUM);
		else
			reschedule_pending[cpu] = true;
	}
}

void scheduler_lapic_timer(struct i386_trap_frame *frame)
{
	scheduler_tick(frame);
}

void scheduler_ipi(struct i386_trap_frame *frame)
{
	if (!initialized)
		return;
	uint8_t cpu = smp_current_cpu_index();
	if (cpu >= SCHEDULER_CPU_LIMIT)
		cpu = 0;
	struct cpu_info *current_cpu = smp_current_cpu();
	if (current_cpu == nullptr)
		return;
	trace_emit(TRACE_IPI_RECEIVE, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		cpu, cpu, 49, TRACE_SCHED_SWITCH_IPI,
		current_cpu->current_process == nullptr ? 0 :
			process_pid(current_cpu->current_process), 0);
	if (current_cpu->current_process == nullptr) {
		reschedule_pending[cpu] = false;
		schedule(frame, TRACE_SCHED_SWITCH_IPI);
		return;
	}
	reschedule_pending[cpu] = true;
}

void scheduler_yield(struct i386_trap_frame *frame)
{
	schedule(frame, TRACE_SCHED_SWITCH_YIELD);
}

bool scheduler_block_current(struct wait_queue *queue, struct i386_trap_frame *frame)
{
	struct process *current = process_current();
	if (current == nullptr)
		return false;
	if (process_get_state(current) != PROCESS_BLOCKED) {
		if (process_get_state(current) == PROCESS_READY) {
			uint32_t flags = spin_lock_irqsave(&scheduler_lock);
			for (size_t i = 0; i < SCHEDULER_CPU_LIMIT; ++i) {
				list_for_each(&runqueues[i]) {
					if (it != process_run_link(current))
						continue;
					list_rm(it);
					RESET_LIST_ITEM(it);
					process_set_queued(current, false);
					break;
				}
			}
			process_set_state(current, PROCESS_RUNNING);
			spin_unlock_irqrestore(&scheduler_lock, flags);
			return false;
		}
		if (!process_block(current, queue))
			return false;
	} else if (process_waiting_queue(current) != queue) {
		return false;
	}
	/* Save before the wakeup path can publish a completed IPC result. */
	bool saved = save_user_frame(current, frame, true);
	if (!saved && !process_ipc_wait_active(current) &&
		process_get_state(current) == PROCESS_READY) {
		uint32_t flags = spin_lock_irqsave(&scheduler_lock);
		for (size_t i = 0; i < SCHEDULER_CPU_LIMIT; ++i) {
			list_for_each(&runqueues[i]) {
				if (it != process_run_link(current))
					continue;
				list_rm(it);
				RESET_LIST_ITEM(it);
				process_set_queued(current, false);
				break;
			}
		}
		(void)process_set_state(current, PROCESS_RUNNING);
		spin_unlock_irqrestore(&scheduler_lock, flags);
		return false;
	}
	schedule(frame, TRACE_SCHED_SWITCH_BLOCK);
	return true;
}

bool scheduler_wake(struct process *process)
{
	struct wait_queue *queue = process_waiting_queue(process);
	return queue != nullptr && process_wake(process, queue);
}

bool scheduler_set_affinity(struct process *process, uint8_t cpu)
{
	size_t count = 0;
	smp_get_cpus(&count);
	if (cpu >= count || cpu >= SCHEDULER_CPU_LIMIT || process == nullptr)
		return false;
	uint32_t flags = spin_lock_irqsave(&scheduler_lock);
	uint8_t old_cpu = process_cpu_affinity(process);
	if (old_cpu == cpu) {
		spin_unlock_irqrestore(&scheduler_lock, flags);
		return true;
	}
	if (process_is_queued(process)) {
		if (old_cpu < SCHEDULER_CPU_LIMIT) {
			list_rm(process_run_link(process));
		} else {
			for (size_t i = 0; i < SCHEDULER_CPU_LIMIT; ++i) {
				list_for_each(&runqueues[i]) {
					if (it != process_run_link(process))
						continue;
					list_rm(it);
					break;
				}
			}
		}
		RESET_LIST_ITEM(process_run_link(process));
		process_set_queued(process, false);
	}
	bool result = process_set_affinity(process, cpu);
	if (result && process_get_state(process) == PROCESS_READY)
		runqueue_enqueue(process_run_link(process), &runqueues[cpu]),
		process_set_queued(process, true);
	spin_unlock_irqrestore(&scheduler_lock, flags);
	if (result && cpu != smp_current_cpu_index())
		smp_send_scheduler_ipi(cpu);
	return result;
}

void scheduler_get_stats(struct scheduler_stats *stats)
{
	if (stats == nullptr)
		return;
	uint32_t flags = spin_lock_irqsave(&scheduler_stats_lock);
	*stats = scheduler_stats;
	spin_unlock_irqrestore(&scheduler_stats_lock, flags);
}

[[noreturn]] void scheduler_idle(void)
{
	trace_emit(TRACE_IDLE_ENTER, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		smp_current_cpu_index(), 0, 0, 0, 0, 0);
	for (;;)
		__asm__ volatile("sti; hlt" ::: "memory", "cc");
}
