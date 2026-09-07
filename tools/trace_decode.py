#!/usr/bin/env python3
"""Decode JanOS framed trace and crash records from a serial capture."""

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
from dataclasses import dataclass


TRACE_STREAM_MAGIC = 0x4352544A
TRACE_STREAM_CHUNK_MAGIC = 0x304E5043
CRASH_DUMP_MAGIC = 0x5343524A

STREAM_HEADER = struct.Struct('<IHHHHIII')
CHUNK_HEADER = struct.Struct('<IHHIIII')
EVENT = struct.Struct('<QI HBBIIQII6I'.replace(' ', ''))
CRASH = struct.Struct('<IHH9I19I')


EVENT_NAMES = {
    0x0001: 'BOOT_PHASE',
    0x0002: 'CPU_ONLINE',
    0x0003: 'IRQ_ENTER',
    0x0004: 'IRQ_EXIT',
    0x0005: 'IPI_SEND',
    0x0006: 'IPI_RECEIVE',
    0x0007: 'EXCEPTION',
    0x0008: 'PANIC',
    0x0009: 'CRASH_DUMP_BEGIN',
    0x000A: 'CRASH_DUMP_END',
    0x0100: 'SYSCALL_ENTER',
    0x0101: 'SYSCALL_EXIT',
    0x0102: 'SYSCALL_BLOCK',
    0x0103: 'USER_COPY_FAIL',
    0x0200: 'PROCESS_CREATE',
    0x0201: 'PROCESS_START',
    0x0202: 'PROCESS_STATE',
    0x0203: 'THREAD_RUN',
    0x0204: 'THREAD_BLOCK',
    0x0205: 'THREAD_WAKE',
    0x0206: 'THREAD_YIELD',
    0x0207: 'THREAD_PREEMPT',
    0x0208: 'CONTEXT_SWITCH',
    0x0209: 'THREAD_EXIT',
    0x020A: 'IDLE_ENTER',
    0x020B: 'IDLE_EXIT',
    0x0300: 'IPC_ENDPOINT_CREATE',
    0x0301: 'IPC_ENDPOINT_CLOSE',
    0x0302: 'IPC_CAPABILITY_GRANT',
    0x0303: 'IPC_CAPABILITY_REVOKE',
    0x0304: 'IPC_SEND_ATTEMPT',
    0x0305: 'IPC_QUEUED',
    0x0306: 'IPC_RECEIVE',
    0x0307: 'IPC_REPLY_ATTEMPT',
    0x0308: 'IPC_REPLY_DELIVERED',
    0x0309: 'IPC_CANCEL',
    0x030A: 'IPC_TIMEOUT',
    0x030B: 'IPC_BLOCK',
    0x030C: 'IPC_WAKE',
    0x030D: 'IPC_REJECT',
    0x030E: 'IPC_QUEUE_FULL',
    0x0400: 'LOCK_ATTEMPT',
    0x0401: 'LOCK_CONTENDED',
    0x0402: 'LOCK_ACQUIRED',
    0x0403: 'LOCK_RELEASE',
    0x0404: 'LOCK_ORDER',
    0x0405: 'LOCKDEP_CYCLE',
    0x0406: 'WAIT_BEGIN',
    0x0407: 'WAIT_END',
    0x0408: 'WAITDEP_CYCLE',
    0x0500: 'ALLOC',
    0x0501: 'FREE',
    0x0502: 'ALLOC_REJECT',
    0x0503: 'REDZONE_FAILURE',
    0x0504: 'DOUBLE_FREE',
    0x0505: 'QUARANTINE',
    0x0600: 'MAP',
    0x0601: 'UNMAP',
    0x0602: 'CR3_SWITCH',
    0x0603: 'PAGE_FAULT',
    0x0604: 'GUARD_FAULT',
    0x0700: 'FUNCTION_ENTER',
    0x0701: 'FUNCTION_EXIT',
    0x0800: 'SCHEDULE_POINT',
    0x0801: 'REPLAY_METADATA',
}

CALLSITE_ARGUMENTS = {
    0x0400: 2,
    0x0401: 2,
    0x0402: 3,
    0x0403: 3,
    0x0404: 2,
    0x0500: 4,
    0x0501: 4,
}

