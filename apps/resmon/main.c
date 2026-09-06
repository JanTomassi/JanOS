#include <janos/resource.h>
#include <janos/process.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static void print(const char *text)
{
	(void)write(1, text, strlen(text));
}

static bool text_is(const char *text, const char *expected)
{
	size_t position = 0;
	while (expected[position] != '\0' && text[position] == expected[position])
		++position;
	return expected[position] == '\0' && text[position] == '\0';
}

static void print_u64(uint64_t value)
{
	char buffer[21];
	size_t position = sizeof(buffer);
	buffer[--position] = '\0';
	if (value == 0)
		buffer[--position] = '0';
	while (value != 0) {
		buffer[--position] = (char)('0' + value % 10);
		value /= 10;
	}
	print(buffer + position);
}

static void print_u32(uint32_t value)
{
	print_u64(value);
}

static void print_name(const char *name)
{
	size_t length = 0;
	while (length < JANOS_PROCESS_NAME_SIZE && name[length] != '\0')
		++length;
	(void)write(1, name, length);
}

static void print_state(uint32_t state)
{
	switch (state) {
	case JANOS_PROCESS_NEW: print("new"); break;
	case JANOS_PROCESS_READY: print("ready"); break;
	case JANOS_PROCESS_RUNNING: print("running"); break;
	case JANOS_PROCESS_BLOCKED: print("blocked"); break;
	case JANOS_PROCESS_ZOMBIE: print("zombie"); break;
	case JANOS_PROCESS_DEAD: print("dead"); break;
	default: print("unknown"); break;
	}
}

