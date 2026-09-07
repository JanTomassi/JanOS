#include <kernel/waitdep.h>

#include <kernel/trace.h>

#include <stdbool.h>
#include <stddef.h>

static bool initialized;

#ifdef JANOS_DEBUG_STACK
#define WAITDEP_MAX_NODES 128u
#define WAITDEP_MAX_EDGES 256u
#define WAITDEP_NODE_NONE UINT16_MAX

struct waitdep_node {
	bool used;
	enum waitdep_resource_kind kind;
	uint64_t resource;
};

struct waitdep_edge {
	bool used;
	uint16_t from;
	uint16_t to;
};

static struct waitdep_node nodes[WAITDEP_MAX_NODES];
static struct waitdep_edge edges[WAITDEP_MAX_EDGES];
static volatile bool graph_guard;
static uint32_t cycle_id;

static uint32_t irq_save(void)
{
	uint32_t flags;
	__asm__ volatile("pushfl; popl %0; cli" : "=r"(flags) : : "memory", "cc");
	return flags;
}

static void irq_restore(uint32_t flags)
{
	__asm__ volatile("pushl %0; popfl" : : "r"(flags) : "memory", "cc");
}

static uint32_t graph_lock(void)
{
	uint32_t flags = irq_save();
	while (__atomic_test_and_set(&graph_guard, __ATOMIC_ACQUIRE))
		__asm__ volatile("pause" ::: "memory");
	return flags;
}

static void graph_unlock(uint32_t flags)
{
	__atomic_clear(&graph_guard, __ATOMIC_RELEASE);
	irq_restore(flags);
}

static uint16_t node_find(enum waitdep_resource_kind kind, uint64_t resource)
{
	for (uint16_t i = 0; i < WAITDEP_MAX_NODES; ++i)
		if (nodes[i].used && nodes[i].kind == kind && nodes[i].resource == resource)
			return i;
	return WAITDEP_NODE_NONE;
}

static uint16_t node_get(enum waitdep_resource_kind kind, uint64_t resource)
{
	uint16_t existing = node_find(kind, resource);
	if (existing != WAITDEP_NODE_NONE)
		return existing;
	for (uint16_t i = 0; i < WAITDEP_MAX_NODES; ++i) {
		if (nodes[i].used)
			continue;
		nodes[i] = (struct waitdep_node){
			.used = true, .kind = kind, .resource = resource,
		};
		return i;
	}
	return WAITDEP_NODE_NONE;
}

static bool edge_exists(uint16_t from, uint16_t to)
{
	for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i)
		if (edges[i].used && edges[i].from == from && edges[i].to == to)
			return true;
	return false;
}

static bool edge_add(uint16_t from, uint16_t to)
{
	if (from == WAITDEP_NODE_NONE || to == WAITDEP_NODE_NONE ||
		edge_exists(from, to))
		return true;
	for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i) {
		if (edges[i].used)
			continue;
		edges[i] = (struct waitdep_edge){ .used = true, .from = from, .to = to };
		return true;
	}
	return false;
}

static void edge_remove(uint16_t from, uint16_t to)
{
	for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i)
		if (edges[i].used && edges[i].from == from && edges[i].to == to)
			edges[i].used = false;
}

static bool path_exists(uint16_t from, uint16_t to, bool *visited)
{
	if (from == WAITDEP_NODE_NONE || to == WAITDEP_NODE_NONE ||
		from >= WAITDEP_MAX_NODES || to >= WAITDEP_MAX_NODES)
		return false;
	if (from == to)
		return true;
	if (visited[from])
		return false;
	visited[from] = true;
	for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i)
		if (edges[i].used && edges[i].from == from &&
			path_exists(edges[i].to, to, visited))
			return true;
	return false;
}
#endif

void waitdep_init(void)
{
#ifdef JANOS_DEBUG_STACK
	uint32_t flags = graph_lock();
	for (size_t i = 0; i < WAITDEP_MAX_NODES; ++i)
		nodes[i] = (struct waitdep_node){ 0 };
	for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i)
		edges[i] = (struct waitdep_edge){ 0 };
	cycle_id = 0;
	initialized = true;
	graph_unlock(flags);
#else
	initialized = false;
#endif
}

