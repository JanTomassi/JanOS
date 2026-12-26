#pragma once
#include <stdbool.h>
#include <stdint.h>

struct frame;
enum user_fault { FAULT_OTHER, FAULT_PERMISSION, FAULT_TRANSLATION };
void print(const char *text);
void print_hex(uint64_t n);
void panic(const char *reason) __attribute__((noreturn));
struct frame *on_tick(struct frame *frame);
struct frame *on_syscall(struct frame *frame, uint64_t number, uint64_t arg);
struct frame *on_fault(uint64_t address, enum user_fault reason);
void run_demo(void);
void run_probes(uintptr_t guard);
