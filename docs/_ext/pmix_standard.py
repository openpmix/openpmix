# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# Which parts of the API are in the PMIx Standard.
#
# The PMIx Standard is the part of this documentation that the PMIx
# committee has voted on.  Two sources say what that is:
#
#   docs/standard/baseline.txt
#       Everything in the last Standard published from the old LaTeX
#       document (v5.0), with the Standard version that introduced it.
#       Generated once; never edited.
#
#   docs/standard/adr/NNNN-*.rst
#       One Architecture Decision Record per proposal put to the
#       committee.  Each carries a status and the symbols it adds to,
#       or deprecates in, the Standard:
#
#           .. pmix:adr:: 0002
#              :status: ready-for-vote
#              :proposed: 2026-12-03
#
#              Adds:
#                 PMIx_Foo
#                 PMIX_FOO_ATTR
#              Deprecates:
#                 PMIX_OLD_MACRO
#
#       When the committee accepts it, the status becomes "accepted"
#       and ":standard: 6.0" records the Standard version it went into.
#
# This module has no Sphinx dependency: the "pmix" Sphinx domain, the
# standalone Standard build (conf.py) and docs/standard/new-adr.py all
# use it.

import glob
import os
import re

STATUSES = ('proposed', 'ready-for-vote', 'accepted',
            'rejected', 'withdrawn', 'superseded')
OPEN = ('proposed', 'ready-for-vote')       # still before the committee
ACTIONS = {'adds': 'adds', 'deprecates': 'deprecates'}

ADR_RE = re.compile(r'^\.\.\s+pmix:adr::\s*(\S+)\s*$')
OPTION_RE = re.compile(r'^\s+:([\w-]+):\s*(.*?)\s*$')
TITLE_UNDERLINE_RE = re.compile(r'^([=\-~^"#*+])\1{3,}\s*$')
AVAIL_RE = re.compile(r'^\.\.\s+pmix:availability::\s*$')


def std_version_key(ver):
    return tuple(int(p) if p.isdigit() else 0 for p in str(ver).lstrip('v').split('.'))


class ADR:
    """One decision record, as parsed from its file."""

    def __init__(self, path, docname):
        self.path = path
        self.docname = docname          # e.g. standard/adr/0002-foo
        self.number = None
        self.title = None
        self.options = {}
        self.adds = []
        self.deprecates = []
        self.errors = []

    @property
    def status(self):
        return self.options.get('status')

    @property
    def standard(self):
        return self.options.get('standard')

    @property
    def label(self):
        return f'ADR-{self.number}'

    def is_open(self):
        return self.status in OPEN


def parse_adr_lines(lines):
    """(number, options, adds, deprecates, errors) from the lines of a
    pmix:adr directive and its content - the directive line first."""
    m = ADR_RE.match(lines[0])
    number = m.group(1) if m else None
    options, adds, deprecates, errors = {}, [], [], []
    target = None
    for line in lines[1:]:
        if not line.strip():
            continue
        o = OPTION_RE.match(line)
        if o and not adds and not deprecates and target is None:
            options[o.group(1)] = o.group(2)
            continue
        word = line.strip()
        if word.endswith(':') and word[:-1].lower() in ACTIONS:
            target = adds if word[:-1].lower() == 'adds' else deprecates
            continue
        if target is None or len(word.split()) != 1:
            errors.append(f'unexpected line in pmix:adr: {word!r} (want '
                          '"Adds:" or "Deprecates:" followed by one name per line)')
            continue
        target.append(word)
    status = options.get('status')
    if status not in STATUSES:
        errors.append(f'pmix:adr status {status!r} is not one of {", ".join(STATUSES)}')
    if status == 'accepted' and not options.get('standard'):
        errors.append('an accepted ADR needs ":standard:" - the Standard version '
                      'it went into')
    return number, options, adds, deprecates, errors


def read_adr(path, docname):
    adr = ADR(path, docname)
    with open(path) as fp:
        lines = fp.read().splitlines()
    for i, line in enumerate(lines):
        if adr.title is None and i + 1 < len(lines) and line.strip() \
                and TITLE_UNDERLINE_RE.match(lines[i + 1]) and not line.startswith('..'):
            adr.title = line.strip()
        if ADR_RE.match(line):
            block = [line]
            for more in lines[i + 1:]:
                if more.strip() and not more[0].isspace():
                    break
                block.append(more)
            (adr.number, adr.options, adr.adds, adr.deprecates,
             adr.errors) = parse_adr_lines(block)
            break
    else:
        adr.errors.append('no ".. pmix:adr::" directive')
    return adr