WAITDEP_RESOURCE_NAMES = {
    1: 'lock',
    2: 'ipc-request',
    3: 'endpoint',
    4: 'endpoint-queue',
    5: 'process',
}

FRAME_FIELDS = (
    'vector', 'gs', 'fs', 'es', 'ds', 'edi', 'esi', 'ebp', 'pusha_esp',
    'ebx', 'edx', 'ecx', 'eax', 'error_code', 'eip', 'cs', 'eflags',
    'useresp', 'ss',
)


@dataclass(frozen=True)
class TraceEvent:
    timestamp: int
    sequence: int
    event: int
    cpu: int
    flags: int
    pid: int
    tid: int
    trace_id: int
    span_id: int
    parent_span_id: int
    args: tuple

    @property
    def name(self):
        return EVENT_NAMES.get(self.event, f'UNKNOWN_0x{self.event:04x}')


@dataclass(frozen=True)
class CrashRecord:
    reason: int
    cpu: int
    pid: int
    vector: int
    cr2: int
    cr3: int
    source_line: int
    source_file: int
    source_function: int
    frame: dict


@dataclass
class DecodeResult:
    events: list
    crashes: list
    headers: list
    chunks: list
    errors: list


class Symbolizer:
    """Resolve target addresses without making the target depend on symbols."""

    def __init__(self, specs=()):
        self.modules = {}
        for spec in specs:
            if '=' not in spec:
                raise ValueError(f'ELF mapping must be MODULE=PATH: {spec}')
            module, path = spec.split('=', 1)
            if not module or not path:
                raise ValueError(f'ELF mapping must be MODULE=PATH: {spec}')
            self.modules[module] = path
        self.cache = {}
        requested = os.environ.get('JANOS_ADDR2LINE')
        candidates = [requested] if requested else []
        candidates += ['i686-elf-addr2line', 'addr2line']
        self.tool = next((shutil.which(candidate) for candidate in candidates
                          if candidate and shutil.which(candidate)), None)

    def _path_for(self, module):
        path = self.modules.get(module)
        if path is None and module == 'kernel':
            path = self.modules.get('kernel')
            if path is None and len(self.modules) == 1:
                path = next(iter(self.modules.values()))
        return path

    def symbolize(self, module, address):
        if not address:
            return None
        path = self._path_for(module)
        if path is None or self.tool is None:
            return f'{module}+0x{address:x}'
        key = (module, path, address)
        if key in self.cache:
            return self.cache[key]
        try:
            completed = subprocess.run(
                [self.tool, '-e', path, '-f', '-C', f'0x{address:x}'],
                check=False, capture_output=True, text=True, timeout=2,
            )
        except (OSError, subprocess.TimeoutExpired):
            result = f'{module}+0x{address:x}'
        else:
            lines = [line.strip() for line in completed.stdout.splitlines()
                     if line.strip()]
            if len(lines) >= 2 and lines[0] != '??':
                result = f'{module}!{lines[0]} at {lines[1]}'
            else:
                result = f'{module}+0x{address:x}'
        self.cache[key] = result
        return result


def _read_event(raw):
    values = EVENT.unpack(raw)
    return TraceEvent(
        timestamp=values[0], sequence=values[1], event=values[2],
        cpu=values[3], flags=values[4], pid=values[5], tid=values[6],
        trace_id=values[7], span_id=values[8], parent_span_id=values[9],
        args=tuple(values[10:]),
    )


def _read_crash(raw):
    values = CRASH.unpack(raw)
    frame = dict(zip(FRAME_FIELDS, values[12:]))
    return CrashRecord(
        reason=values[3], cpu=values[4], pid=values[5], vector=values[6],
        cr2=values[7], cr3=values[8], source_line=values[9],
        source_file=values[10], source_function=values[11], frame=frame,
    )


def _parse_crash(data, offset, result):
    if len(data) - offset < CRASH.size:
        result.errors.append(f'truncated crash record at byte {offset}')
        return len(data)
    values = CRASH.unpack_from(data, offset)
    if values[1] != 1 or values[2] != CRASH.size:
        result.errors.append(f'invalid crash record at byte {offset}')
        return offset + 4
    result.crashes.append(_read_crash(data[offset:offset + CRASH.size]))
    return offset + CRASH.size