void waitdep_wait(uint32_t pid, enum waitdep_resource_kind kind,
	uint64_t resource, uint32_t owner_pid)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized || pid == 0)
		return;
	uint32_t flags = graph_lock();
	uint16_t process_node = node_get(WAITDEP_PROCESS, pid);
	uint16_t resource_node = node_get(kind, resource);
	uint16_t owner_node = owner_pid == 0 ? WAITDEP_NODE_NONE :
		node_get(WAITDEP_PROCESS, owner_pid);
	bool added = edge_add(process_node, resource_node);
	if (owner_node != WAITDEP_NODE_NONE) {
		for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i)
			if (edges[i].used && edges[i].from == resource_node &&
				edges[i].to < WAITDEP_MAX_NODES &&
				nodes[edges[i].to].kind == WAITDEP_PROCESS)
				edges[i].used = false;
		added = edge_add(resource_node, owner_node) && added;
	}
	bool cycle = false;
	if (added) {
		bool visited[WAITDEP_MAX_NODES] = { 0 };
		cycle = path_exists(resource_node, process_node, visited);
	}
	uint32_t warning = cycle ? ++cycle_id : 0;
	graph_unlock(flags);
	trace_emit(TRACE_WAIT_BEGIN, cycle ? TRACE_FLAG_ERROR : TRACE_FLAG_NONE,
		(struct trace_context){ 0 }, pid, (uint32_t)kind,
		(uint32_t)resource, (uint32_t)(resource >> 32), owner_pid, warning);
	if (cycle)
		trace_emit(TRACE_WAITDEP_CYCLE, TRACE_FLAG_ERROR,
			(struct trace_context){ 0 }, warning, pid, (uint32_t)kind,
			(uint32_t)resource, owner_pid, 0);
#else
	(void)pid;
	(void)kind;
	(void)resource;
	(void)owner_pid;
#endif
}

bool waitdep_wait_end(uint32_t pid, enum waitdep_resource_kind kind,
	uint64_t resource)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized || pid == 0)
		return false;
	uint32_t flags = graph_lock();
	uint16_t process_node = node_find(WAITDEP_PROCESS, pid);
	uint16_t resource_node = node_find(kind, resource);
	bool removed = edge_exists(process_node, resource_node);
	if (removed)
		edge_remove(process_node, resource_node);
	graph_unlock(flags);
	if (removed)
		trace_emit(TRACE_WAIT_END, TRACE_FLAG_NONE, (struct trace_context){ 0 },
			pid, (uint32_t)kind, (uint32_t)resource,
			(uint32_t)(resource >> 32), 0, 0);
	return removed;
#else
	(void)pid;
	(void)kind;
	(void)resource;
	return false;
#endif
}

void waitdep_set_owner(enum waitdep_resource_kind kind, uint64_t resource,
	uint32_t owner_pid)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized)
		return;
	uint32_t flags = graph_lock();
	uint16_t resource_node = node_get(kind, resource);
	for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i)
		if (edges[i].used && edges[i].from == resource_node &&
			edges[i].to < WAITDEP_MAX_NODES &&
			nodes[edges[i].to].kind == WAITDEP_PROCESS)
			edges[i].used = false;
	if (owner_pid != 0)
		(void)edge_add(resource_node, node_get(WAITDEP_PROCESS, owner_pid));
	graph_unlock(flags);
#else
	(void)kind;
	(void)resource;
	(void)owner_pid;
#endif
}

void waitdep_release(enum waitdep_resource_kind kind, uint64_t resource)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized)
		return;
	uint32_t flags = graph_lock();
	uint16_t resource_node = node_find(kind, resource);
	if (resource_node != WAITDEP_NODE_NONE) {
		for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i)
			if (edges[i].used && edges[i].from == resource_node)
				edges[i].used = false;
	}
	graph_unlock(flags);
#else
	(void)kind;
	(void)resource;
#endif
}

void waitdep_remove_process(uint32_t pid)
{
#ifdef JANOS_DEBUG_STACK
	if (!initialized || pid == 0)
		return;
	uint32_t flags = graph_lock();
	uint16_t process_node = node_find(WAITDEP_PROCESS, pid);
	if (process_node != WAITDEP_NODE_NONE) {
		for (size_t i = 0; i < WAITDEP_MAX_EDGES; ++i)
			if (edges[i].used && (edges[i].from == process_node ||
				edges[i].to == process_node))
				edges[i].used = false;
		nodes[process_node].used = false;
	}
	graph_unlock(flags);
#else
	(void)pid;
#endif
}
