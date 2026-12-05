#!/usr/bin/env python3
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
"""Draft a new ADR proposing that backlog symbols join the PMIx Standard.

The backlog is every current (not deprecated) public symbol that is
neither in the Standard nor in an open ADR.  Choose from it with
--match (a regular expression searched for in each name) and/or
--release (the OpenPMIx release that introduced the symbol, or
"unreleased").  With neither, the ADR proposes nothing and is just a
skeleton.  Use --list to see what would be chosen without writing
anything.

    docs/standard/new-adr.py "Process and node resource usage" \\
        --match '_(PROC|NODE)_' --release 6.1.0
"""

import argparse
import datetime
import os
import re
import sys

DOCS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(DOCS, '_ext'))
import pmix_headers   # noqa: E402
import pmix_standard  # noqa: E402

ADR_DIR = os.path.join(DOCS, 'standard', 'adr')


def backlog():
    include = os.path.join(DOCS, '..', 'include')
    std = pmix_standard.Standard(DOCS, 'standard/baseline.txt', 'standard/adr')
    current = pmix_headers.public_symbols(include) - pmix_headers.deprecated_symbols(include)
    out = set()
    for name in current:
        st = std.status(name)
        if not st.in_standard and not st.pending_add():
            out.add(name)
    return std, out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('title', help='short title of the decision')
    ap.add_argument('--match', help='regular expression a name must contain')
    ap.add_argument('--release', help='OpenPMIx release (X.Y.Z) that introduced '
                    'the symbols, or "unreleased"')
    ap.add_argument('--list', action='store_true',
                    help='print the chosen symbols; write nothing')
    args = ap.parse_args()

    std, names = backlog()
    if args.match or args.release:
        if args.match:
            rx = re.compile(args.match)
            names = {n for n in names if rx.search(n)}
        if args.release:
            versions = pmix_headers.read_versions(os.path.join(DOCS, 'availability.txt'))
            want = None if args.release == 'unreleased' else args.release.lstrip('v')
            names = {n for n in names if versions.get(n) == want}
    else:
        names = set()
    names = sorted(names, key=str.lower)
    if args.list:
        print('\n'.join(names))
        return

    used = [int(a.number) for a in std.adrs if a.number and a.number.isdigit()]
    number = f'{max(used, default=0) + 1:04d}'
    slug = re.sub(r'[^a-z0-9]+', '-', args.title.lower()).strip('-')[:50]
    path = os.path.join(ADR_DIR, f'{number}-{slug}.rst')

    with open(os.path.join(ADR_DIR, '0000-template.rst')) as fp:
        lines = fp.read().splitlines()
    # drop the template's leading comment, fill in the header
    start = next(i for i, l in enumerate(lines) if l.startswith('ADR-NNNN'))
    lines = lines[start:]
    title = f'ADR-{number}: {args.title}'
    lines[0:2] = [title, '=' * len(title)]
    text = '\n'.join(lines) + '\n'
    adds = ''.join(f'      {n}\n' for n in names)
    text = re.sub(r'   Adds:\n(?:      .*\n)+   Deprecates:\n(?:      .*\n)+',
                  ('   Adds:\n' + adds) if names else '', text)
    text = text.replace('NNNN', number).replace(
        'YYYY-MM-DD', datetime.date.today().isoformat(), 1)
    with open(path, 'x') as fp:
        fp.write(text)
    print(f'{os.path.relpath(path)}: proposes {len(names)} symbols')


if __name__ == '__main__':
    main()
