#!/usr/bin/env python3
"""Generate reports and dependency analysis from a JanOS trace capture."""

import argparse
import sys
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import trace_decode


def _common(parser):
    parser.add_argument('capture')
    parser.add_argument('--elf', action='append', default=[], metavar='MODULE=PATH')


def main(argv=None):
    parser = argparse.ArgumentParser()
    commands = parser.add_subparsers(dest='command', required=True)

    report = commands.add_parser('report')
    _common(report)
    report.add_argument('--format', choices=('text', 'json'), default='text')

    deadlocks = commands.add_parser('deadlocks')
    _common(deadlocks)

    perfetto = commands.add_parser('perfetto')
    _common(perfetto)
    perfetto.add_argument('--out', required=True)

    args = parser.parse_args(argv)
    try:
        with open(args.capture, 'rb') as stream:
            result = trace_decode.decode(stream.read())
        symbolizer = trace_decode.Symbolizer(args.elf) if args.elf else None
    except (OSError, ValueError) as error:
        print(f'jantrace: {error}', file=sys.stderr)
        return 2

    if args.command == 'deadlocks':
        sys.stdout.write(trace_decode.format_deadlocks(
            trace_decode.analyze_wait_dependencies(result.events)))
    elif args.command == 'perfetto':
        try:
            with open(args.out, 'w', encoding='utf-8') as stream:
                stream.write(trace_decode._format_chrome(result, symbolizer))
        except OSError as error:
            print(f'jantrace: {error}', file=sys.stderr)
            return 2
    elif args.format == 'json':
        sys.stdout.write(trace_decode._format_json(result, symbolizer, True))
    else:
        sys.stdout.write(trace_decode._format_text(result, symbolizer, True))
    return 1 if result.errors else 0


if __name__ == '__main__':
    raise SystemExit(main())
