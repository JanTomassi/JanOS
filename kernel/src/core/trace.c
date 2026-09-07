#include <kernel/trace.h>

#include <kernel/process/process.h>
#include <kernel/serial.h>
#include <arch/i386/smp.h>

#include <stddef.h>
#include <string.h>

#ifdef JANOS_DEBUG_STACK
struct trace_ring {
	struct trace_event events[TRACE_RING_CAPACITY];
	uint32_t next_sequence;
	uint32_t dropped;
	uint32_t generation;
	uint8_t enabled;
	uint8_t recursion_depth;
};

static struct trace_ring rings[TRACE_CPU_LIMIT];
static uint32_t trace_mask;
static uint32_t trace_boot_id;
static uint32_t trace_next_span;
static uint32_t trace_next_allocation;
static uint32_t trace_event_count;
static uint32_t trace_total_dropped;
static bool trace_initialized;
static bool trace_smp_ready;
static bool trace_dumping;

static uint64_t trace_clock(void)
{
	uint32_t low;
	uint32_t high;
	__asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
	return ((uint64_t)high << 32) | low;
}

static uint8_t trace_category(enum trace_event_type event)
{
	if (event < 0x0100)
		return TRACE_CATEGORY_CORE;
	if (event < 0x0200)
		return TRACE_CATEGORY_SYSCALL;
	if (event < 0x0300)
		return TRACE_CATEGORY_SCHEDULER;
	if (event < 0x0400)
		return TRACE_CATEGORY_IPC;
	if (event < 0x0500)
		return TRACE_CATEGORY_LOCK;
	if (event < 0x0700)
		return TRACE_CATEGORY_MEMORY;
	if (event < 0x0800)
		return TRACE_CATEGORY_FUNCTION;
	return TRACE_CATEGORY_FUZZ;
}

static uint8_t trace_cpu_slot(void)
{
	if (!__atomic_load_n(&trace_smp_ready, __ATOMIC_ACQUIRE))
		return 0;
	uint8_t cpu = smp_current_cpu_index();
	return cpu < TRACE_CPU_LIMIT ? cpu : 0;
}

static uint8_t trace_cpu_id(void)
{
	if (!__atomic_load_n(&trace_smp_ready, __ATOMIC_ACQUIRE))
		return TRACE_CPU_UNKNOWN;
	uint8_t cpu = smp_current_cpu_index();
	return cpu < TRACE_CPU_LIMIT ? cpu : TRACE_CPU_UNKNOWN;
}

static uint32_t trace_current_pid(void)
{
	if (!__atomic_load_n(&trace_smp_ready, __ATOMIC_ACQUIRE))
		return 0;
	struct cpu_info *cpu = smp_current_cpu();
	return cpu == nullptr ? 0 : process_pid(cpu->current_process);
}

static void trace_note_drop(struct trace_ring *ring)
{
	__atomic_add_fetch(&ring->dropped, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&trace_total_dropped, 1, __ATOMIC_RELAXED);
}

static void trace_wait_for_writers(uint8_t skip_cpu)
{
	for (size_t cpu = 0; cpu < TRACE_CPU_LIMIT; ++cpu) {
		if (cpu == skip_cpu)
			continue;
		while (__atomic_load_n(&rings[cpu].recursion_depth, __ATOMIC_ACQUIRE) != 0)
			__asm__ volatile("pause" ::: "memory");
	}
}
#else
static bool trace_initialized;
#endif

struct trace_context trace_context_start(struct trace_context parent)
{
#ifdef JANOS_DEBUG_STACK
	uint32_t span = __atomic_add_fetch(&trace_next_span, 1, __ATOMIC_RELAXED);
	if (span == 0)
		span = __atomic_add_fetch(&trace_next_span, 1, __ATOMIC_RELAXED);
	uint64_t trace_id = parent.trace_id;
	if (trace_id == 0) {
		uint32_t boot_id = trace_boot_id == 0 ? 1 : trace_boot_id;
		trace_id = ((uint64_t)boot_id << 32) | span;
	}
	return (struct trace_context){
		.trace_id = trace_id,
		.span_id = span,
		.parent_span_id = parent.span_id,
	};
#else
	(void)parent;
	return (struct trace_context){ 0 };
#endif
}

