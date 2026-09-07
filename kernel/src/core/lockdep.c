#include <kernel/lockdep.h>

#include <kernel/trace.h>
#include <kernel/waitdep.h>
#include <kernel/process/process.h>
#include <arch/i386/smp.h>

#include <stdbool.h>
#include <stddef.h>

#ifdef JANOS_DEBUG_STACK
#define LOCKDEP_MAX_CLASSES 64u
#define LOCKDEP_MAX_HELD 16u

struct lock_class {
	bool used;
	const void *address;
	uint64_t acquisitions;
	uint64_t contentions;
	uint64_t total_wait;
	uint64_t max_wait;
	uint64_t total_hold;
	uint64_t max_hold;
	uint32_t owner_pid;
	uint8_t owner_cpu;
	uint64_t acquired_at;
};

struct held_lock {
	uint16_t class_id;
	uint16_t depth;
	uint64_t acquired_at;
};

struct lockdep_cpu_state {
	struct held_lock held[LOCKDEP_MAX_HELD];
	uint16_t count;
	uint16_t waiting_class;
	uint64_t wait_started;
	uint8_t contended;
};

static struct lock_class classes[LOCKDEP_MAX_CLASSES];
static uint64_t dependencies[LOCKDEP_MAX_CLASSES];
static struct lockdep_cpu_state cpu_state[TRACE_CPU_LIMIT];
static volatile bool graph_guard;
static uint32_t cycle_id;
static bool smp_ready;

static uint32_t irq_save(void)
{
	uint32_t flags;
	__asm__ volatile("pushfl; popl %0; cli" : "=r"(flags) : : "memory", "cc");
	return flags;
}

static void irq_restore(uint32_t flags)
{
	__asm__ volatile("pushl %0; popfl" : : "r"(flags) : "memory", "cc");
}

static uint32_t graph_lock(void)
{
	uint32_t flags = irq_save();
	while (__atomic_test_and_set(&graph_guard, __ATOMIC_ACQUIRE))
		__asm__ volatile("pause" ::: "memory");
	return flags;
}

static void graph_unlock(uint32_t flags)
{
	__atomic_clear(&graph_guard, __ATOMIC_RELEASE);
	irq_restore(flags);
}

static uint64_t clock_now(void)
{
	uint32_t low;
	uint32_t high;
	__asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
	return ((uint64_t)high << 32) | low;
}

static uint8_t cpu_index(void)
{
	if (!smp_ready)
		return 0;
	uint8_t cpu = smp_current_cpu_index();
	return cpu < TRACE_CPU_LIMIT ? cpu : 0;
}

static uint32_t current_pid(void)
{
	if (!smp_ready)
		return 0;
	struct cpu_info *cpu = smp_current_cpu();
	return cpu == nullptr ? 0 : process_pid(cpu->current_process);
}

static uint16_t class_find(const void *lock)
{
	for (uint16_t i = 0; i < LOCKDEP_MAX_CLASSES; ++i)
		if (classes[i].used && classes[i].address == lock)
			return i;
	return UINT16_MAX;
}

static uint16_t class_get(const void *lock)
{
	uint16_t existing = class_find(lock);
	if (existing != UINT16_MAX)
		return existing;
	for (uint16_t i = 0; i < LOCKDEP_MAX_CLASSES; ++i) {
		if (classes[i].used)
			continue;
		classes[i] = (struct lock_class){
			.used = true, .address = lock, .owner_cpu = TRACE_CPU_UNKNOWN,
		};
		return i;
	}
	return UINT16_MAX;
}

static bool has_path(uint16_t from, uint16_t to, bool *visited)
{
	if (from == to)
		return true;
	if (from == UINT16_MAX || visited[from])
		return false;
	visited[from] = true;
	for (uint16_t next = 0; next < LOCKDEP_MAX_CLASSES; ++next)
		if ((dependencies[from] & (1ull << next)) != 0 &&
			has_path(next, to, visited))
			return true;
	return false;
}
#endif