static void print_snapshot(const struct janos_resource_snapshot *snapshot)
{
	print("resmon version=");
	print_u32(snapshot->version);
	print(" tick=");
	print_u32(snapshot->sample_tick);
	print(" cpu=");
	print_u32(snapshot->online_cpu_count);
	print("/");
	print_u32(snapshot->cpu_count);
	print(" processes=");
	print_u32(snapshot->process_count);
	print("/");
	print_u32(snapshot->process_total);
	if ((snapshot->flags & JANOS_RESOURCE_FLAG_PROCESS_TRUNCATED) != 0)
		print(" truncated");
	print("\n");

	print("memory physical-total=");
	print_u64(snapshot->physical_total_bytes);
	print(" physical-used=");
	print_u64(snapshot->physical_used_bytes);
	print(" physical-free=");
	print_u64(snapshot->physical_free_bytes);
	print(" physical-metadata=");
	print_u64(snapshot->physical_metadata_bytes);
	print(" virtual-used=");
	print_u64(snapshot->virtual_used_bytes);
	print(" virtual-free=");
	print_u64(snapshot->virtual_free_bytes);
	print(" virtual-metadata=");
	print_u64(snapshot->virtual_metadata_bytes);
	print("\n");

	print("allocator metadata=");
	print_u64(snapshot->allocator_metadata_bytes);
	print(" gpa-reserved=");
	print_u64(snapshot->gpa_reserved_bytes);
	print(" gpa-used=");
	print_u64(snapshot->gpa_used_bytes);
	print(" gpa-free=");
	print_u64(snapshot->gpa_free_bytes);
	print(" gpa-regions=");
	print_u64(snapshot->gpa_region_count);
	print(" gpa-metadata=");
	print_u64(snapshot->gpa_metadata_bytes);
	print(" slab-reserved=");
	print_u64(snapshot->slab_reserved_bytes);
	print(" slab-in-use=");
	print_u64(snapshot->slab_in_use_bytes);
	print(" slab-free=");
	print_u64(snapshot->slab_free_bytes);
	print(" slab-caches=");
	print_u64(snapshot->slab_cache_count);
	print(" slab-count=");
	print_u64(snapshot->slab_count);
	print(" slab-metadata=");
	print_u64(snapshot->slab_metadata_bytes);
	print("\n");

	print("cpu scheduler-ticks=");
	print_u64(snapshot->scheduler_ticks);
	print(" busy-ticks=");
	print_u64(snapshot->busy_ticks);
	print(" context-switches=");
	print_u64(snapshot->context_switches);
	print("\n");

	print("ipc endpoints=");
	print_u64(snapshot->ipc_endpoint_count);
	print(" capabilities=");
	print_u64(snapshot->ipc_capability_count);
	print(" waiters=");
	print_u64(snapshot->ipc_waiter_count);
	print(" queued=");
	print_u64(snapshot->ipc_queued_bytes);
	print(" pending=");
	print_u64(snapshot->ipc_pending_bytes);
	print(" storage=");
	print_u64(snapshot->ipc_storage_bytes);
	print(" queue-storage=");
	print_u64(snapshot->ipc_queue_storage_bytes);
	print(" capability-storage=");
	print_u64(snapshot->ipc_capability_storage_bytes);
	print(" pending-storage=");
	print_u64(snapshot->ipc_pending_storage_bytes);
	print("\n");
	print("ipc sent=");
	print_u64(snapshot->ipc_messages_sent);
	print(" received=");
	print_u64(snapshot->ipc_messages_received);
	print(" replies=");
	print_u64(snapshot->ipc_replies);
	print(" notifications=");
	print_u64(snapshot->ipc_notifications);
	print(" blocked=");
	print_u64(snapshot->ipc_blocked);
	print(" sent-bytes=");
	print_u64(snapshot->ipc_payload_sent_bytes);
	print(" received-bytes=");
	print_u64(snapshot->ipc_payload_received_bytes);
	print("\n");

	print("syscalls\n");
	for (uint32_t i = 0; i < JANOS_SYS_MAX; ++i) {
		if (snapshot->syscall_calls[i] == 0 && snapshot->syscall_cycles[i] == 0)
			continue;
		print("  id=");
		print_u32(i);
		print(" calls=");
		print_u64(snapshot->syscall_calls[i]);
		print(" cycles=");
		print_u64(snapshot->syscall_cycles[i]);
		print("\n");
	}

	print("processes\n");
	for (uint32_t i = 0; i < snapshot->process_count; ++i) {
		const struct janos_resource_process *process = &snapshot->processes[i];
		print("  pid=");
		print_u32(process->pid);
		print(" name=");
		print_name(process->name);
		print(" state=");
		print_state(process->state);
		print(" cpu=");
		print_u32(process->cpu);
		print(" ticks=");
		print_u64(process->cpu_ticks);
		print(" syscalls=");
		print_u64(process->syscall_calls);
		print(" ipc=");
		print_u64(process->ipc_calls);
		print(" mappings=");
		print_u32(process->mapping_count);
		print(" virtual=");
		print_u64(process->virtual_bytes);
		print(" owned=");
		print_u64(process->owned_bytes);
		print(" borrowed=");
		print_u64(process->borrowed_bytes);
		print(" metadata=");
		print_u64(process->metadata_bytes);
		print("\n");
	}
}

static int32_t read_snapshot(struct janos_resource_snapshot *snapshot)
{
	int32_t result = janos_resource_snapshot(snapshot);
	if (result < 0)
		return result;
	if (snapshot->version != JANOS_RESOURCE_VERSION ||
		snapshot->size < sizeof(*snapshot))
		return -JANOS_EFAULT;
	return 0;
}

static int run_once(void)
{
	struct janos_resource_snapshot snapshot;
	int32_t result = read_snapshot(&snapshot);
	if (result < 0) {
		print("resmon: snapshot failed error=");
		print_u32((uint32_t)-result);
		print("\n");
		return 1;
	}
	print_snapshot(&snapshot);
	return 0;
}

static int run_watch(void)
{
	for (;;) {
		struct janos_resource_snapshot snapshot;
		int32_t result = read_snapshot(&snapshot);
		if (result < 0) {
			print("resmon: snapshot failed error=");
			print_u32((uint32_t)-result);
			print("\n");
			return 1;
		}
		print_snapshot(&snapshot);
		uint32_t start_tick = snapshot.sample_tick;
		for (;;) {
			(void)sched_yield();
			result = read_snapshot(&snapshot);
			if (result < 0)
				return 1;
			if ((uint32_t)(snapshot.sample_tick - start_tick) >= 100u)
				break;
		}
		print("\n");
	}
}

int main(int argc, char **argv)
{
	if (argc >= 2 && text_is(argv[1], "watch"))
		return run_watch();
	return run_once();
}
