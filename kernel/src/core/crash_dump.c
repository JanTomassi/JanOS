#include <kernel/crash_dump.h>

#include <kernel/process/process.h>
#include <kernel/serial.h>
#include <kernel/trace.h>

#include <arch/i386/smp.h>

#define CRASH_NOSP __attribute__((no_stack_protector, noinline))

#ifdef JANOS_DEBUG_STACK
static volatile bool crash_captured;
static volatile bool crash_serial_dumped;
static struct crash_dump_record crash_record;

static CRASH_NOSP uint32_t crash_current_pid(void)
{
	struct cpu_info *cpu = smp_current_cpu();
	return cpu == nullptr ? 0 : process_pid(cpu->current_process);
}

static CRASH_NOSP uint32_t crash_current_cpu(void)
{
	return smp_current_cpu_index();
}

static CRASH_NOSP uint32_t crash_current_cr3(void)
{
	uint32_t cr3;
	__asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
	return cr3;
}

static CRASH_NOSP void crash_dump_write_serial(void)
{
	if (__atomic_test_and_set(&crash_serial_dumped, __ATOMIC_ACQUIRE))
		return;

	trace_emit(TRACE_CRASH_DUMP_BEGIN, TRACE_FLAG_ERROR,
		(struct trace_context){ 0 }, crash_record.reason,
		crash_record.vector, crash_record.cr3, crash_record.cr2,
		crash_record.cpu, crash_record.pid);
	struct crash_dump_record record = crash_record;
	serial_write_raw((const uint8_t *)&record, sizeof(record));
	trace_dump_serial();
	trace_emit(TRACE_CRASH_DUMP_END, TRACE_FLAG_ERROR,
		(struct trace_context){ 0 }, crash_record.reason,
		crash_record.vector, crash_record.cr3, crash_record.cr2,
		crash_record.cpu, crash_record.pid);
}
#endif

CRASH_NOSP void crash_dump_capture_exception(const struct i386_trap_frame *frame)
{
#ifdef JANOS_DEBUG_STACK
	if (frame == nullptr || __atomic_test_and_set(&crash_captured, __ATOMIC_ACQUIRE))
		return;

	uint32_t cr2 = 0;
	if (frame->vector == INTN_PAGE_FAULT)
		__asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
	crash_record = (struct crash_dump_record){
		.magic = CRASH_DUMP_MAGIC,
		.version = CRASH_DUMP_VERSION,
		.size = sizeof(crash_record),
		.reason = CRASH_DUMP_EXCEPTION,
		.cpu = crash_current_cpu(),
		.pid = crash_current_pid(),
		.vector = frame->vector,
		.cr2 = cr2,
		.cr3 = crash_current_cr3(),
		.frame = *frame,
	};
	trace_emit(TRACE_EXCEPTION, TRACE_FLAG_ERROR, (struct trace_context){ 0 },
		frame->vector, frame->eip, frame->error_code, cr2,
		frame->cs, crash_record.cr3);
#else
	(void)frame;
#endif
}

CRASH_NOSP void crash_dump_panic(const char *file, uint32_t line, const char *function)
{
#ifdef JANOS_DEBUG_STACK
	if (!__atomic_test_and_set(&crash_captured, __ATOMIC_ACQUIRE)) {
		crash_record = (struct crash_dump_record){
			.magic = CRASH_DUMP_MAGIC,
			.version = CRASH_DUMP_VERSION,
			.size = sizeof(crash_record),
			.reason = CRASH_DUMP_PANIC,
			.cpu = crash_current_cpu(),
			.pid = crash_current_pid(),
			.cr3 = crash_current_cr3(),
			.source_line = line,
			.source_file = (uint32_t)(uintptr_t)file,
			.source_function = (uint32_t)(uintptr_t)function,
		};
	}
	crash_dump_write_serial();
#else
	(void)file;
	(void)line;
	(void)function;
#endif
}

CRASH_NOSP void crash_dump_stack_failure(uintptr_t return_address)
{
#ifdef JANOS_DEBUG_STACK
	if (!__atomic_test_and_set(&crash_captured, __ATOMIC_ACQUIRE)) {
		crash_record = (struct crash_dump_record){
			.magic = CRASH_DUMP_MAGIC,
			.version = CRASH_DUMP_VERSION,
			.size = sizeof(crash_record),
			.reason = CRASH_DUMP_STACK_FAILURE,
			.cpu = crash_current_cpu(),
			.pid = crash_current_pid(),
			.cr3 = crash_current_cr3(),
			.source_function = (uint32_t)return_address,
		};
	}
	trace_emit(TRACE_GUARD_FAULT, TRACE_FLAG_ERROR,
		(struct trace_context){ 0 }, (uint32_t)return_address,
		crash_record.pid, crash_record.cpu, crash_record.cr3, 0, 0);
	crash_dump_write_serial();
#else
	(void)return_address;
#endif
}
