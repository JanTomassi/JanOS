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

struct scheduler_runqueue {
	struct list_head head;
	size_t count;
};

static struct scheduler_runqueue runqueues[SCHEDULER_CPU_LIMIT];
static spinlock_t scheduler_lock = { 0 };
static spinlock_t scheduler_stats_lock = { 0 };
static bool initialized;
static uint32_t ticks[SCHEDULER_CPU_LIMIT];
static bool reschedule_pending[SCHEDULER_CPU_LIMIT];
static struct scheduler_stats scheduler_stats;
static uint8_t placement_cursor;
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

static bool scheduler_cpu_online(uint8_t cpu)
{
	size_t count = 0;
	struct cpu_info *cpus = smp_get_cpus(&count);
	return cpus != nullptr && cpu < SCHEDULER_CPU_LIMIT && cpu < count &&
		__atomic_load_n(&cpus[cpu].online, __ATOMIC_ACQUIRE);
}

static struct cpu_info *scheduler_cpu_table(size_t *count)
{
	return smp_get_cpus(count);
}

static bool process_is_current_locked(const struct process *process)
{
	if (process == nullptr)
		return false;
	size_t count = 0;
	struct cpu_info *cpus = scheduler_cpu_table(&count);
	if (cpus == nullptr)
		return false;
	for (size_t cpu = 0; cpu < count && cpu < SCHEDULER_CPU_LIMIT; ++cpu)
		if (cpus[cpu].current_process == process)
			return true;
	return false;
}

static uint8_t runqueue_find_cpu_locked(const struct process *process)
{
	if (process == nullptr)
		return PROCESS_CPU_UNASSIGNED;
	struct list_head *link = process_run_link((struct process *)process);
	uint8_t recorded = process_queued_cpu(process);
	if (recorded < SCHEDULER_CPU_LIMIT) {
		struct scheduler_runqueue *queue = &runqueues[recorded];
		for (struct list_head *it = queue->head.next; it != &queue->head;
		     it = it->next) {
			if (it == link)
				return recorded;
		}
	}
	for (size_t cpu = 0; cpu < SCHEDULER_CPU_LIMIT; ++cpu) {
		struct scheduler_runqueue *queue = &runqueues[cpu];
		for (struct list_head *it = queue->head.next; it != &queue->head;
		     it = it->next) {
			if (it == link)
				return (uint8_t)cpu;
		}
	}
	return PROCESS_CPU_UNASSIGNED;
}

static bool runqueue_remove_locked(struct process *process)
{
	if (process == nullptr || !process_is_queued(process))
		return false;
	uint8_t cpu = runqueue_find_cpu_locked(process);
	if (cpu >= SCHEDULER_CPU_LIMIT)
		return false;
	struct scheduler_runqueue *queue = &runqueues[cpu];
	list_rm(process_run_link(process));
	RESET_LIST_ITEM(process_run_link(process));
	if (queue->count != 0)
		--queue->count;
	process_set_queued(process, false);
	process_set_queued_cpu(process, PROCESS_CPU_UNASSIGNED);
	return true;
}

static void runqueue_enqueue_locked(struct process *process, uint8_t cpu)
{
	if (process == nullptr || cpu >= SCHEDULER_CPU_LIMIT ||
		process_is_queued(process))
		return;
	struct scheduler_runqueue *queue = &runqueues[cpu];
	runqueue_enqueue(process_run_link(process), &queue->head);
	++queue->count;
	process_set_queued(process, true);
	process_set_queued_cpu(process, cpu);
}

static size_t runqueue_load_locked(uint8_t cpu, const struct cpu_info *cpus)
{
	return runqueues[cpu].count + (cpus[cpu].current_process != nullptr ? 1u : 0u);
}

static bool process_can_run_on_cpu_locked(const struct process *process,
	                                          uint8_t cpu)
{
	if (process == nullptr || !scheduler_cpu_online(cpu))
		return false;
	uint8_t affinity = process_cpu_affinity(process);
	return affinity == PROCESS_CPU_UNASSIGNED || affinity == cpu;
}

