#pragma once

#include <stdint.h>

/* These hooks are intentionally address-based until named lock classes exist. */
void lockdep_init(void);
void lockdep_mark_smp_ready(void);
void lockdep_lock_attempt(const void *lock, uintptr_t call_site);
void lockdep_lock_contended(const void *lock, uintptr_t call_site);
void lockdep_lock_acquired(const void *lock, uintptr_t call_site);
void lockdep_lock_released(const void *lock, uintptr_t call_site);
