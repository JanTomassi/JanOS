#pragma once

#include <stdbool.h>
#include <stdint.h>

#define TRACE_CPU_LIMIT 16u
#define TRACE_RING_CAPACITY 2048u
#define TRACE_EVENT_ARGUMENT_COUNT 6u
#define TRACE_STREAM_VERSION 1u
#define TRACE_STREAM_MAGIC 0x4352544au /* bytes: JTRC, little endian */
#define TRACE_STREAM_CHUNK_MAGIC 0x304e5043u /* bytes: CPN0, little endian */
#define TRACE_CPU_UNKNOWN 0xffu

enum trace_category {
	TRACE_CATEGORY_CORE = 1u << 0,
	TRACE_CATEGORY_SYSCALL = 1u << 1,
	TRACE_CATEGORY_SCHEDULER = 1u << 2,
	TRACE_CATEGORY_IPC = 1u << 3,
	TRACE_CATEGORY_LOCK = 1u << 4,
	TRACE_CATEGORY_MEMORY = 1u << 5,
	TRACE_CATEGORY_FUNCTION = 1u << 6,
	TRACE_CATEGORY_FUZZ = 1u << 7,
	TRACE_CATEGORY_ALL = 0xffu,
};

enum trace_event_flags {
	TRACE_FLAG_NONE = 0,
	TRACE_FLAG_INTERNAL = 1u << 0,
	TRACE_FLAG_CONTENDED = 1u << 1,
	TRACE_FLAG_ERROR = 1u << 2,
	TRACE_FLAG_TRUNCATED = 1u << 3,
};

enum trace_scheduler_reason {
	TRACE_SCHED_SWITCH_QUANTUM = 1,
	TRACE_SCHED_SWITCH_YIELD = 2,
	TRACE_SCHED_SWITCH_BLOCK = 3,
	TRACE_SCHED_SWITCH_WAKE = 4,
	TRACE_SCHED_SWITCH_IPI = 5,
	TRACE_SCHED_SWITCH_IDLE = 6,
};

enum trace_ipc_wait_kind {
	TRACE_IPC_WAIT_RECEIVE = 1,
	TRACE_IPC_WAIT_QUEUE = 2,
	TRACE_IPC_WAIT_REPLY = 3,
};

enum trace_event_type {
	TRACE_BOOT_PHASE = 0x0001,
	TRACE_CPU_ONLINE = 0x0002,
	TRACE_IRQ_ENTER = 0x0003,
	TRACE_IRQ_EXIT = 0x0004,
	TRACE_IPI_SEND = 0x0005,
	TRACE_IPI_RECEIVE = 0x0006,
	TRACE_EXCEPTION = 0x0007,
	TRACE_PANIC = 0x0008,
	TRACE_CRASH_DUMP_BEGIN = 0x0009,
	TRACE_CRASH_DUMP_END = 0x000a,

	TRACE_SYSCALL_ENTER = 0x0100,
	TRACE_SYSCALL_EXIT = 0x0101,
	TRACE_SYSCALL_BLOCK = 0x0102,
	TRACE_USER_COPY_FAIL = 0x0103,

	TRACE_PROCESS_CREATE = 0x0200,
	TRACE_PROCESS_START = 0x0201,
	TRACE_PROCESS_STATE = 0x0202,
	TRACE_THREAD_RUN = 0x0203,
	TRACE_THREAD_BLOCK = 0x0204,
	TRACE_THREAD_WAKE = 0x0205,
	TRACE_THREAD_YIELD = 0x0206,
	TRACE_THREAD_PREEMPT = 0x0207,
	TRACE_CONTEXT_SWITCH = 0x0208,
	TRACE_THREAD_EXIT = 0x0209,
	TRACE_IDLE_ENTER = 0x020a,
	TRACE_IDLE_EXIT = 0x020b,

