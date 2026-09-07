#pragma once

#include <stdint.h>

enum waitdep_resource_kind {
	WAITDEP_LOCK = 1,
	WAITDEP_IPC_REQUEST = 2,
	WAITDEP_ENDPOINT = 3,
	WAITDEP_ENDPOINT_QUEUE = 4,
	WAITDEP_PROCESS = 5,
};

void waitdep_init(void);
void waitdep_wait(uint32_t pid, enum waitdep_resource_kind kind,
	uint64_t resource, uint32_t owner_pid);
bool waitdep_wait_end(uint32_t pid, enum waitdep_resource_kind kind,
	uint64_t resource);
void waitdep_set_owner(enum waitdep_resource_kind kind, uint64_t resource,
	uint32_t owner_pid);
void waitdep_release(enum waitdep_resource_kind kind, uint64_t resource);
void waitdep_remove_process(uint32_t pid);
