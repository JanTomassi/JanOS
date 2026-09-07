#include <kernel/syscall.h>

#include <kernel/process/process.h>
#include <kernel/process/address_space.h>
#include <kernel/tty.h>
#include <kernel/vir_mem.h>
#include <kernel/scheduler.h>
#include <kernel/ipc.h>
#include <kernel/framebuffer_boot.h>
#include <kernel/process/process_service.h>
#include <kernel/trace.h>
#include <arch/i386/smp.h>

struct syscall_slot {
	syscall_handler_t handler;
	void *context;
};

static struct syscall_slot slots[JANOS_SYS_MAX];
static volatile uint32_t syscall_stats_guard;
static struct syscall_stats syscall_stats;

__attribute__((weak)) void process_account_current_syscall(uint32_t number)
{
	(void)number;
}

__attribute__((weak)) struct trace_context trace_context_current(void)
{
	return (struct trace_context){ 0 };
}

__attribute__((weak)) void trace_emit(enum trace_event_type event, uint8_t flags,
	struct trace_context context, uint32_t arg0, uint32_t arg1, uint32_t arg2,
	uint32_t arg3, uint32_t arg4, uint32_t arg5)
{
	(void)event;
	(void)flags;
	(void)context;
	(void)arg0;
	(void)arg1;
	(void)arg2;
	(void)arg3;
	(void)arg4;
	(void)arg5;
}

static uint64_t syscall_timestamp(void)
{
	uint32_t low;
	uint32_t high;
	__asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
	return ((uint64_t)high << 32) | low;
}

static void syscall_stats_lock(void)
{
	while (__sync_lock_test_and_set(&syscall_stats_guard, 1) != 0)
		__asm__ volatile("pause" ::: "memory");
}

static void syscall_stats_unlock(void)
{
	__sync_lock_release(&syscall_stats_guard);
}

bool copy_from_user(void *destination, const void *source, size_t length)
{
	struct process *process = process_current();
	return process != nullptr && (destination != nullptr || length == 0) &&
		address_space_validate(process_address_space(process), (uintptr_t)source,
			length, VMM_ENTRY_USER_SUPER_BIT) &&
		address_space_copy_from(process_address_space(process), destination,
			(uintptr_t)source, length);
}

bool copy_to_user(void *destination, const void *source, size_t length)
{
	struct process *process = process_current();
	return process != nullptr && (source != nullptr || length == 0) &&
		address_space_validate(process_address_space(process), (uintptr_t)destination,
			length, VMM_ENTRY_USER_SUPER_BIT | VMM_ENTRY_READ_WRITE_BIT) &&
		address_space_copy_to(process_address_space(process), (uintptr_t)destination,
			source, length);
}

bool user_buffer(uintptr_t address, size_t length, uint16_t flags)
{
	struct process *process = process_current();
	return process != nullptr && (length == 0 || address_space_validate(
		process_address_space(process), address, length, flags));
}

static int32_t syscall_read_handler(syscall_frame *frame, void *context)
{
	(void)context;
	if (frame->ebx != 0)
		return -SYSCALL_EBADF;
	if (frame->edx > INT32_MAX || !user_buffer(frame->ecx, frame->edx,
		VMM_ENTRY_USER_SUPER_BIT | VMM_ENTRY_READ_WRITE_BIT))
		return -SYSCALL_EFAULT;
	char buffer[256];
	size_t count = 0;
	while (count < frame->edx) {
		size_t chunk = frame->edx - count;
		if (chunk > sizeof(buffer))
			chunk = sizeof(buffer);
		int32_t got = console_read(buffer, chunk, frame);
		if (got == -SYSCALL_EIPC_BLOCKED)
			return got;
		if (got == 0)
			break;
		if (!copy_to_user((void *)(uintptr_t)frame->ecx + count, buffer, got))
			return -SYSCALL_EFAULT;
		count += got;
		break;
	}
	return (int32_t)count;
}

static int32_t syscall_write_handler(syscall_frame *frame, void *context)
{
	(void)context;
	if (frame->ebx != 1 && frame->ebx != 2)
		return -SYSCALL_EBADF;
	if (frame->edx > INT32_MAX || !user_buffer(frame->ecx, frame->edx,
		VMM_ENTRY_USER_SUPER_BIT))
		return -SYSCALL_EFAULT;
	char buffer[256];
	size_t count = 0;
	while (count < frame->edx) {
		size_t chunk = frame->edx - count;
		if (chunk > sizeof(buffer))
			chunk = sizeof(buffer);
		if (!copy_from_user(buffer, (const void *)(uintptr_t)frame->ecx + count, chunk))
			return -SYSCALL_EFAULT;
		console_write(buffer, chunk);
		count += chunk;
	}
	return (int32_t)count;
}

