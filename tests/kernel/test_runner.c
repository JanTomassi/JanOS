#include <kernel/test.h>

#include <kernel/display.h>
#include <kernel/framebuffer.h>
#include <kernel/block_device.h>
#include <kernel/fat16.h>
#include <kernel/ipc.h>
#include <kernel/process/address_space.h>
#include <kernel/process/process.h>
#include <kernel/scheduler.h>
#include <kernel/syscall.h>
#include <kernel/allocator.h>
#include <kernel/phy_mem.h>
#include <kernel/vir_mem.h>
#include <arch/i386/context.h>
#include <arch/i386/smp.h>

#include "../../kernel/src/exec/multiboot_exec.h"

#include <stdint.h>
#include <string.h>

static size_t u32_to_decimal(uint32_t value, char *buffer, size_t size)
{
	char reversed[11];
	size_t length = 0;
	if (buffer == nullptr || size < 2)
		return 0;
	if (value == 0)
		reversed[length++] = '0';
	while (value != 0 && length < sizeof(reversed)) {
		reversed[length++] = (char)('0' + value % 10);
		value /= 10;
	}
	if (length + 1 > size)
		return 0;
	for (size_t i = 0; i < length; ++i)
		buffer[i] = reversed[length - i - 1];
	buffer[length] = '\0';
	return length;
}

static bool find_application_disk(const char *required_file,
                                  struct block_device *out_device)
{
	if (required_file == nullptr || out_device == nullptr)
		return false;
	for (size_t i = 0; i < block_device_count(); ++i) {
		struct block_device candidate;
		fat_dir_entry_t entry;
		if (!block_device_get(i, &candidate) ||
		    !fat16_find_entry_by_name(&candidate, required_file, &entry))
			continue;
		*out_device = candidate;
		return true;
	}
	return false;
}

static bool multiboot_cmdline_is(const void *multiboot_info,
                                 size_t multiboot_info_size,
                                 const char *expected)
{
	if (multiboot_info == nullptr || expected == nullptr ||
	    multiboot_info_size < MULTIBOOT_INFO_HEADER_SIZE)
		return false;
	uint32_t announced_size;
	memcpy(&announced_size, multiboot_info, sizeof(announced_size));
	if (announced_size < MULTIBOOT_INFO_HEADER_SIZE || announced_size > multiboot_info_size)
		return false;
	const uint8_t *info = multiboot_info;
	const uint8_t *end = info + announced_size;
	const struct multiboot_tag *tag =
		(const struct multiboot_tag *)(info + MULTIBOOT_INFO_HEADER_SIZE);
	while ((uintptr_t)tag < (uintptr_t)end) {
		if (tag->type == MULTIBOOT_TAG_TYPE_END)
			return false;
		if (tag->type == MULTIBOOT_TAG_TYPE_CMDLINE &&
		    tag->size >= sizeof(struct multiboot_tag_string)) {
			const struct multiboot_tag_string *cmdline =
				(const struct multiboot_tag_string *)tag;
			size_t available = tag->size - sizeof(*cmdline);
			size_t expected_size = strlen(expected) + 1;
			if (available == expected_size &&
			    memcmp(cmdline->string, expected, expected_size) == 0)
				return true;
		}
		uint32_t aligned_size = (tag->size + MULTIBOOT_TAG_ALIGN - 1) &
			~(MULTIBOOT_TAG_ALIGN - 1);
		if (aligned_size < tag->size || (uintptr_t)end - (uintptr_t)tag < aligned_size)
			return false;
		tag = (const struct multiboot_tag *)((const uint8_t *)tag + aligned_size);
	}
	return false;
}