def read_adrs(srcdir, adr_dir):
    """Every ADR, by number.  Files starting with 0000 are templates."""
    adrs = []
    for path in sorted(glob.glob(os.path.join(srcdir, adr_dir, '[0-9]*.rst'))):
        if os.path.basename(path).startswith('0000'):
            continue
        docname = os.path.relpath(path, srcdir)[:-4].replace(os.sep, '/')
        adrs.append(read_adr(path, docname))
    return adrs


def read_baseline(path):
    """{name: (version, deprecated)} from baseline.txt."""
    base = {}
    if os.path.exists(path):
        with open(path) as fp:
            for line in fp:
                parts = line.split('#', 1)[0].split()
                if len(parts) >= 2:
                    base[parts[0]] = (parts[1], 'deprecated' in parts[2:])
    return base


class Status:
    """Where one symbol stands with respect to the Standard."""

    def __init__(self):
        self.version = None         # Standard version it is in
        self.added_by = None        # accepted ADR that added it
        self.deprecated = None      # Standard version that deprecated it ('' if unknown)
        self.deprecated_by = None
        self.pending = []           # [(ADR, 'adds' | 'deprecates')] still open

    @property
    def in_standard(self):
        return self.version is not None

    def pending_add(self):
        return next((a for a, act in self.pending if act == 'adds'), None)

    def pending_deprecation(self):
        return next((a for a, act in self.pending if act == 'deprecates'), None)

    def ready(self, draft=False):
        """In the Standard - or, for a draft, ready for vote to be."""
        if self.in_standard:
            return True
        adr = self.pending_add()
        return draft and adr is not None and adr.status == 'ready-for-vote'


class Standard:

    def __init__(self, srcdir, baseline, adr_dir):
        self.baseline_path = os.path.join(srcdir, baseline)
        self.baseline = read_baseline(self.baseline_path)
        self.adrs = read_adrs(srcdir, adr_dir)
        self.problems = []          # (path, message)
        self._status = {}
        for name, (ver, dep) in self.baseline.items():
            s = self._get(name)
            s.version = ver
            if dep:
                s.deprecated = ''
        numbers = {}
        for adr in self.adrs:
            for e in adr.errors:
                self.problems.append((adr.path, e))
            if adr.number in numbers:
                self.problems.append((adr.path, f'{adr.label} is also {numbers[adr.number]}'))
            numbers[adr.number] = adr.path
        # accepted ADRs, in Standard order, then the open ones
        accepted = sorted((a for a in self.adrs if a.status == 'accepted' and a.standard),
                          key=lambda a: (std_version_key(a.standard), a.number))
        for adr in accepted:
            for name in adr.adds:
                s = self._get(name)
                if s.in_standard:
                    self.problems.append((adr.path, f'{adr.label} adds {name}, which '
                                          f'is already in the Standard v{s.version}'))
                    continue
                s.version, s.added_by = adr.standard, adr
            for name in adr.deprecates:
                s = self._get(name)
                if not s.in_standard:
                    self.problems.append((adr.path, f'{adr.label} deprecates {name}, '
                                          'which is not in the Standard'))
                s.deprecated, s.deprecated_by = adr.standard, adr
        for adr in (a for a in self.adrs if a.is_open()):
            for name in adr.adds:
                s = self._get(name)
                if s.in_standard:
                    self.problems.append((adr.path, f'{adr.label} adds {name}, which '
                                          f'is already in the Standard v{s.version}'))
                elif s.pending_add():
                    self.problems.append((adr.path, f'{name} is also proposed by '
                                          f'{s.pending_add().label}'))
                else:
                    s.pending.append((adr, 'adds'))
            for name in adr.deprecates:
                s = self._get(name)
                if not s.in_standard and not s.pending_add():
                    self.problems.append((adr.path, f'{adr.label} deprecates {name}, '
                                          'which is not in the Standard'))
                s.pending.append((adr, 'deprecates'))

    def _get(self, name):
        return self._status.setdefault(name, Status())

    def status(self, name):
        return self._status.get(name) or Status()

    def files(self):
        return [self.baseline_path] + [a.path for a in self.adrs]

    def adr(self, number):
        return next((a for a in self.adrs if a.number == number), None)

    def versions(self):
        """Every Standard version, oldest first."""
        vers = {v for v, _ in self.baseline.values()}
        vers |= {a.standard for a in self.adrs if a.status == 'accepted' and a.standard}
        return sorted(vers, key=std_version_key)


def page_symbols(path):
    """The names listed in a page's pmix:availability directive."""
    names = []
    with open(path) as fp:
        lines = fp.read().splitlines()
    for i, line in enumerate(lines):
        if AVAIL_RE.match(line):
            for more in lines[i + 1:]:
                if more.strip() and not more[0].isspace():
                    break
                names.extend(more.split())
    return names