uint32_t trace_allocation_id(void)
{
#ifdef JANOS_DEBUG_STACK
	uint32_t id = __atomic_add_fetch(&trace_next_allocation, 1, __ATOMIC_RELAXED);
	if (id == 0)
		id = __atomic_add_fetch(&trace_next_allocation, 1, __ATOMIC_RELAXED);
	return id;
#else
	return 0;
#endif
}

struct trace_context trace_context_current(void)
{
#ifdef JANOS_DEBUG_STACK
	if (!__atomic_load_n(&trace_smp_ready, __ATOMIC_ACQUIRE))
		return (struct trace_context){ 0 };
	struct cpu_info *cpu = smp_current_cpu();
	return cpu == nullptr ? (struct trace_context){ 0 } :
		process_trace_context(cpu->current_process);
#else
	return (struct trace_context){ 0 };
#endif
}

void trace_init(void)
{
#ifdef JANOS_DEBUG_STACK
	for (size_t cpu = 0; cpu < TRACE_CPU_LIMIT; ++cpu) {
		memset(&rings[cpu], 0, sizeof(rings[cpu]));
		rings[cpu].enabled = 1;
		rings[cpu].generation = 1;
	}
	trace_mask = TRACE_CATEGORY_ALL;
	trace_boot_id = (uint32_t)trace_clock();
	if (trace_boot_id == 0)
		trace_boot_id = 1;
	trace_next_span = 0;
	trace_next_allocation = 0;
	trace_event_count = 0;
	trace_total_dropped = 0;
	trace_dumping = false;
	trace_smp_ready = false;
	trace_initialized = true;
#else
	trace_initialized = false;
#endif
}

void trace_mark_smp_ready(void)
{
#ifdef JANOS_DEBUG_STACK
	__atomic_store_n(&trace_smp_ready, true, __ATOMIC_RELEASE);
#endif
}

void trace_cpu_online(uint8_t cpu, uint8_t apic_id)
{
#ifdef JANOS_DEBUG_STACK
	if (cpu >= TRACE_CPU_LIMIT)
		return;
	rings[cpu].enabled = 1;
	trace_emit(TRACE_CPU_ONLINE, TRACE_FLAG_NONE, (struct trace_context){ 0 },
		cpu, apic_id, 0, 0, 0, 0);
#else
	(void)cpu;
	(void)apic_id;
#endif
}

void trace_set_mask(uint32_t mask)
{
#ifdef JANOS_DEBUG_STACK
	trace_mask = mask;
#else
	(void)mask;
#endif
}

uint32_t trace_get_mask(void)
{
#ifdef JANOS_DEBUG_STACK
	return trace_mask;
#else
	return 0;
#endif
}

void trace_emit(enum trace_event_type event, uint8_t flags,
	struct trace_context context,
	uint32_t arg0, uint32_t arg1, uint32_t arg2,
	uint32_t arg3, uint32_t arg4, uint32_t arg5)
{
#ifdef JANOS_DEBUG_STACK
	if (!trace_initialized || (trace_mask & trace_category(event)) == 0)
		return;
	uint8_t slot_index = trace_cpu_slot();
	struct trace_ring *ring = &rings[slot_index];
	if (!ring->enabled)
		return;

	uint32_t irq_flags;
	__asm__ volatile("pushfl; popl %0; cli" : "=r"(irq_flags) : : "memory", "cc");
	if (ring->recursion_depth != 0) {
		__asm__ volatile("pushl %0; popfl" : : "r"(irq_flags) : "memory", "cc");
		return;
	}
	__atomic_store_n(&ring->recursion_depth, 1, __ATOMIC_RELEASE);
	if (__atomic_load_n(&trace_dumping, __ATOMIC_ACQUIRE)) {
		trace_note_drop(ring);
		__atomic_store_n(&ring->recursion_depth, 0, __ATOMIC_RELEASE);
		__asm__ volatile("pushl %0; popfl" : : "r"(irq_flags) : "memory", "cc");
		return;
	}
	bool flush = false;
	if (ring->next_sequence >= TRACE_RING_CAPACITY) {
		trace_note_drop(ring);
		__atomic_store_n(&ring->recursion_depth, 0, __ATOMIC_RELEASE);
		__asm__ volatile("pushl %0; popfl" : : "r"(irq_flags) : "memory", "cc");
		trace_dump_serial();
		return;
	}
	uint32_t sequence = ring->next_sequence++;
	struct trace_event *record = &ring->events[sequence % TRACE_RING_CAPACITY];
	uint32_t pid = trace_current_pid();
	if (context.trace_id == 0)
		context = trace_context_current();
	*record = (struct trace_event){
		.timestamp = trace_clock(),
		.sequence = sequence,
		.event = (uint16_t)event,
		.cpu = trace_cpu_id(),
		.flags = flags,
		.pid = pid,
		.tid = pid,
		.trace_id = context.trace_id,
		.span_id = context.span_id,
		.parent_span_id = context.parent_span_id,
		.arg = { arg0, arg1, arg2, arg3, arg4, arg5 },
	};
	__asm__ volatile("" ::: "memory");
	__atomic_add_fetch(&trace_event_count, 1, __ATOMIC_RELAXED);
	flush = ring->next_sequence == TRACE_RING_CAPACITY;
	__atomic_store_n(&ring->recursion_depth, 0, __ATOMIC_RELEASE);
	__asm__ volatile("pushl %0; popfl" : : "r"(irq_flags) : "memory", "cc");
	if (flush)
		trace_dump_serial();
#else
	(void)event;
	(void)flags;
	(void)context;
	(void)arg0;
	(void)arg1;
	(void)arg2;
	(void)arg3;
	(void)arg4;
	(void)arg5;
#endif
}

