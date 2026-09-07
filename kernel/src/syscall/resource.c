#include <kernel/resource.h>

#include <kernel/allocator.h>
#include <kernel/display.h>
#include <kernel/ipc.h>
#include <kernel/mem_allocs.h>
#include <kernel/phy_mem.h>
#include <kernel/process/process.h>
#include <kernel/scheduler.h>
#include <kernel/syscall.h>
#include <kernel/timer.h>
#include <kernel/vir_mem.h>
#include <arch/i386/smp.h>

#include <janos/resource.h>

#include <string.h>

static uint32_t resource_snapshot_markers;

static void resource_collect(struct janos_resource_snapshot *snapshot)
{
	struct scheduler_stats scheduler;
	struct phy_mem_stats physical;
	struct vmm_stats virtual_memory;
	struct allocator_stats gpa;
	struct slab_stats slab;
	struct ipc_stats ipc;
	struct syscall_stats syscall;
	size_t cpu_count = 0;
	struct cpu_info *cpus = smp_get_cpus(&cpu_count);

	*snapshot = (struct janos_resource_snapshot){
		.version = JANOS_RESOURCE_VERSION,
		.size = sizeof(*snapshot),
	};
	snapshot->cpu_count = (uint32_t)cpu_count;
	for (size_t i = 0; i < cpu_count; ++i)
		if (cpus[i].online)
			++snapshot->online_cpu_count;

	scheduler_get_stats(&scheduler);
	snapshot->sample_tick = (uint32_t)scheduler.total_ticks;
	snapshot->scheduler_ticks = scheduler.total_ticks;
	snapshot->busy_ticks = scheduler.busy_ticks;
	snapshot->context_switches = scheduler.context_switches;

	phy_mem_get_stats(&physical);
	snapshot->physical_total_bytes = physical.total_bytes;
	snapshot->physical_free_bytes = physical.free_bytes;
	snapshot->physical_used_bytes = physical.allocated_bytes;
	snapshot->physical_metadata_bytes = physical.bitmap_bytes;

	vmm_get_stats(&virtual_memory);
	snapshot->virtual_used_bytes = virtual_memory.used_bytes;
	snapshot->virtual_free_bytes = virtual_memory.free_bytes;
	snapshot->virtual_metadata_bytes = virtual_memory.metadata_bytes;

	mem_get_allocator_stats(&gpa);
	snapshot->gpa_reserved_bytes = gpa.reserved_bytes;
	snapshot->gpa_used_bytes = gpa.used_bytes;
	snapshot->gpa_free_bytes = gpa.free_bytes;
	snapshot->gpa_region_count = gpa.region_count;
	snapshot->gpa_metadata_bytes = gpa.metadata_bytes;

	slab_get_stats(&slab);
	snapshot->slab_reserved_bytes = slab.reserved_bytes;
	snapshot->slab_in_use_bytes = slab.in_use_bytes;
	snapshot->slab_free_bytes = slab.free_bytes;
	snapshot->slab_cache_count = slab.cache_count;
	snapshot->slab_count = slab.slab_count;
	snapshot->slab_metadata_bytes = slab.metadata_bytes;
	snapshot->allocator_metadata_bytes = physical.bitmap_bytes +
		virtual_memory.metadata_bytes + gpa.metadata_bytes + slab.metadata_bytes;

	ipc_get_stats(&ipc);
	snapshot->ipc_storage_bytes = ipc.storage_bytes;
	snapshot->ipc_queue_storage_bytes = ipc.queue_storage_bytes;
	snapshot->ipc_capability_storage_bytes = ipc.capability_storage_bytes;
	snapshot->ipc_pending_storage_bytes = ipc.pending_storage_bytes;
	snapshot->ipc_queued_bytes = ipc.queued_bytes;
	snapshot->ipc_pending_bytes = ipc.pending_bytes;
	snapshot->ipc_endpoint_count = ipc.endpoint_count;
	snapshot->ipc_capability_count = ipc.capability_count;
	snapshot->ipc_waiter_count = ipc.waiter_count;
	snapshot->ipc_messages_sent = ipc.messages_sent;
	snapshot->ipc_messages_received = ipc.messages_received;
	snapshot->ipc_replies = ipc.replies;
	snapshot->ipc_notifications = ipc.notifications;
	snapshot->ipc_blocked = ipc.blocked;
	snapshot->ipc_payload_sent_bytes = ipc.payload_sent_bytes;
	snapshot->ipc_payload_received_bytes = ipc.payload_received_bytes;

	syscall_get_stats(&syscall);
	memcpy(snapshot->syscall_calls, syscall.calls,
		sizeof(snapshot->syscall_calls));
	memcpy(snapshot->syscall_cycles, syscall.cycles,
		sizeof(snapshot->syscall_cycles));

	size_t process_total = 0;
	snapshot->process_count = (uint32_t)process_get_resource_stats(
		snapshot->processes, JANOS_RESOURCE_MAX_PROCESSES, &process_total);
	snapshot->process_total = (uint32_t)process_total;
	if (process_total > JANOS_RESOURCE_MAX_PROCESSES)
		snapshot->flags |= JANOS_RESOURCE_FLAG_PROCESS_TRUNCATED;
}

static bool activate_kernel_space(uint32_t *old_page_directory)
{
	if (old_page_directory == nullptr)
		return false;
	__asm__ volatile("mov %%cr3, %0" : "=r"(*old_page_directory) : : "memory");
	const fatptr_t *kernel_page_directory = vmm_kernel_page_directory();
	return kernel_page_directory != nullptr &&
		vmm_page_directory_activate(kernel_page_directory);
}

static void restore_page_directory(uint32_t page_directory)
{
	__asm__ volatile("mov %0, %%cr3" : : "r"(page_directory) : "memory");
}

static int32_t resource_snapshot_handler(syscall_frame *frame, void *context)
{
	(void)context;
	if (frame->ebx != JANOS_RESOURCE_QUERY_SNAPSHOT ||
		frame->edx < sizeof(struct janos_resource_snapshot))
		return -JANOS_EINVAL;
	if (!user_buffer(frame->ecx, sizeof(struct janos_resource_snapshot),
		VMM_ENTRY_USER_SUPER_BIT | VMM_ENTRY_READ_WRITE_BIT))
		return -SYSCALL_EFAULT;
	struct janos_resource_snapshot snapshot;
	uint32_t old_page_directory;
	if (!activate_kernel_space(&old_page_directory))
		return -SYSCALL_EFAULT;
	uint32_t marker = __atomic_add_fetch(&resource_snapshot_markers, 1,
		__ATOMIC_RELAXED);
	if (marker <= 32)
		kprintf("[resmon] snapshot begin=%u tick=%u cpu=%u\n", marker,
			(unsigned)timer_current_tick(), (unsigned)smp_current_cpu_index());
	resource_collect(&snapshot);
	if (marker <= 32)
		kprintf("[resmon] snapshot end=%u processes=%u/%u\n", marker,
			(unsigned)snapshot.process_count, (unsigned)snapshot.process_total);
	restore_page_directory(old_page_directory);
	return copy_to_user((void *)(uintptr_t)frame->ecx, &snapshot,
		sizeof(snapshot)) ? 0 : -SYSCALL_EFAULT;
}

bool resource_register_syscall(void)
{
	return syscall_register(JANOS_SYS_RESOURCE_SNAPSHOT,
		resource_snapshot_handler, nullptr);
}
