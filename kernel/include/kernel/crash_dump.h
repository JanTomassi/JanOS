#pragma once

#include <kernel/interrupt.h>

#include <stdint.h>

#define CRASH_DUMP_MAGIC 0x5343524au /* bytes: JCRS, little endian */
#define CRASH_DUMP_VERSION 1u

enum crash_dump_reason {
	CRASH_DUMP_EXCEPTION = 1,
	CRASH_DUMP_PANIC = 2,
	CRASH_DUMP_STACK_FAILURE = 3,
};

struct crash_dump_record {
	uint32_t magic;
	uint16_t version;
	uint16_t size;
	uint32_t reason;
	uint32_t cpu;
	uint32_t pid;
	uint32_t vector;
	uint32_t cr2;
	uint32_t cr3;
	uint32_t source_line;
	uint32_t source_file;
	uint32_t source_function;
	struct i386_trap_frame frame;
};

_Static_assert(sizeof(struct crash_dump_record) == 120,
	"crash dump record layout changed");

void crash_dump_capture_exception(const struct i386_trap_frame *frame);
void crash_dump_panic(const char *file, uint32_t line, const char *function);
void crash_dump_stack_failure(uintptr_t return_address);
