#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <kernel/lockdep.h>

typedef struct {
	volatile bool locked;
} spinlock_t;

static inline uint32_t local_irq_save(void)
{
	uint32_t flags;
	__asm__ volatile("pushfl; popl %0; cli" : "=r"(flags) : : "memory", "cc");
	return flags;
}

static inline void local_irq_restore(uint32_t flags)
{
	__asm__ volatile("pushl %0; popfl" : : "r"(flags) : "memory", "cc");
}

static inline void spin_lock_init(spinlock_t *lock)
{
	__atomic_clear(&lock->locked, __ATOMIC_RELAXED);
}

static inline void spin_lock(spinlock_t *lock)
{
	uintptr_t call_site = (uintptr_t)__builtin_return_address(0);
	lockdep_lock_attempt(lock, call_site);
	bool contended = false;
	while (__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE)) {
		if (!contended) {
			contended = true;
			lockdep_lock_contended(lock, call_site);
		}
		__asm__ volatile("pause" : : : "memory");
	}
	lockdep_lock_acquired(lock, call_site);
}

static inline void spin_unlock(spinlock_t *lock)
{
	lockdep_lock_released(lock, (uintptr_t)__builtin_return_address(0));
	__atomic_clear(&lock->locked, __ATOMIC_RELEASE);
}

static inline uint32_t spin_lock_irqsave(spinlock_t *lock)
{
	uint32_t flags = local_irq_save();
	spin_lock(lock);
	return flags;
}

static inline void spin_unlock_irqrestore(spinlock_t *lock, uint32_t flags)
{
	spin_unlock(lock);
	local_irq_restore(flags);
}