static void run_pingpong_test(void)
{
	struct block_device device;
	if (!find_application_disk("pingpong", &device)) {
		kernel_test_marker("PINGPONG", false);
		kernel_test_finish(1);
	}
	struct process_exec_result server;
	if (!process_load_block_device_app(&device, "pingpong", &server)) {
		kernel_test_marker("PINGPONG", false);
		kernel_test_finish(1);
	}

	int32_t endpoint = ipc_endpoint_create_for(server.process);
	char endpoint_text[12];
	if (endpoint < 0 || u32_to_decimal((uint32_t)endpoint, endpoint_text,
	                                   sizeof(endpoint_text)) == 0)
		panic("Failed to create pingpong endpoint\n");
	size_t cpu_count = 0;
	(void)smp_get_cpus(&cpu_count);
	uint8_t client1_cpu = cpu_count > 3 ? 3 : (cpu_count > 1 ? 1 : 0);
	if (!scheduler_set_affinity(server.process, 0))
		panic("Failed to assign pingpong server CPU affinity\n");

	const char *server_argv[] = { "pingpong", "server", endpoint_text, nullptr };
	if (!process_start(server.process, server.entry, 3, server_argv) ||
	    !process_initial_context(server.process, &server.context))
		panic("Failed to start pingpong server\n");

	const char *client0_argv[] = {
		"pingpong", "client", endpoint_text, "20", "0", nullptr
	};
	const char *client1_argv[] = {
		"pingpong", "client", endpoint_text, "20", "1", nullptr
	};
	struct process_exec_result client0;
	struct process_exec_result client1;
	if (!process_load_block_device_app(&device, "pingpong", &client0) ||
	    !process_load_block_device_app(&device, "pingpong", &client1) ||
	    !scheduler_set_affinity(client0.process, 0) ||
	    !scheduler_set_affinity(client1.process, client1_cpu) ||
	    !ipc_grant_process((uint32_t)endpoint, process_pid(client0.process),
	                       JANOS_IPC_RIGHT_SEND) ||
	    !ipc_grant_process((uint32_t)endpoint, process_pid(client1.process),
	                       JANOS_IPC_RIGHT_SEND) ||
	    !process_start(client0.process, client0.entry, 5, client0_argv) ||
	    !process_start(client1.process, client1.entry, 5, client1_argv))
		panic("Failed to start pingpong clients\n");

	kprintf("PINGPONG_START endpoint=%u server=%u client0=%u client1=%u\n",
	         (unsigned)endpoint, (unsigned)process_pid(server.process),
	         (unsigned)process_pid(client0.process),
	         (unsigned)process_pid(client1.process));
	kprintf("PINGPONG_AFFINITY server=0 client0=0 client1=%u\n",
	         (unsigned)client1_cpu);

	__asm__ volatile("sti" ::: "memory", "cc");
	i386_context_enter_user(&server.context);
}