static uint8_t choose_cpu_locked(const struct process *process)
{
	if (process == nullptr)
		return PROCESS_CPU_UNASSIGNED;
	uint8_t affinity = process_cpu_affinity(process);
	if (affinity != PROCESS_CPU_UNASSIGNED)
		return scheduler_cpu_online(affinity) ? affinity : PROCESS_CPU_UNASSIGNED;

	size_t count = 0;
	struct cpu_info *cpus = scheduler_cpu_table(&count);
	if (cpus == nullptr || count == 0)
		return PROCESS_CPU_UNASSIGNED;

	uint8_t selected = PROCESS_CPU_UNASSIGNED;
	size_t selected_load = (size_t)-1;
	for (size_t offset = 0; offset < SCHEDULER_CPU_LIMIT; ++offset) {
		uint8_t cpu = (uint8_t)((placement_cursor + offset) % SCHEDULER_CPU_LIMIT);
		if (cpu >= count || !process_can_run_on_cpu_locked(process, cpu))
			continue;
		size_t load = runqueue_load_locked(cpu, cpus);
		if (selected == PROCESS_CPU_UNASSIGNED || load < selected_load) {
			selected = cpu;
			selected_load = load;
		}
	}
	if (selected != PROCESS_CPU_UNASSIGNED)
		placement_cursor = (uint8_t)((selected + 1u) % SCHEDULER_CPU_LIMIT);
	return selected;
}

static bool runqueue_has_stealable_locked(uint8_t cpu,
	                                         const struct process *exclude)
{
	struct scheduler_runqueue *queue = &runqueues[cpu];
	for (struct list_head *it = queue->head.next; it != &queue->head;
	     it = it->next) {
		struct process *process = process_from_run_link(it);
		if (process != exclude && process_get_state(process) == PROCESS_READY &&
			process_cpu_affinity(process) == PROCESS_CPU_UNASSIGNED)
			return true;
	}
	return false;
}

static struct process *runqueue_steal_locked(uint8_t target,
	                                             const struct process *exclude)
{
	if (!scheduler_cpu_online(target))
		return nullptr;
	size_t count = 0;
	struct cpu_info *cpus = scheduler_cpu_table(&count);
	if (cpus == nullptr)
		return nullptr;

	uint8_t donor = PROCESS_CPU_UNASSIGNED;
	size_t donor_load = 0;
	for (size_t offset = 0; offset < SCHEDULER_CPU_LIMIT; ++offset) {
		uint8_t cpu = (uint8_t)((placement_cursor + offset) % SCHEDULER_CPU_LIMIT);
		if (cpu >= count || cpu == target || !scheduler_cpu_online(cpu) ||
			runqueues[cpu].count <= donor_load ||
			!runqueue_has_stealable_locked(cpu, exclude))
			continue;
		donor = cpu;
		donor_load = runqueues[cpu].count;
	}
	if (donor == PROCESS_CPU_UNASSIGNED)
		return nullptr;

	struct scheduler_runqueue *queue = &runqueues[donor];
	for (struct list_head *it = queue->head.next; it != &queue->head;) {
		struct list_head *next = it->next;
		struct process *process = process_from_run_link(it);
		if (process_get_state(process) != PROCESS_READY) {
			runqueue_remove_locked(process);
		} else if (process != exclude &&
		           process_cpu_affinity(process) == PROCESS_CPU_UNASSIGNED) {
			runqueue_remove_locked(process);
			process_set_owner_cpu(process, target);
			return process;
		}
		it = next;
	}
	return nullptr;
}

void scheduler_init(void)
{
	if (initialized)
		return;
	spin_lock_init(&scheduler_lock);
	spin_lock_init(&scheduler_stats_lock);
	scheduler_stats = (struct scheduler_stats){ 0 };
	for (size_t i = 0; i < SCHEDULER_CPU_LIMIT; ++i) {
		runqueues[i] = (struct scheduler_runqueue){ 0 };
		RESET_LIST_ITEM(&runqueues[i].head);
	}
	placement_cursor = 0;
	initialized = true;
}