static bool initialized;

void lockdep_init(void)
{
#ifdef JANOS_DEBUG_STACK
	uint32_t flags = graph_lock();
	for (size_t i = 0; i < LOCKDEP_MAX_CLASSES; ++i) {
		classes[i] = (struct lock_class){ 0 };
		dependencies[i] = 0;
	}
	for (size_t i = 0; i < TRACE_CPU_LIMIT; ++i)
		cpu_state[i] = (struct lockdep_cpu_state){
			.waiting_class = UINT16_MAX,
		};
	cycle_id = 0;
	initialized = true;
	smp_ready = false;
	graph_unlock(flags);
#else
	initialized = false;
#endif
}

void lockdep_mark_smp_ready(void)
{
#ifdef JANOS_DEBUG_STACK
	smp_ready = true;
#endif
}

void lockdep_lock_attempt(const void *lock, uintptr_t call_site)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized || lock == nullptr)
		return;
	uint32_t owner;
	uint16_t class_id;
	uint32_t flags = graph_lock();
	class_id = class_get(lock);
	owner = class_id == UINT16_MAX ? 0 : classes[class_id].owner_pid;
	graph_unlock(flags);
	trace_emit(TRACE_LOCK_ATTEMPT, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		(uint32_t)(uintptr_t)lock, owner, (uint32_t)call_site,
		0, class_id, current_pid());
#else
	(void)lock;
	(void)call_site;
#endif
}

void lockdep_lock_contended(const void *lock, uintptr_t call_site)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized || lock == nullptr)
		return;
	uint8_t cpu = cpu_index();
	uint16_t class_id;
	uint32_t owner;
	uint32_t flags = graph_lock();
	class_id = class_get(lock);
	owner = class_id == UINT16_MAX ? 0 : classes[class_id].owner_pid;
	if (class_id != UINT16_MAX) {
		++classes[class_id].contentions;
		cpu_state[cpu].waiting_class = class_id;
		cpu_state[cpu].wait_started = clock_now();
		cpu_state[cpu].contended = 1;
	}
	graph_unlock(flags);
	waitdep_wait(current_pid(), WAITDEP_LOCK, (uintptr_t)lock, owner);
	trace_emit(TRACE_LOCK_CONTENDED, TRACE_FLAG_CONTENDED,
		(struct trace_context){ 0 }, (uint32_t)(uintptr_t)lock,
		owner, (uint32_t)call_site, 0, class_id, cpu);
#else
	(void)lock;
	(void)call_site;
#endif
}