static void run_framebuffer_test(const void *multiboot_info, size_t multiboot_info_size)
{
	struct block_device device;
	if (!find_application_disk("fbserver", &device)) {
		kernel_test_marker("FRAMEBUFFER", false);
		kernel_test_finish(1);
	}

	struct process_exec_result server;
	if (!process_load_block_device_app(&device, "fbserver", &server))
		panic("Failed to load framebuffer server\n");
	int32_t capability = framebuffer_capability_create_from_multiboot(
		multiboot_info, multiboot_info_size, server.process);
	if (capability < 0)
		panic("Failed to create framebuffer capability\n");
	struct janos_framebuffer_info framebuffer;
	if (!framebuffer_capability_grant((uint32_t)capability, server.process,
		&framebuffer))
		panic("Failed to grant framebuffer capability\n");
	void *font_address = nullptr;
	size_t font_size;
	if (!process_map_block_device_file(&device, "janos.psf", server.process,
		VMM_ENTRY_USER_SUPER_BIT, &font_address, &font_size))
		panic("Failed to map PSF2 file\n");

	char endpoint_text[12];
	char framebuffer_address_text[12];
	char framebuffer_size_text[12];
	char pitch_text[12];
	char width_text[12];
	char height_text[12];
	char bpp_text[12];
	char type_text[12];
	char font_address_text[12];
	char font_size_text[12];
	int32_t endpoint_result = ipc_endpoint_create_for(server.process);
	if (endpoint_result < 0 ||
		u32_to_decimal((uint32_t)endpoint_result, endpoint_text,
		sizeof(endpoint_text)) == 0 ||
		u32_to_decimal(framebuffer.address, framebuffer_address_text,
			sizeof(framebuffer_address_text)) == 0 ||
		u32_to_decimal(framebuffer.size, framebuffer_size_text,
			sizeof(framebuffer_size_text)) == 0 ||
		u32_to_decimal(framebuffer.pitch, pitch_text, sizeof(pitch_text)) == 0 ||
		u32_to_decimal(framebuffer.width, width_text, sizeof(width_text)) == 0 ||
		u32_to_decimal(framebuffer.height, height_text, sizeof(height_text)) == 0 ||
		u32_to_decimal(framebuffer.bpp, bpp_text, sizeof(bpp_text)) == 0 ||
		u32_to_decimal(framebuffer.type, type_text, sizeof(type_text)) == 0 ||
		u32_to_decimal((uint32_t)(uintptr_t)font_address, font_address_text,
			sizeof(font_address_text)) == 0 ||
		u32_to_decimal((uint32_t)font_size, font_size_text,
			sizeof(font_size_text)) == 0)
		panic("Failed to format framebuffer arguments\n");
	uint32_t endpoint = (uint32_t)endpoint_result;
	const char *server_argv[] = {
		"fbserver", "server", endpoint_text, framebuffer_address_text,
		framebuffer_size_text, pitch_text, width_text, height_text, bpp_text,
		type_text, font_address_text, font_size_text, "test", nullptr,
	};
	size_t cpu_count = 0;
	(void)smp_get_cpus(&cpu_count);
	uint8_t client_cpu = cpu_count > 3 ? 3 : (cpu_count > 1 ? 1 : 0);
	uint8_t unavailable_cpu = cpu_count > 2 ? 2 : (cpu_count > 1 ? 1 : 0);
	if (!scheduler_set_affinity(server.process, 0))
		panic("Failed to assign framebuffer server CPU affinity\n");
	kprintf("FBTEST_BOOTLOG\n");
	if (!process_start(server.process, server.entry, 13, server_argv) ||
		!process_initial_context(server.process, &server.context))
		panic("Failed to start framebuffer server\n");

	const char *unavailable_argv[] = { "fbclient", "unavailable", nullptr };
	struct process_exec_result unavailable;
	if (!process_load_block_device_app(&device, "fbclient", &unavailable) ||
		!scheduler_set_affinity(unavailable.process, unavailable_cpu))
		panic("Failed to start unavailable framebuffer client\n");
	const char *client_argv[] = { "fbclient", "client", endpoint_text, "test", nullptr };
	struct process_exec_result client;
	if (!process_load_block_device_app(&device, "fbclient", &client) ||
		!scheduler_set_affinity(client.process, client_cpu) ||
		!ipc_grant_process(endpoint, process_pid(client.process), JANOS_IPC_RIGHT_SEND))
		panic("Failed to start framebuffer client\n");
	if (!process_start(unavailable.process, unavailable.entry, 2, unavailable_argv) ||
		!process_start(client.process, client.entry, 4, client_argv))
		panic("Failed to start framebuffer clients\n");
	const fatptr_t *server_pd = process_page_directory(server.process);
	const fatptr_t *client_pd = process_page_directory(client.process);
	bool distinct = server_pd != nullptr && client_pd != nullptr &&
		server_pd->ptr != client_pd->ptr;
	kprintf("FBTEST_START cap=%u endpoint=%u server=%u client=%u unavailable=%u\n",
		(unsigned)capability, (unsigned)endpoint, (unsigned)process_pid(server.process),
		(unsigned)process_pid(client.process), (unsigned)process_pid(unavailable.process));
	kprintf("FBTEST_SPACE server_pd=%x client_pd=%x distinct=%u\n",
		server_pd == nullptr ? 0u : (unsigned)(uintptr_t)server_pd->ptr,
		client_pd == nullptr ? 0u : (unsigned)(uintptr_t)client_pd->ptr,
		(unsigned)distinct);
	if (!distinct)
		panic("Framebuffer server and client share a page directory\n");
	__asm__ volatile("sti" ::: "memory", "cc");
	i386_context_enter_user(&server.context);
}

