#pragma once

#include <stdint.h>

#include <janos/syscall.h>

#define JANOS_RESOURCE_VERSION 1u
#define JANOS_RESOURCE_MAX_PROCESSES 32u
#define JANOS_RESOURCE_FLAG_PROCESS_TRUNCATED (1u << 0)

enum janos_resource_query {
	JANOS_RESOURCE_QUERY_SNAPSHOT = 0,
};

/* Resource counters captured for one process at a sampling instant. */
struct janos_resource_process {
	uint32_t pid;
	uint32_t state;
	uint32_t cpu;
	uint32_t affinity;
	uint32_t address_space;
	uint32_t mapping_count;
	uint32_t reserved;
	uint64_t cpu_ticks;
	uint64_t syscall_calls;
	uint64_t ipc_calls;
	uint64_t virtual_bytes;
	uint64_t owned_bytes;
	uint64_t borrowed_bytes;
	uint64_t metadata_bytes;
	char name[16];
};

/*
 * A read-only, versioned system resource snapshot.
 *
 * Memory values are byte counts.  Scheduler and syscall cycle values are
 * cumulative counters, so a monitor can take two snapshots and report rates.
 * syscall_cycles uses the i386 TSC and is intended for relative overhead
 * comparisons, not wall-clock time conversion.  The allocator fields separate
 * live GPA regions, slab capacity, and bookkeeping metadata so unused capacity
 * is not mistaken for metadata overhead.
 */
struct janos_resource_snapshot {
	uint32_t version;
	uint32_t size;
	uint32_t sample_tick;
	uint32_t cpu_count;
	uint32_t online_cpu_count;
	uint32_t process_count;
	uint32_t process_total;
	uint32_t flags;

	uint64_t scheduler_ticks;
	uint64_t busy_ticks;
	uint64_t context_switches;

	uint64_t physical_total_bytes;
	uint64_t physical_free_bytes;
	uint64_t physical_used_bytes;
	uint64_t physical_metadata_bytes;
	uint64_t virtual_used_bytes;
	uint64_t virtual_free_bytes;
	uint64_t virtual_metadata_bytes;

	uint64_t gpa_reserved_bytes;
	uint64_t gpa_used_bytes;
	uint64_t gpa_free_bytes;
	uint64_t gpa_region_count;
	uint64_t gpa_metadata_bytes;
	uint64_t slab_reserved_bytes;
	uint64_t slab_in_use_bytes;
	uint64_t slab_free_bytes;
	uint64_t slab_cache_count;
	uint64_t slab_count;
	uint64_t slab_metadata_bytes;
	uint64_t allocator_metadata_bytes;

	uint64_t ipc_storage_bytes;
	uint64_t ipc_queue_storage_bytes;
	uint64_t ipc_capability_storage_bytes;
	uint64_t ipc_pending_storage_bytes;
	uint64_t ipc_queued_bytes;
	uint64_t ipc_pending_bytes;
	uint64_t ipc_endpoint_count;
	uint64_t ipc_capability_count;
	uint64_t ipc_waiter_count;
	uint64_t ipc_messages_sent;
	uint64_t ipc_messages_received;
	uint64_t ipc_replies;
	uint64_t ipc_notifications;
	uint64_t ipc_blocked;
	uint64_t ipc_payload_sent_bytes;
	uint64_t ipc_payload_received_bytes;

	uint64_t syscall_calls[JANOS_SYS_MAX];
	uint64_t syscall_cycles[JANOS_SYS_MAX];

	struct janos_resource_process processes[JANOS_RESOURCE_MAX_PROCESSES];
};
