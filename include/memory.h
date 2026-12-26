#pragma once
#include <stddef.h>

void *memcpy(void *dest, const void *src, size_t count);
void *memset(void *dest, int value, size_t count);
int memcmp(const void *left, const void *right, size_t count);
void *memchr(const void *data, int value, size_t count);
int strcmp(const char *left, const char *right);