static bool run_memory_self_test(void)
{
	fatptr_t physical = phy_mem_alloc(PAGE_SIZE, PHY_MEM_ALLOC_HIGH);
	if (physical.ptr == nullptr)
		return false;
	phy_mem_free(physical);

	struct vmm_entry *mapping = vmm_alloc(PAGE_SIZE * 4,
		VMM_ENTRY_PRESENT_BIT | VMM_ENTRY_READ_WRITE_BIT);
	if (mapping == nullptr)
		return false;
	uint8_t *bytes = mapping->ptr;
	bytes[0] = 0x5a;
	bytes[mapping->size - 1] = 0xa5;
	bool valid = mapping->size >= PAGE_SIZE * 4 && bytes[0] == 0x5a &&
		bytes[mapping->size - 1] == 0xa5;
	vmm_free(mapping->ptr);
	return valid;
}

#define SLAB_LIST_SELF_TEST_OBJECTS 2048u
static fatptr_t slab_list_self_test_objects[SLAB_LIST_SELF_TEST_OBJECTS];
static bool slab_list_self_test_freed[SLAB_LIST_SELF_TEST_OBJECTS];

static bool run_slab_list_self_test(void)
{
	slab_cache_t *cache = slab_create("slab-list-test", sizeof(uint32_t),
		_Alignof(uint32_t), nullptr, nullptr);
	if (cache == nullptr)
		return false;

	memset(slab_list_self_test_objects, 0, sizeof(slab_list_self_test_objects));
	memset(slab_list_self_test_freed, 0, sizeof(slab_list_self_test_freed));
	size_t allocated = 0;
	bool valid = true;
	for (; allocated < SLAB_LIST_SELF_TEST_OBJECTS; ++allocated) {
		slab_list_self_test_objects[allocated] = slab_alloc_obj(cache);
		if (slab_list_self_test_objects[allocated].ptr == nullptr) {
			valid = false;
			break;
		}
	}

	if (valid) {
		valid = slab_free_obj(cache, slab_list_self_test_objects[0]);
		slab_list_self_test_freed[0] = valid;
	}
	if (valid) {
		fatptr_t replacement = slab_alloc_obj(cache);
		if (replacement.ptr == nullptr) {
			valid = false;
		} else if (!slab_free_obj(cache, replacement)) {
			valid = false;
		}
	}
	for (size_t i = 1; i < allocated; ++i) {
		if (slab_list_self_test_freed[i])
			continue;
		if (!slab_free_obj(cache, slab_list_self_test_objects[i]))
			valid = false;
		slab_list_self_test_freed[i] = true;
	}
	for (size_t i = 0; i < allocated; ++i) {
		if (slab_list_self_test_freed[i])
			continue;
		(void)slab_free_obj(cache, slab_list_self_test_objects[i]);
	}
	slab_destroy(cache);
	return valid;
}