def _parse_trace(data, offset, result):
    if len(data) - offset < STREAM_HEADER.size:
        result.errors.append(f'truncated trace header at byte {offset}')
        return len(data)
    magic, version, header_size, event_size, cpu_count, capacity, boot_id, flags = \
        STREAM_HEADER.unpack_from(data, offset)
    if magic != TRACE_STREAM_MAGIC or header_size < STREAM_HEADER.size:
        result.errors.append(f'invalid trace header at byte {offset}')
        return offset + 4
    if event_size != EVENT.size:
        result.errors.append(f'unsupported event size {event_size} at byte {offset}')
        return offset + header_size
    header_end = offset + header_size
    if header_end > len(data):
        result.errors.append(f'truncated trace header at byte {offset}')
        return len(data)
    result.headers.append({
        'version': version, 'header_size': header_size, 'event_size': event_size,
        'cpu_count': cpu_count, 'capacity': capacity, 'boot_id': boot_id,
        'flags': flags,
    })
    cursor = header_end
    while cursor + CHUNK_HEADER.size <= len(data):
        if struct.unpack_from('<I', data, cursor)[0] != TRACE_STREAM_CHUNK_MAGIC:
            break
        chunk_values = CHUNK_HEADER.unpack_from(data, cursor)
        _, chunk_header_size, cpu, first_sequence, event_count, dropped, payload_size = chunk_values
        if chunk_header_size < CHUNK_HEADER.size:
            result.errors.append(f'invalid chunk header at byte {cursor}')
            return cursor + 4
        payload_start = cursor + chunk_header_size
        payload_end = payload_start + payload_size
        if payload_end > len(data) or payload_size != event_count * event_size:
            result.errors.append(f'truncated or invalid chunk at byte {cursor}')
            return len(data)
        result.chunks.append({
            'cpu': cpu, 'first_sequence': first_sequence,
            'event_count': event_count, 'dropped': dropped,
        })
        for index in range(event_count):
            raw = data[payload_start + index * event_size:
                       payload_start + (index + 1) * event_size]
            event = _read_event(raw)
            expected = first_sequence + index
            if event.sequence != (expected & 0xFFFFFFFF):
                result.errors.append(
                    f'CPU {cpu} sequence mismatch: expected {expected & 0xFFFFFFFF}, '
                    f'got {event.sequence}')
            result.events.append(event)
        cursor = payload_end
    return cursor


def decode(data):
    """Decode all valid framed records found in a possibly mixed serial log."""
    result = DecodeResult(events=[], crashes=[], headers=[], chunks=[], errors=[])
    markers = {
        struct.pack('<I', CRASH_DUMP_MAGIC): _parse_crash,
        struct.pack('<I', TRACE_STREAM_MAGIC): _parse_trace,
    }
    cursor = 0
    while cursor < len(data):
        candidates = [
            (data.find(marker, cursor), parser)
            for marker, parser in markers.items()
            if data.find(marker, cursor) >= 0
        ]
        if not candidates:
            break
        offset, parser = min(candidates, key=lambda item: item[0])
        next_cursor = parser(data, offset, result)
        cursor = max(next_cursor, offset + 4)
    return result


def event_dict(event, symbolizer=None):
    result = {
        'timestamp': event.timestamp, 'sequence': event.sequence,
        'event': event.event, 'name': event.name, 'cpu': event.cpu,
        'flags': event.flags, 'pid': event.pid, 'tid': event.tid,
        'trace_id': event.trace_id, 'span_id': event.span_id,
        'parent_span_id': event.parent_span_id, 'args': list(event.args),
    }
    if symbolizer is not None:
        argument = CALLSITE_ARGUMENTS.get(event.event)
        if argument is not None and event.args[argument]:
            result['symbol'] = symbolizer.symbolize('kernel', event.args[argument])
    return result