void lockdep_lock_acquired(const void *lock, uintptr_t call_site)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized || lock == nullptr)
		return;
	uint8_t cpu = cpu_index();
	uint32_t pid = current_pid();
	uint64_t now = clock_now();
	uint64_t wait = 0;
	uint16_t class_id;
	uint32_t cycle = 0;
	uint32_t flags = graph_lock();
	class_id = class_get(lock);
	if (class_id != UINT16_MAX) {
		struct lock_class *class = &classes[class_id];
		if (cpu_state[cpu].contended && cpu_state[cpu].waiting_class == class_id) {
			wait = now - cpu_state[cpu].wait_started;
			class->total_wait += wait;
			if (wait > class->max_wait)
				class->max_wait = wait;
		}
		++class->acquisitions;
		struct lockdep_cpu_state *state = &cpu_state[cpu];
		bool recursive = false;
		for (uint16_t i = 0; i < state->count; ++i) {
			if (state->held[i].class_id != class_id)
				continue;
			++state->held[i].depth;
			recursive = true;
			break;
		}
		if (!recursive) {
			class->owner_pid = pid;
			class->owner_cpu = cpu;
			class->acquired_at = now;
		}
		if (!recursive && state->count < LOCKDEP_MAX_HELD) {
			for (uint16_t i = 0; i < state->count; ++i) {
				uint16_t held = state->held[i].class_id;
				if (held == class_id)
					continue;
				if ((dependencies[held] & (1ull << class_id)) != 0)
					continue;
				dependencies[held] |= 1ull << class_id;
				bool visited[LOCKDEP_MAX_CLASSES] = { 0 };
				if (has_path(class_id, held, visited))
					cycle = ++cycle_id;
				trace_emit(TRACE_LOCK_ORDER, cycle != 0 ? TRACE_FLAG_ERROR : TRACE_FLAG_NONE,
					(struct trace_context){ 0 }, (uint32_t)(uintptr_t)classes[held].address,
					(uint32_t)(uintptr_t)lock, (uint32_t)call_site,
					0, held, class_id);
			}
			state->held[state->count++] = (struct held_lock){
				.class_id = class_id, .depth = 1, .acquired_at = now,
			};
		}
	}
	cpu_state[cpu].waiting_class = UINT16_MAX;
	cpu_state[cpu].contended = 0;
	graph_unlock(flags);
	waitdep_wait_end(pid, WAITDEP_LOCK, (uintptr_t)lock);
	waitdep_set_owner(WAITDEP_LOCK, (uintptr_t)lock, pid);
	trace_emit(TRACE_LOCK_ACQUIRED, cycle != 0 ? TRACE_FLAG_ERROR : TRACE_FLAG_NONE,
		(struct trace_context){ 0 }, (uint32_t)(uintptr_t)lock,
		(uint32_t)wait, (uint32_t)(wait >> 32), (uint32_t)call_site,
		class_id, cycle);
	if (cycle)
		trace_emit(TRACE_LOCKDEP_CYCLE, TRACE_FLAG_ERROR,
			(struct trace_context){ 0 }, cycle, class_id, pid,
			(uint32_t)(uintptr_t)lock, 0, 0);
#else
	(void)lock;
	(void)call_site;
#endif
}

void lockdep_lock_released(const void *lock, uintptr_t call_site)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized || lock == nullptr)
		return;
	uint8_t cpu = cpu_index();
	uint32_t pid = current_pid();
	uint64_t now = clock_now();
	uint64_t held_time = 0;
	uint16_t class_id;
	bool found = false;
	bool fully_released = false;
	uint32_t flags = graph_lock();
	class_id = class_find(lock);
	if (class_id != UINT16_MAX) {
		struct lockdep_cpu_state *state = &cpu_state[cpu];
		for (uint16_t i = state->count; i != 0; --i) {
			if (state->held[i - 1].class_id != class_id)
				continue;
			held_time = now - state->held[i - 1].acquired_at;
			if (state->held[i - 1].depth > 1) {
				--state->held[i - 1].depth;
				held_time = 0;
				found = true;
				break;
			}
			if (held_time > classes[class_id].max_hold)
				classes[class_id].max_hold = held_time;
			classes[class_id].total_hold += held_time;
			if (i != state->count)
				state->held[i - 1] = state->held[state->count - 1];
			--state->count;
			classes[class_id].owner_pid = 0;
			classes[class_id].owner_cpu = TRACE_CPU_UNKNOWN;
			found = true;
			fully_released = true;
			break;
		}
	}
	graph_unlock(flags);
	if (!found)
		trace_emit(TRACE_LOCK_RELEASE, TRACE_FLAG_ERROR,
			(struct trace_context){ 0 }, (uint32_t)(uintptr_t)lock,
			pid, (uint32_t)call_site, 0, class_id, 0);
	if (fully_released)
		waitdep_release(WAITDEP_LOCK, (uintptr_t)lock);
	trace_emit(TRACE_LOCK_RELEASE, found ? TRACE_FLAG_NONE : TRACE_FLAG_ERROR,
		(struct trace_context){ 0 }, (uint32_t)(uintptr_t)lock,
		(uint32_t)held_time, (uint32_t)(held_time >> 32),
		(uint32_t)call_site, class_id, pid);
#else
	(void)lock;
	(void)call_site;
#endif
}