static bool run_process_self_test(void)
{
	struct process *parent = process_create(nullptr);
	struct process *child = parent == nullptr ? nullptr : process_create(parent);
	if (parent == nullptr || child == nullptr)
		goto fail;
	if (process_parent(child) != parent || process_child_count(parent) != 1 ||
		process_get_state(child) != PROCESS_NEW)
		goto fail;
	const fatptr_t *parent_pd = process_page_directory(parent);
	const fatptr_t *child_pd = process_page_directory(child);
	if (parent_pd == nullptr || child_pd == nullptr || parent_pd->ptr == nullptr ||
		child_pd->ptr == nullptr || parent_pd->ptr == child_pd->ptr ||
		address_space_id(process_address_space(parent)) ==
		address_space_id(process_address_space(child)))
		goto fail;

	struct janos_process_info info;
	if (process_snapshot_pid(process_pid(child), &info) != 0 ||
		info.address_space != address_space_id(process_address_space(child)))
		goto fail;

	void *mapped = nullptr;
	if (address_space_map(process_address_space(child), PAGE_SIZE,
		VMM_ENTRY_READ_WRITE_BIT, &mapped) ||
		address_space_map_at(process_address_space(child), 0xc0000000u, PAGE_SIZE,
			VMM_ENTRY_USER_SUPER_BIT, &mapped) ||
		!address_space_map(process_address_space(child), PAGE_SIZE * 2,
		VMM_ENTRY_USER_SUPER_BIT | VMM_ENTRY_READ_WRITE_BIT, &mapped) ||
		mapped == nullptr || !address_space_validate(process_address_space(child),
			(uintptr_t)mapped + PAGE_SIZE - 16, 32,
			VMM_ENTRY_USER_SUPER_BIT | VMM_ENTRY_READ_WRITE_BIT))
		goto fail;
	uint8_t input[32];
	uint8_t output[32] = { 0 };
	for (size_t i = 0; i < sizeof(input); ++i)
		input[i] = (uint8_t)(i ^ 0x5a);
	if (!address_space_copy_to(process_address_space(child),
		(uintptr_t)mapped + PAGE_SIZE - 16,
		input, sizeof(input)) ||
		!address_space_copy_from(process_address_space(child), output,
		(uintptr_t)mapped + PAGE_SIZE - 16, sizeof(output)) ||
		memcmp(input, output, sizeof(input)) != 0 ||
		!address_space_protect(process_address_space(child), (uintptr_t)mapped,
			PAGE_SIZE * 2, VMM_ENTRY_USER_SUPER_BIT) ||
		!address_space_validate(process_address_space(child), (uintptr_t)mapped,
			PAGE_SIZE * 2, VMM_ENTRY_USER_SUPER_BIT) ||
		address_space_validate(process_address_space(child), (uintptr_t)mapped,
			PAGE_SIZE * 2, VMM_ENTRY_USER_SUPER_BIT | VMM_ENTRY_READ_WRITE_BIT) ||
		!address_space_unmap(process_address_space(child), mapped) ||
		address_space_unmap(process_address_space(child), mapped))
		goto fail;

	fatptr_t borrowed_page = phy_mem_alloc(PAGE_SIZE, PHY_MEM_ALLOC_HIGH);
	if (borrowed_page.ptr == nullptr)
		goto fail;
	void *borrowed = nullptr;
	bool borrowed_ok = address_space_map_borrowed(process_address_space(parent),
		(uintptr_t)borrowed_page.ptr, PAGE_SIZE,
		VMM_ENTRY_USER_SUPER_BIT | VMM_ENTRY_READ_WRITE_BIT, &borrowed);
	if (borrowed_ok)
		borrowed_ok = address_space_unmap(process_address_space(parent), borrowed);
	phy_mem_free(borrowed_page);
	if (!borrowed_ok)
		goto fail;

	process_destroy(child);
	process_destroy(parent);
	return true;

fail:
	process_destroy(child);
	process_destroy(parent);
	return false;
}