def crash_dict(crash, symbolizer=None):
    result = {
        'reason': crash.reason, 'cpu': crash.cpu, 'pid': crash.pid,
        'vector': crash.vector, 'cr2': crash.cr2, 'cr3': crash.cr3,
        'source_line': crash.source_line, 'source_file': crash.source_file,
        'source_function': crash.source_function, 'frame': crash.frame,
    }
    if symbolizer is not None and crash.frame.get('eip'):
        result['eip_symbol'] = symbolizer.symbolize('kernel', crash.frame['eip'])
    return result


def _format_event(event, symbolizer=None):
    args = ','.join(f'0x{value:x}' for value in event.args)
    line = (f'cpu={event.cpu} seq={event.sequence} tsc={event.timestamp} '
            f'{event.name} pid={event.pid} span={event.span_id} '
            f'parent={event.parent_span_id} args=[{args}]')
    argument = CALLSITE_ARGUMENTS.get(event.event)
    if symbolizer is not None and argument is not None and event.args[argument]:
        line += f' site={symbolizer.symbolize("kernel", event.args[argument])}'
    return line


def _resource_node(kind, resource):
    return ('resource', kind, resource)


def _node_label(node):
    if node[0] == 'pid':
        return f'pid={node[1]}'
    kind = WAITDEP_RESOURCE_NAMES.get(node[1], f'kind-{node[1]}')
    return f'{kind}=0x{node[2]:x}'


def _find_cycles(graph):
    cycles = {}

    def canonical(path):
        rotations = [path[index:] + path[:index]
                     for index in range(len(path))]
        return min(tuple(_node_label(node) for node in rotation)
                   for rotation in rotations)

    def visit(start, node, path):
        if len(path) > 16:
            return
        for following in sorted(graph.get(node, ()), key=_node_label):
            if following == start and len(path) > 1:
                key = canonical(path)
                cycles[key] = path[:]
            elif following not in path:
                visit(start, following, path + [following])

    for node in sorted(graph, key=_node_label):
        visit(node, node, [node])
    return list(cycles.values())


def analyze_wait_dependencies(events):
    """Reconstruct the bounded wait-for graph from trace events."""
    waits = {}
    owners = {}
    explicit = []

    def remove_process(pid):
        for key in list(waits):
            if key[0] == pid:
                del waits[key]
        for resource in list(owners):
            if owners[resource] == pid:
                del owners[resource]

    for event in sorted(events, key=lambda item: (item.timestamp, item.cpu,
                                                   item.sequence)):
        args = event.args
        if event.event == 0x0406 and len(args) >= 5:
            pid = args[0]
            resource = _resource_node(args[1], (args[3] << 32) | args[2])
            waits[(pid, resource)] = event
            if args[4]:
                owners[resource] = args[4]
        elif event.event == 0x0407 and len(args) >= 4:
            resource = _resource_node(args[1], (args[3] << 32) | args[2])
            waits.pop((args[0], resource), None)
        elif event.event == 0x0402 and args[0]:
            resource = _resource_node(1, args[0])
            owners[resource] = event.pid
            waits.pop((event.pid, resource), None)
        elif event.event == 0x0403 and args[0]:
            owners.pop(_resource_node(1, args[0]), None)
        elif event.event == 0x0300 and args[0]:
            owners[_resource_node(3, args[0])] = args[1]
        elif event.event == 0x0301 and args[0]:
            owners.pop(_resource_node(3, args[0]), None)
        elif event.event == 0x0209:
            remove_process(event.args[0] if event.args[0] else event.pid)
        elif event.event == 0x0202 and len(args) >= 3 and args[2] >= 4:
            remove_process(args[0])
        elif event.event in (0x0405, 0x0408):
            explicit.append(event)

    graph = {}

    def add_edge(source, target):
        graph.setdefault(source, set()).add(target)

    for (pid, resource), _event in waits.items():
        process = ('pid', pid)
        add_edge(process, resource)
        owner = owners.get(resource)
        if owner and owner != pid:
            add_edge(resource, ('pid', owner))

    return {
        'cycles': _find_cycles(graph),
        'explicit': explicit,
        'active_waits': waits,
    }


