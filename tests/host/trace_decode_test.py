#!/usr/bin/env python3
"""Tests for the versioned JanOS trace/crash stream decoder."""

import importlib.util
import struct
from pathlib import Path


ROOT = Path(__file__).parents[2]
SPEC = importlib.util.spec_from_file_location(
    'janos_trace_decode', ROOT / 'tools' / 'trace_decode.py')
DECODER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DECODER)


def main():
    header = DECODER.STREAM_HEADER.pack(
        DECODER.TRACE_STREAM_MAGIC, 1, DECODER.STREAM_HEADER.size,
        DECODER.EVENT.size, 1, 8, 123, 0xff)
    event = DECODER.EVENT.pack(
        99, 7, 0xdead, 0, 4, 12, 12, 0x100000002, 3, 2,
        1, 2, 3, 4, 5, 6)
    chunk = DECODER.CHUNK_HEADER.pack(
        DECODER.TRACE_STREAM_CHUNK_MAGIC, DECODER.CHUNK_HEADER.size,
        0, 7, 1, 2, len(event)) + event
    next_event = DECODER.EVENT.pack(
        100, 0, 0xbeef, 0, 0, 12, 12, 0x100000002, 4, 3,
        6, 5, 4, 3, 2, 1)
    next_chunk = DECODER.CHUNK_HEADER.pack(
        DECODER.TRACE_STREAM_CHUNK_MAGIC, DECODER.CHUNK_HEADER.size,
        0, 0, 1, 0, len(next_event)) + next_event
    frame = tuple(range(1, 20))
    crash = DECODER.CRASH.pack(
        DECODER.CRASH_DUMP_MAGIC, 1, DECODER.CRASH.size,
        2, 0, 12, 14, 0xdeadbeef, 0xcafebabe, 17, 0x1000, 0x2000,
        *frame)

    result = DECODER.decode(
        b'boot text\n' + crash + header + chunk + header + next_chunk + b'trailer')
    assert len(result.crashes) == 1
    assert result.crashes[0].frame['eip'] == 15
    assert len(result.headers) == 2
    assert len(result.events) == 2
    assert result.events[0].name == 'UNKNOWN_0xdead'
    assert result.events[0].args == (1, 2, 3, 4, 5, 6)
    assert result.events[1].sequence == 0
    assert sum(chunk['dropped'] for chunk in result.chunks) == 2
    assert not result.errors

    wait_events = [
        DECODER.TraceEvent(1, 0, 0x0406, 0, 0, 0, 0, 0, 0, 0,
                           (1, 1, 0x10, 0, 2, 0)),
        DECODER.TraceEvent(2, 0, 0x0406, 0, 0, 0, 0, 0, 0, 0,
                           (2, 1, 0x20, 0, 1, 0)),
    ]
    analysis = DECODER.analyze_wait_dependencies(wait_events)
    assert analysis['cycles']

    malformed = DECODER.decode(header + chunk[:-1])
    assert malformed.errors
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