static bool run_process_wait_self_test(void)
{
	struct process *parent = process_create(nullptr);
	struct process *child = parent == nullptr ? nullptr : process_create(parent);
	void *status_mapping = nullptr;
	bool child_reaped = false;
	if (parent == nullptr || child == nullptr)
		goto fail;
	if (!address_space_map(process_address_space(parent), PAGE_SIZE,
		VMM_ENTRY_USER_SUPER_BIT | VMM_ENTRY_READ_WRITE_BIT, &status_mapping))
		goto fail;
	process_pid_t pid = process_pid(child);
	if (process_wait_child(parent, pid, (uintptr_t)status_mapping,
		JANOS_PROCESS_WAIT_NOHANG) != 0)
		goto fail;
	process_exit(child, 17);
	if (process_get_state(child) != PROCESS_ZOMBIE || process_exit_status(child) != 17)
		goto fail;
	if (process_wait_child(parent, pid, (uintptr_t)status_mapping,
		JANOS_PROCESS_WAIT_NOHANG) != (int32_t)pid)
		goto fail;
	child = nullptr;
	child_reaped = true;
	int32_t status = 0;
	if (!address_space_copy_from(process_address_space(parent), &status,
		(uintptr_t)status_mapping, sizeof(status)) || status != 17)
		goto fail;
	if (!address_space_unmap(process_address_space(parent), status_mapping))
		goto fail;
	status_mapping = nullptr;
	if (process_find_child(parent, pid) != nullptr || process_child_count(parent) != 0) {
		process_destroy(parent);
		return false;
	}
	process_destroy(parent);
	return true;

fail:
	if (status_mapping != nullptr)
		(void)address_space_unmap(process_address_space(parent), status_mapping);
	if (!child_reaped)
		process_destroy(child);
	process_destroy(parent);
	return false;
}

static int32_t selftest_syscall_handler(syscall_frame *frame, void *context)
{
	uint32_t *calls = context;
	if (frame == nullptr || calls == nullptr)
		return -1;
	++*calls;
	return (int32_t)frame->ebx;
}

static bool run_syscall_self_test(void)
{
	uint32_t calls = 0;
	syscall_init();
	if (!syscall_register(0, selftest_syscall_handler, &calls) ||
		syscall_register(0, selftest_syscall_handler, &calls) ||
		syscall_register(JANOS_SYS_MAX, selftest_syscall_handler, &calls))
		return false;
	syscall_frame frame = { .eax = 0, .ebx = 0x1234 };
	if (syscall_dispatch(&frame) != 0x1234 || frame.eax != 0x1234 || calls != 1)
		return false;
	return syscall_dispatch(nullptr) == -SYSCALL_ENOSYS;
}

static void run_kernel_self_tests(void)
{
	bool memory_ok = run_memory_self_test();
	kernel_test_marker("MEMORY", memory_ok);
	if (!memory_ok)
		kernel_test_finish(1);
	bool slab_ok = run_slab_list_self_test();
	kernel_test_marker("SLAB", slab_ok);
	if (!slab_ok)
		kernel_test_finish(1);
	bool syscall_ok = run_syscall_self_test();
	kernel_test_marker("SYSCALL", syscall_ok);
	if (!syscall_ok)
		kernel_test_finish(1);
	bool process_ok = run_process_self_test() && run_process_wait_self_test();
	kernel_test_marker("PROCESS", process_ok);
	if (!process_ok)
		kernel_test_finish(1);
	kernel_test_marker("BOOT", true);
	kernel_test_finish(0);
}

void kernel_test_boot(const void *multiboot_info, size_t multiboot_info_size)
{
	if (multiboot_cmdline_is(multiboot_info, multiboot_info_size, "selftest")) {
		run_kernel_self_tests();
		return;
	}
	if (multiboot_cmdline_is(multiboot_info, multiboot_info_size, "pingpong")) {
		run_pingpong_test();
		return;
	}
	if (multiboot_cmdline_is(multiboot_info, multiboot_info_size, "framebuffer"))
		run_framebuffer_test(multiboot_info, multiboot_info_size);
	kernel_test_marker("MODE", false);
	kernel_test_finish(1);
}