void scheduler_process_ready(struct process *process)
{
	if (process == nullptr)
		return;
	scheduler_init();
	uint8_t cpu = PROCESS_CPU_UNASSIGNED;
	uint32_t flags = spin_lock_irqsave(&scheduler_lock);
	if (process_get_state(process) == PROCESS_READY && !process_is_queued(process) &&
		!process_is_current_locked(process)) {
		cpu = choose_cpu_locked(process);
		if (cpu < SCHEDULER_CPU_LIMIT)
			runqueue_enqueue_locked(process, cpu);
	}
	spin_unlock_irqrestore(&scheduler_lock, flags);
	if (cpu < SCHEDULER_CPU_LIMIT) {
		trace_emit(TRACE_THREAD_RUN, TRACE_FLAG_NONE, process_trace_context(process),
			process_pid(process), cpu, 0, 0, 0, 0);
		smp_send_scheduler_ipi(cpu);
	}
}

static struct process *runqueue_dequeue_locked(uint8_t cpu)
{
	if (cpu >= SCHEDULER_CPU_LIMIT)
		return nullptr;
	struct scheduler_runqueue *queue = &runqueues[cpu];
	while (queue->head.next != &queue->head) {
		struct list_head *link = queue->head.next;
		struct process *process = process_from_run_link(link);
		list_rm(link);
		RESET_LIST_ITEM(link);
		if (queue->count != 0)
			--queue->count;
		process_set_queued(process, false);
		process_set_queued_cpu(process, PROCESS_CPU_UNASSIGNED);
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
	const fatptr_t *page_directory = process_page_directory(process);
	if (page_directory != nullptr)
		saved.cr3 = (uint32_t)(uintptr_t)page_directory->ptr;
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
	uint8_t wake_cpu = PROCESS_CPU_UNASSIGNED;
	if (current != nullptr && process_get_state(current) == PROCESS_RUNNING &&
		frame != nullptr && (frame->cs & 3u) == 3u) {
		save_user_frame(current, frame, false);
		if ((reason == TRACE_SCHED_SWITCH_QUANTUM ||
			reason == TRACE_SCHED_SWITCH_YIELD) &&
			process_get_state(current) == PROCESS_RUNNING) {
			if (process_set_state(current, PROCESS_READY)) {
				uint8_t affinity = process_cpu_affinity(current);
				wake_cpu = affinity == PROCESS_CPU_UNASSIGNED ? index : affinity;
				if (!process_can_run_on_cpu_locked(current, wake_cpu))
					wake_cpu = PROCESS_CPU_UNASSIGNED;
				if (wake_cpu < SCHEDULER_CPU_LIMIT)
					runqueue_enqueue_locked(current, wake_cpu);
			}
		}
	}
	/* A wakeup may race with the final blocking handoff. Requeue the process
	 * before releasing the scheduler lock instead of leaving it READY and lost. */
	if (current != nullptr && process_get_state(current) == PROCESS_READY &&
		!process_is_queued(current)) {
		wake_cpu = choose_cpu_locked(current);
		if (wake_cpu < SCHEDULER_CPU_LIMIT)
			runqueue_enqueue_locked(current, wake_cpu);
	}
	struct process *next = nullptr;
	if (index < SCHEDULER_CPU_LIMIT)
		next = runqueue_dequeue_locked(index);
	if (next == nullptr)
		next = runqueue_steal_locked(index, current);
	struct i386_context next_context;
	bool enter_direct = false;
	bool enter_idle = false;
	uintptr_t enter_stack_top = 0;
	if (next != nullptr) {
		bool user_frame = frame != nullptr && (frame->cs & 3u) == 3u;
		process_set_state(next, PROCESS_RUNNING);
		process_set_owner_cpu(next, index);
		cpu->current_process = next;
		(void)i386_tss_set_current_kernel_stack((uintptr_t)process_stack_top(process_kernel_stack(next)));
		if (process_load_context(next, &next_context)) {
			if (user_frame) {
				(void)address_space_activate(process_address_space(next));
				frame_from_context(frame, &next_context);
			}
			else {
				enter_direct = true;
				enter_stack_top = (uintptr_t)process_stack_top(process_kernel_stack(next));
			}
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
	if (wake_cpu < SCHEDULER_CPU_LIMIT && wake_cpu != index)
		smp_send_scheduler_ipi(wake_cpu);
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
		i386_context_enter_user_on_stack(&next_context, enter_stack_top);
	if (enter_idle)
		i386_enter_idle_on_stack((uintptr_t)cpu->stack_top);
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

uint32_t scheduler_tick_count(void)
{
	uint32_t flags = spin_lock_irqsave(&scheduler_stats_lock);
	uint32_t count = (uint32_t)scheduler_stats.total_ticks;
	spin_unlock_irqrestore(&scheduler_stats_lock, flags);
	return count;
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
			runqueue_remove_locked(current);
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
		runqueue_remove_locked(current);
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

static uint8_t process_running_cpu_locked(const struct process *process)
{
	if (process == nullptr)
		return PROCESS_CPU_UNASSIGNED;
	size_t count = 0;
	struct cpu_info *cpus = scheduler_cpu_table(&count);
	if (cpus == nullptr)
		return PROCESS_CPU_UNASSIGNED;
	uint8_t owner = process_owner_cpu(process);
	if (owner < count && owner < SCHEDULER_CPU_LIMIT &&
		cpus[owner].current_process == process)
		return owner;
	for (size_t cpu = 0; cpu < count && cpu < SCHEDULER_CPU_LIMIT; ++cpu)
		if (cpus[cpu].current_process == process)
			return (uint8_t)cpu;
	return PROCESS_CPU_UNASSIGNED;
}

bool scheduler_set_affinity(struct process *process, uint8_t cpu)
{
	if (process == nullptr || !scheduler_cpu_online(cpu))
		return false;
	scheduler_init();
	uint8_t local_cpu = smp_current_cpu_index();
	uint8_t queued_notify = PROCESS_CPU_UNASSIGNED;
	uint8_t running_notify = PROCESS_CPU_UNASSIGNED;
	uint32_t flags = spin_lock_irqsave(&scheduler_lock);
	enum process_state state = process_get_state(process);
	if (state == PROCESS_ZOMBIE || state == PROCESS_DEAD) {
		spin_unlock_irqrestore(&scheduler_lock, flags);
		return false;
	}
	uint8_t old_cpu = process_cpu_affinity(process);
	if (old_cpu == cpu) {
		if (state == PROCESS_READY && !process_is_queued(process)) {
			runqueue_enqueue_locked(process, cpu);
			queued_notify = cpu;
		}
		spin_unlock_irqrestore(&scheduler_lock, flags);
		if (queued_notify < SCHEDULER_CPU_LIMIT)
			smp_send_scheduler_ipi(queued_notify);
		return true;
	}
	if (process_is_queued(process) && !runqueue_remove_locked(process)) {
		spin_unlock_irqrestore(&scheduler_lock, flags);
		return false;
	}
	bool result = process_set_affinity(process, cpu);
	if (result && state == PROCESS_READY) {
		runqueue_enqueue_locked(process, cpu);
		queued_notify = cpu;
	}
	if (result && state == PROCESS_RUNNING) {
		uint8_t running_cpu = process_running_cpu_locked(process);
		if (running_cpu < SCHEDULER_CPU_LIMIT && running_cpu != cpu) {
			if (running_cpu == local_cpu)
				reschedule_pending[running_cpu] = true;
			else
				running_notify = running_cpu;
		}
	}
	spin_unlock_irqrestore(&scheduler_lock, flags);
	if (queued_notify < SCHEDULER_CPU_LIMIT)
		smp_send_scheduler_ipi(queued_notify);
	if (running_notify < SCHEDULER_CPU_LIMIT)
		smp_send_scheduler_ipi(running_notify);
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
