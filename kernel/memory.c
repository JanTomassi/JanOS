#include "memory.h"

void *memcpy(void *dest, const void *src, size_t count)
{
	unsigned char *d = dest;
	const unsigned char *s = src;
	while (count--)
		*d++ = *s++;
	return dest;
}

void *memset(void *dest, int value, size_t count)
{
	unsigned char *d = dest;
	while (count--)
		*d++ = (unsigned char)value;
	return dest;
}

int memcmp(const void *left, const void *right, size_t count)
{
	const unsigned char *a = left, *b = right;
	for (size_t i = 0; i < count; ++i)
		if (a[i] != b[i])
			return a[i] - b[i];
	return 0;
}

void *memchr(const void *data, int value, size_t count)
{
	const unsigned char *bytes = data;
	for (size_t i = 0; i < count; ++i)
		if (bytes[i] == (unsigned char)value)
			return (void *)&bytes[i];
	return 0;
}

int strcmp(const char *left, const char *right)
{
	while (*left && *left == *right) {
		++left;
		++right;
	}
	return (unsigned char)*left - (unsigned char)*right;
}
