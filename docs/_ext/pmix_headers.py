# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# What the public PMIx headers define.  Shared by the "pmix" Sphinx
# domain (pmix_domain.py) and docs/update-availability.py; it has no
# Sphinx dependency.

import os
import re

# The installed headers (include/Makefile.am), as named in the source
# tree.
PUBLIC_HEADERS = ('pmix.h', 'pmix_common.h.in', 'pmix_server.h',
                  'pmix_tool.h', 'pmix_deprecated.h')
DEPRECATED_HEADER = 'pmix_deprecated.h'

_DEFINITIONS = (
    # macros, constants and attributes
    re.compile(r'^\s*#\s*define\s+((?:PMIX|PMIx|pmix)_\w+)', re.M),
    # function declarations, whose name may be on the line after the
    # return type
    re.compile(r'^PMIX_EXPORT\b[^;(]*?\b(PMIx_\w+)\s*\(', re.M),
    # typedef names: "} pmix_foo_t;", "typedef x pmix_foo_t;",
    # and function pointers "(*pmix_foo_fn_t)"
    re.compile(r'\}\s*(pmix_\w+_t)\s*;'),
    re.compile(r'^typedef\s+[^;{(]*?\b(pmix_\w+_t)\s*;', re.M),
    re.compile(r'^typedef\s+[^;{(]*?\b(pmix_\w+_t)\s*\[', re.M),
    re.compile(r'\(\s*\*\s*(pmix_\w+_t)\s*\)'),
)

# the members of an enum
_ENUM = re.compile(r'\benum\b[^{;]*\{([^}]*)\}')
_ENUM_MEMBER = re.compile(r'(?:^|,)\s*((?:PMIX|PMIx|pmix)_\w+)\s*(?==|,|$)')

# include guards and similar are not part of the API
_IGNORE = re.compile(r'_H$|_H_$|^PMIx_DEPRECATED_H$')


def _strip_comments(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def defined_in(path):
    """The PMIx symbols a header file defines."""
    with open(path) as fp:
        text = _strip_comments(fp.read())
    names = set()
    for rx in _DEFINITIONS:
        names.update(rx.findall(text))
    for body in _ENUM.findall(text):
        names.update(_ENUM_MEMBER.findall(body.strip()))
    return {n for n in names if not _IGNORE.search(n)}


def public_symbols(include_dir):
    """Every symbol the public headers define."""
    names = set()
    for h in PUBLIC_HEADERS:
        p = os.path.join(include_dir, h)
        if os.path.exists(p):
            names |= defined_in(p)
    return names


def deprecated_symbols(include_dir):
    """What only pmix_deprecated.h defines.

    pmix_deprecated.h also declares current utility functions that its
    deprecated macros call, for code that includes only pmix_common.h.
    Those are declared in pmix.h as well, and are not deprecated.
    """
    p = os.path.join(include_dir, DEPRECATED_HEADER)
    if not os.path.exists(p):
        return set()
    current = set()
    for h in PUBLIC_HEADERS:
        if h != DEPRECATED_HEADER and os.path.exists(os.path.join(include_dir, h)):
            current |= defined_in(os.path.join(include_dir, h))
    return defined_in(p) - current


def version_key(ver):
    return tuple(int(p) if p.isdigit() else 0
                 for p in re.split(r'[.]', ver.lstrip('v')))


def read_versions(path):
    """docs/availability.txt: "NAME VERSION" per line, # comments."""
    versions = {}
    if os.path.exists(path):
        with open(path) as fp:
            for line in fp:
                line = line.split('#', 1)[0].split()
                if len(line) == 2:
                    versions[line[0]] = line[1]
    return versions