def format_deadlocks(analysis):
    lines = ['WAIT-FOR ANALYSIS']
    cycles = analysis['cycles']
    explicit = analysis['explicit']
    if not cycles and not explicit:
        lines.append('cycles=0')
    for cycle in cycles:
        lines.append('cycle ' + ' -> '.join(_node_label(node) for node in cycle))
    for event in explicit:
        values = ','.join(f'0x{value:x}' for value in event.args)
        lines.append(f'explicit={event.name} cpu={event.cpu} seq={event.sequence} '
                     f'args=[{values}]')
    if analysis['active_waits']:
        lines.append(f'active_waits={len(analysis["active_waits"])}')
    return '\n'.join(lines) + '\n'


def _format_text(result, symbolizer=None, include_deadlocks=False):
    lines = []
    for header in result.headers:
        lines.append('trace ' + ' '.join(f'{key}={value}'
                                        for key, value in header.items()))
    lines.extend(_format_event(event, symbolizer) for event in result.events)
    for crash in result.crashes:
        decoded = crash_dict(crash, symbolizer)
        lines.append('crash ' + ' '.join(
            f'{key}={value}' for key, value in decoded.items()
            if key != 'frame'))
        lines.append('crash-frame ' + ' '.join(
            f'{key}=0x{value:x}' for key, value in crash.frame.items()))
    dropped = sum(chunk['dropped'] for chunk in result.chunks)
    lines.append(f'summary events={len(result.events)} crashes={len(result.crashes)} '
                 f'dropped={dropped} errors={len(result.errors)}')
    lines.extend('error ' + error for error in result.errors)
    if include_deadlocks:
        lines.append(format_deadlocks(analyze_wait_dependencies(result.events)).rstrip())
    return '\n'.join(lines) + '\n'


def _format_json(result, symbolizer=None, include_deadlocks=False):
    document = {
        'headers': result.headers,
        'chunks': result.chunks,
        'events': [event_dict(event, symbolizer) for event in result.events],
        'crashes': [crash_dict(crash, symbolizer) for crash in result.crashes],
        'errors': result.errors,
    }
    if include_deadlocks:
        analysis = analyze_wait_dependencies(result.events)
        document['deadlocks'] = {
            'cycles': [[_node_label(node) for node in cycle]
                       for cycle in analysis['cycles']],
            'explicit': [event_dict(event, symbolizer)
                         for event in analysis['explicit']],
            'active_waits': len(analysis['active_waits']),
        }
    return json.dumps(document, indent=2, sort_keys=True) + '\n'


def _format_chrome(result, symbolizer=None):
    trace_events = []
    for event in result.events:
        args = {'cpu': event.cpu, 'sequence': event.sequence,
                'flags': event.flags, 'values': list(event.args),
                'trace_id': event.trace_id, 'span_id': event.span_id,
                'parent_span_id': event.parent_span_id}
        argument = CALLSITE_ARGUMENTS.get(event.event)
        if symbolizer is not None and argument is not None and event.args[argument]:
            args['symbol'] = symbolizer.symbolize('kernel', event.args[argument])
        trace_events.append({
            'name': event.name, 'cat': 'janos', 'ph': 'i', 's': 't',
            'ts': event.timestamp, 'pid': event.pid, 'tid': event.tid,
            'args': args,
        })
    return json.dumps({'traceEvents': trace_events}, indent=2) + '\n'


def main(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument('capture')
    parser.add_argument('--format', choices=('text', 'json', 'chrome'), default='text')
    parser.add_argument('--elf', action='append', default=[], metavar='MODULE=PATH')
    parser.add_argument('--deadlocks', action='store_true')
    args = parser.parse_args(argv)
    try:
        with open(args.capture, 'rb') as stream:
            result = decode(stream.read())
    except OSError as error:
        print(f'trace-decode: {error}', file=sys.stderr)
        return 2
    try:
        symbolizer = Symbolizer(args.elf) if args.elf else None
    except ValueError as error:
        print(f'trace-decode: {error}', file=sys.stderr)
        return 2
    if args.format == 'json':
        output = _format_json(result, symbolizer, args.deadlocks)
    elif args.format == 'chrome':
        output = _format_chrome(result, symbolizer)
    else:
        output = _format_text(result, symbolizer, args.deadlocks)
    sys.stdout.write(output)
    return 1 if result.errors else 0


if __name__ == '__main__':
    raise SystemExit(main())