	TRACE_IPC_ENDPOINT_CREATE = 0x0300,
	TRACE_IPC_ENDPOINT_CLOSE = 0x0301,
	TRACE_IPC_CAPABILITY_GRANT = 0x0302,
	TRACE_IPC_CAPABILITY_REVOKE = 0x0303,
	TRACE_IPC_SEND_ATTEMPT = 0x0304,
	TRACE_IPC_QUEUED = 0x0305,
	TRACE_IPC_RECEIVE = 0x0306,
	TRACE_IPC_REPLY_ATTEMPT = 0x0307,
	TRACE_IPC_REPLY_DELIVERED = 0x0308,
	TRACE_IPC_CANCEL = 0x0309,
	TRACE_IPC_TIMEOUT = 0x030a,
	TRACE_IPC_BLOCK = 0x030b,
	TRACE_IPC_WAKE = 0x030c,
	TRACE_IPC_REJECT = 0x030d,
	TRACE_IPC_QUEUE_FULL = 0x030e,

	TRACE_LOCK_ATTEMPT = 0x0400,
	TRACE_LOCK_CONTENDED = 0x0401,
	TRACE_LOCK_ACQUIRED = 0x0402,
	TRACE_LOCK_RELEASE = 0x0403,
	TRACE_LOCK_ORDER = 0x0404,
	TRACE_LOCKDEP_CYCLE = 0x0405,
	TRACE_WAIT_BEGIN = 0x0406,
	TRACE_WAIT_END = 0x0407,
	TRACE_WAITDEP_CYCLE = 0x0408,

	TRACE_ALLOC = 0x0500,
	TRACE_FREE = 0x0501,
	TRACE_ALLOC_REJECT = 0x0502,
	TRACE_REDZONE_FAILURE = 0x0503,
	TRACE_DOUBLE_FREE = 0x0504,
	TRACE_QUARANTINE = 0x0505,

	TRACE_MAP = 0x0600,
	TRACE_UNMAP = 0x0601,
	TRACE_CR3_SWITCH = 0x0602,
	TRACE_PAGE_FAULT = 0x0603,
	TRACE_GUARD_FAULT = 0x0604,

	TRACE_FUNCTION_ENTER = 0x0700,
	TRACE_FUNCTION_EXIT = 0x0701,

	TRACE_SCHEDULE_POINT = 0x0800,
	TRACE_REPLAY_METADATA = 0x0801,
};

struct trace_context {
	uint64_t trace_id;
	uint32_t span_id;
	uint32_t parent_span_id;
};

struct trace_event {
	uint64_t timestamp;
	uint32_t sequence;
	uint16_t event;
	uint8_t cpu;
	uint8_t flags;
	uint32_t pid;
	uint32_t tid;
	uint64_t trace_id;
	uint32_t span_id;
	uint32_t parent_span_id;
	uint32_t arg[TRACE_EVENT_ARGUMENT_COUNT];
};

_Static_assert(sizeof(struct trace_event) == 64,
	"trace events must remain 64 bytes");

struct trace_stream_header {
	uint32_t magic;
	uint16_t version;
	uint16_t header_size;
	uint16_t event_size;
	uint16_t cpu_count;
	uint32_t ring_capacity;
	uint32_t boot_id;
	uint32_t flags;
};

struct trace_chunk_header {
	uint32_t magic;
	uint16_t header_size;
	uint16_t cpu;
	uint32_t first_sequence;
	uint32_t event_count;
	uint32_t dropped;
	uint32_t payload_size;
};

_Static_assert(sizeof(struct trace_stream_header) == 24,
	"trace stream header layout changed");
_Static_assert(sizeof(struct trace_chunk_header) == 24,
	"trace chunk header layout changed");

void trace_init(void);
void trace_mark_smp_ready(void);
void trace_cpu_online(uint8_t cpu, uint8_t apic_id);
void trace_set_mask(uint32_t mask);
uint32_t trace_get_mask(void);
struct trace_context trace_context_start(struct trace_context parent);
struct trace_context trace_context_current(void);
uint32_t trace_allocation_id(void);

void trace_emit(enum trace_event_type event, uint8_t flags,
	struct trace_context context,
	uint32_t arg0, uint32_t arg1, uint32_t arg2,
	uint32_t arg3, uint32_t arg4, uint32_t arg5);

/* Dump raw framed events to the initialized serial device. */
void trace_dump_serial(void);

/* Return aggregate loss information without touching the rings. */
void trace_get_loss(uint32_t *dropped, uint32_t *events);