void trace_dump_serial(void)
{
#ifdef JANOS_DEBUG_STACK
	if (!trace_initialized ||
		__atomic_test_and_set(&trace_dumping, __ATOMIC_ACQUIRE))
		return;
	uint8_t current_cpu = trace_cpu_slot();
	bool current_writer = rings[current_cpu].recursion_depth != 0;
	trace_wait_for_writers(current_writer ? current_cpu : TRACE_CPU_UNKNOWN);
	struct trace_stream_header header = {
		.magic = TRACE_STREAM_MAGIC,
		.version = TRACE_STREAM_VERSION,
		.header_size = sizeof(header),
		.event_size = sizeof(struct trace_event),
		.cpu_count = TRACE_CPU_LIMIT,
		.ring_capacity = TRACE_RING_CAPACITY,
		.boot_id = trace_boot_id,
		.flags = trace_mask,
	};
	serial_write_raw((const uint8_t *)&header, sizeof(header));
	for (uint16_t cpu = 0; cpu < TRACE_CPU_LIMIT; ++cpu) {
		struct trace_ring *ring = &rings[cpu];
		uint32_t count = ring->next_sequence < TRACE_RING_CAPACITY ?
			ring->next_sequence : TRACE_RING_CAPACITY;
		uint32_t first = ring->next_sequence - count;
		uint32_t dropped = __atomic_load_n(&ring->dropped, __ATOMIC_RELAXED);
		struct trace_chunk_header chunk = {
			.magic = TRACE_STREAM_CHUNK_MAGIC,
			.header_size = sizeof(chunk),
			.cpu = cpu,
			.first_sequence = first,
			.event_count = count,
			.dropped = dropped,
			.payload_size = count * sizeof(struct trace_event),
		};
		serial_write_raw((const uint8_t *)&chunk, sizeof(chunk));
		for (uint32_t sequence = first; sequence < ring->next_sequence; ++sequence) {
			struct trace_event record = ring->events[sequence % TRACE_RING_CAPACITY];
			serial_write_raw((const uint8_t *)&record, sizeof(record));
		}
		if (!(current_writer && cpu == current_cpu)) {
			(void)__atomic_fetch_sub(&ring->dropped, dropped, __ATOMIC_RELAXED);
			ring->next_sequence = 0;
			if (++ring->generation == 0)
				ring->generation = 1;
		}
	}
	__atomic_clear(&trace_dumping, __ATOMIC_RELEASE);
#endif
}

void trace_get_loss(uint32_t *dropped, uint32_t *events)
{
#ifdef JANOS_DEBUG_STACK
	if (dropped != nullptr) {
		*dropped = __atomic_load_n(&trace_total_dropped, __ATOMIC_RELAXED);
	}
	if (events != nullptr)
		*events = __atomic_load_n(&trace_event_count, __ATOMIC_RELAXED);
#else
	if (dropped != nullptr)
		*dropped = 0;
	if (events != nullptr)
		*events = 0;
#endif
}