static int32_t syscall_exit_handler(syscall_frame *frame, void *context)
{
	(void)context;
	if (process_current() == nullptr)
		return -SYSCALL_ESRCH;
	process_exit_current((int32_t)frame->ebx);
	return 0;
}

static int32_t syscall_yield_handler(syscall_frame *frame, void *context)
{
	(void)context;
	scheduler_yield(frame);
	return 0;
}

static int32_t syscall_framebuffer_read(syscall_frame *frame, void *context)
{
	(void)context;
	if (frame->edx > JANOS_FRAMEBUFFER_OUTPUT_CHUNK ||
		!user_buffer(frame->ecx, frame->edx, VMM_ENTRY_USER_SUPER_BIT |
			VMM_ENTRY_READ_WRITE_BIT))
		return -SYSCALL_EFAULT;
	char buffer[JANOS_FRAMEBUFFER_OUTPUT_CHUNK];
	size_t count = framebuffer_console_read(buffer, frame->edx);
	if (count != 0 && !copy_to_user((void *)(uintptr_t)frame->ecx, buffer, count))
		return -SYSCALL_EFAULT;
	return (int32_t)count;
}

static int32_t syscall_cpu_get(syscall_frame *frame, void *context)
{
	(void)frame;
	(void)context;
	return (int32_t)smp_current_cpu_index();
}

void syscall_init(void)
{
	syscall_stats_guard = 0;
	syscall_stats = (struct syscall_stats){ 0 };
	for (size_t i = 0; i < JANOS_SYS_MAX; ++i)
		slots[i] = (struct syscall_slot){ 0 };
}

bool syscall_register(uint32_t number, syscall_handler_t handler, void *context)
{
	if (number >= JANOS_SYS_MAX || handler == nullptr || slots[number].handler != nullptr)
		return false;
	slots[number] = (struct syscall_slot){ .handler = handler, .context = context };
	return true;
}

int32_t syscall_dispatch(syscall_frame *frame)
{
	if (frame == nullptr)
		return -SYSCALL_ENOSYS;
	uint32_t number = frame->eax;
	process_account_current_syscall(number);
	struct trace_context syscall_trace = trace_context_current();
	trace_emit(TRACE_SYSCALL_ENTER, TRACE_FLAG_NONE, syscall_trace,
		number, frame->ebx, frame->ecx, frame->edx, frame->esi, frame->eip);
	uint64_t start = syscall_timestamp();
	int32_t result = -SYSCALL_ENOSYS;
	if (number < JANOS_SYS_MAX && slots[number].handler != nullptr)
		result = slots[number].handler(frame, slots[number].context);
	uint64_t elapsed = syscall_timestamp() - start;
	if (number < JANOS_SYS_MAX) {
		syscall_stats_lock();
		++syscall_stats.calls[number];
		syscall_stats.cycles[number] += elapsed;
		syscall_stats_unlock();
	}
	if (result == -SYSCALL_EIPC_BLOCKED)
		trace_emit(TRACE_SYSCALL_BLOCK, TRACE_FLAG_NONE, syscall_trace,
			number, frame->edx, frame->esi, 0, 0, 0);
	else
		trace_emit(TRACE_SYSCALL_EXIT, result < 0 ? TRACE_FLAG_ERROR : TRACE_FLAG_NONE,
			syscall_trace, number, (uint32_t)result,
			(uint32_t)elapsed, (uint32_t)(elapsed >> 32), 0, 0);
	/* A blocked IPC syscall has already saved its user continuation. */
	if (result != -SYSCALL_EIPC_BLOCKED)
		frame->eax = (uint32_t)result;
	return result;
}

void syscall_get_stats(struct syscall_stats *stats)
{
	if (stats == nullptr)
		return;
	syscall_stats_lock();
	*stats = syscall_stats;
	syscall_stats_unlock();
}

bool syscall_register_console_handlers(void)
{
	if (slots[JANOS_SYS_READ].handler != nullptr ||
	    slots[JANOS_SYS_WRITE].handler != nullptr ||
	    slots[JANOS_SYS_EXIT].handler != nullptr)
		return false;

        bool res = true;
	res &= syscall_register(JANOS_SYS_READ, syscall_read_handler, nullptr);
        res &= syscall_register(JANOS_SYS_YIELD, syscall_yield_handler, nullptr);
        res &= syscall_register(JANOS_SYS_WRITE, syscall_write_handler, nullptr);
        res &= syscall_register(JANOS_SYS_EXIT, syscall_exit_handler, nullptr);
        res &= syscall_register(JANOS_SYS_FRAMEBUFFER_READ, syscall_framebuffer_read, nullptr);
        res &= syscall_register(JANOS_SYS_CPU_GET, syscall_cpu_get, nullptr);

        return res;
}
