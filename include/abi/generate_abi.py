#!/usr/bin/env python3
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# Generate the PMIx Standard ABI headers from the library's own public
# headers.
#
# The output is the library's headers, configured for no particular
# build, with every definition that is not part of the stable Standard
# ABI wrapped in
#
#     #if !PMIX_ABI_STABLE_ONLY
#     ...
#     #endif
#
# The stable ABI is what docs/standard/baseline.txt lists and the
# Standard marks neither deprecated nor provisional. A stable
# definition that refers to anything else - a Standard macro that calls
# a function, a structure member of a provisional type - takes what it
# refers to into the stable ABI with it; those are reported as
# "required by the stable ABI". pmix_fns.h adds a function-pointer typedef for every PMIx_
# function, for programs that dlopen the library and dlsym the API.
# abi-stable.txt holds a hash of each stable definition, which make
# check compares with the recorded one (stable-<version>.txt).
#
# The provisional ABI is numbered for the release whose definitions it
# holds. In a git clone that is worked out from the release tags: a
# release vX.Y.0 fixes its definitions, so if these headers define
# nothing the newest such release did not, the provisional ABI is still
# that release's X.Y; if they do, it is this release's own MAJOR.MINOR.
# --check-releases holds the headers to what every tagged release
# defined: nothing removed, nothing changed but what fixes.txt records
# as a bug fix, and nothing added in a patch release. A tarball has no
# tags: make dist writes the number into its VERSION.
#
# Structural surprises - a definition that would be cut across an #if
# or a comment, an enum member whose removal would shift the value of a
# member after it or take a brace with it - are errors, never guesses.

import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile

# The installed headers, as named in the source tree, in the order
# pmix_fns.h presents their functions.
HEADERS = ('pmix.h', 'pmix_server.h', 'pmix_tool.h', 'pmix_common.h.in',
           'pmix_deprecated.h', 'pmix_version.h.in')

GUARD = 'PMIX_ABI_STABLE_ONLY'

# The first release whose tag fixes its definitions: the releases before
# it were never held to these checks.
FIRST_RELEASE = (7, 0)

# Bug fixes to released definitions, in include/abi
FIXES = 'fixes.txt'

# Header plumbing rather than API: never guarded, never reported.
_INFRA = re.compile(r'^(?:\w+_H_?|PMIX_EXPORT|PMIX_HAVE_VISIBILITY)$')

_IDENT = re.compile(r'\b[A-Za-z_]\w*\b')


class GenError(Exception):
    pass


def mask(text, keep_strings=False):
    """Replace comments and string/char literals by spaces, keeping
    newlines and offsets, so structure can be read from the result.
    keep_strings: replace comments only."""
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if out[k] != '\n':
                    out[k] = ' '
            i = j
        elif text.startswith('//', i):
            j = text.find('\n', i)
            j = n if j < 0 else j
            for k in range(i, j):
                out[k] = ' '
            i = j
        elif c in '"\'':
            j = i + 1
            while j < n and text[j] != c and text[j] != '\n':
                if text[j] == '\\':
                    j += 1
                j += 1
            # keep the quotes so a string still separates tokens
            for k in range(i + 1, min(j, n)):
                if out[k] != '\n' and not keep_strings:
                    out[k] = ' '
            i = j + 1
        else:
            i += 1
    return ''.join(out)


def comment_starts(text):
    """For each line, whether it begins inside a /* */ comment."""
    starts = [False]
    i, n, inside = 0, len(text), False
    while i < n:
        if inside:
            j = text.find('*/', i)
            end = n if j < 0 else j + 2
            starts.extend([True] * text.count('\n', i, end))
            i, inside = end, False
        elif text.startswith('/*', i):
            inside = True
            i += 2
        elif text.startswith('//', i):
            j = text.find('\n', i)
            i = n if j < 0 else j
        elif text[i] in '"\'':
            q, j = text[i], i + 1
            while j < n and text[j] != q and text[j] != '\n':
                if text[j] == '\\' and text.startswith('\n', j + 1):
                    starts.append(False)
                j += 2 if text[j] == '\\' else 1
            # an unterminated literal ends at its newline, which is counted
            i = j + 1 if j < n and text[j] == q else j
        else:
            if text[i] == '\n':
                starts.append(False)
            i += 1
    return starts


class Unit:
    """One top-level definition: lines [start, end] of a header."""

    def __init__(self, kind, start, end, names, code):
        self.kind = kind          # define, func, type, other
        self.start = start
        self.end = end
        self.names = names        # what it defines
        self.code = code          # masked text, for references
        self.members = []         # enum members: (name, line, has_value)
        self.member_refs = {}     # enum member: what its value names
        self.braces = ()          # enum: the lines of its { and }
        self.decl = None          # func: (return type, params)
        self.stable = False


def _balanced(code, open_c, close_c):
    depth = 0
    for ch in code:
        if ch == open_c:
            depth += 1
        elif ch == close_c:
            depth -= 1
    return depth


def _func_parts(code, name):
    """Return type and parameter list of a function declaration."""
    flat = ' '.join(code.split())
    m = re.search(r'\(?\s*\b' + re.escape(name) + r'\b\s*\)?\s*\(', flat)
    if not m:
        raise GenError('cannot find the parameters of %s' % name)
    ret = flat[:m.start()].strip()
    ret = re.sub(r'^PMIX_EXPORT\s+', '', ret)
    depth, i = 0, m.end() - 1
    for j in range(i, len(flat)):
        if flat[j] == '(':
            depth += 1
        elif flat[j] == ')':
            depth -= 1
            if depth == 0:
                return ret, flat[i + 1:j].strip()
    raise GenError('unbalanced parameters of %s' % name)


def _enum_members(unit, code, first):
    """Read the members of the enum whose masked text is code, starting
    at line first."""
    ob = code.index('{')
    cb = code.rindex('}')
    body_start = code[:ob].count('\n') + first
    unit.braces = (body_start, code[:cb].count('\n') + first)
    for off, bl in enumerate(code[ob + 1:cb].split('\n')):
        for part in bl.split(','):
            mm = re.match(r'\s*(\w+)\s*(=)?', part)
            if mm and mm.group(1):
                unit.members.append((mm.group(1), body_start + off,
                                     mm.group(2) is not None))
                if mm.group(2):
                    unit.member_refs[mm.group(1)] = set(_IDENT.findall(part[mm.end():]))


def parse(path, text):
    """Split a header into units, and note its conditional structure."""
    lines = text.split('\n')
    mlines = mask(text).split('\n')
    incomment = comment_starts(text)
    units = []
    # segment[i]: which stretch between conditional directives line i
    # is in, so a guard never straddles an #if/#else/#endif
    segment = [0] * len(lines)
    seg = 0
    i = 0
    while i < len(lines):
        m = mlines[i].strip()
        segment[i] = seg
        if not m:
            i += 1
            continue
        if m.startswith('#'):
            directive = re.match(r'#\s*(\w+)', m)
            directive = directive.group(1) if directive else ''
            j = i
            while lines[j].rstrip().endswith('\\') and j + 1 < len(lines):
                j += 1
                segment[j] = seg
            if directive in ('if', 'ifdef', 'ifndef', 'elif', 'else', 'endif'):
                seg += 1
                segment[i] = seg
                for k in range(i, j + 1):
                    segment[k] = seg
                seg += 1
            elif directive == 'define':
                dm = re.match(r'#\s*define\s+(\w+)', m)
                name = dm.group(1)
                # an attribute's description continues on indented
                # comment-only lines below it
                while j + 1 < len(lines) and (
                        incomment[j + 1] or
                        (not mlines[j + 1].strip() and re.match(r'\s+//', lines[j + 1]))):
                    j += 1
                    segment[j] = seg
                code = '\n'.join(mlines[i:j + 1])
                body = code[code.index(name) + len(name):]
                units.append(Unit('define', i, j, [name], body))
            i = j + 1
            continue
        if re.match(r'extern\s+"\s*"\s*\{\s*$', m) or m == '}':
            # extern "C" { ... } around the whole header
            i += 1
            continue
        # a declaration or definition: read to its end
        j = i
        code = mlines[i]
        is_tagged = re.match(r'(typedef|struct|enum|union)\b', m) is not None
        while True:
            braces = _balanced(code, '{', '}')
            parens = _balanced(code, '(', ')')
            last = mlines[j].rstrip()
            if braces == 0 and parens == 0:
                if last.endswith(';'):
                    break
                if not is_tagged and last.endswith('}') and '{' in code:
                    break          # a function definition
            j += 1
            if j >= len(lines):
                raise GenError('%s:%d: declaration never ends' % (path, i + 1))
            code += '\n' + mlines[j]
        # and a block comment its last line opens
        while j + 1 < len(lines) and incomment[j + 1]:
            j += 1
        # a conditional inside a declaration must open and close in it,
        # or a guard around the declaration would cut across it
        depth = 0
        for k in range(i, j + 1):
            segment[k] = seg
            d = re.match(r'\s*#\s*(\w+)', mlines[k])
            if d and d.group(1) in ('if', 'ifdef', 'ifndef'):
                depth += 1
            elif d and d.group(1) == 'endif':
                depth -= 1
            if depth < 0:
                break
        if depth != 0:
            raise GenError('%s:%d: a guard would cross a conditional' % (path, i + 1))
        flat = ' '.join(code.split())
        unit = None
        if flat.startswith('typedef'):
            fp = re.search(r'\(\s*\*\s*(\w+)\s*\)\s*\(', flat)
            if fp and '{' not in flat:
                names = [fp.group(1)]
            elif '}' in flat:
                tail = flat[flat.rfind('}') + 1:].rstrip(' ;')
                names = [re.search(r'(\w+)\s*(?:\[[^\]]*\])*\s*$', d).group(1)
                         for d in tail.split(',') if re.search(r'\w', d)]
                tm = re.match(r'typedef\s+(?:struct|union|enum)\s+(\w+)\s*\{', flat)
                if tm:
                    names.append(tm.group(1))
            else:
                nm = re.findall(r'(\w+)\s*(?:\[[^\]]*\])*\s*;\s*$', flat)
                names = nm
            if not names:
                raise GenError('%s:%d: cannot name typedef' % (path, i + 1))
            unit = Unit('type', i, j, names, code)
            if re.match(r'typedef\s+enum\b[^{]*\{', flat):
                _enum_members(unit, code, i)
        elif re.match(r'(struct|enum|union)\s+(\w+)\s*\{', flat):
            tm = re.match(r'(struct|enum|union)\s+(\w+)', flat)
            unit = Unit('type', i, j, [tm.group(2)], code)
            if tm.group(1) == 'enum':
                _enum_members(unit, code, i)
        else:
            fm = re.search(r'\(?\s*\b((?:PMIx|pmix)_\w+)\s*\)?\s*\(', flat)
            if fm and not flat.startswith('static'):
                unit = Unit('func', i, j, [fm.group(1)], code)
                unit.decl = _func_parts(code, fm.group(1))
            elif fm:
                unit = Unit('other', i, j, [fm.group(1)], code)
            else:
                vm = re.findall(r'(\w+)\s*;\s*$', flat)
                unit = Unit('other', i, j, vm[-1:] if vm else [], code)
        units.append(unit)
        i = j + 1
    return lines, mlines, units, segment, incomment


def read_baseline(path):
    """The Standard's stable names, and {name: "deprecated" or
    "provisional"} for the rest."""
    stable, other = set(), {}
    with open(path) as fp:
        for line in fp:
            f = line.split('#', 1)[0].split()
            if len(f) >= 2:
                status = [s for s in f[2:] if s in ('deprecated', 'provisional')]
                if status:
                    other[f[0]] = status[0]
                else:
                    stable.add(f[0])
    return stable, other


def read_names(path):
    """The names a list file holds, one per line, # comments."""
    with open(path) as fp:
        return {line.split('#', 1)[0].strip() for line in fp} - {''}


def version_text(text):
    v = {}
    for line in text.split('\n'):
        m = re.match(r'^(\w+)=(.*)$', line.strip())
        if m:
            v[m.group(1)] = m.group(2).strip('"')
    return v


def read_version(path):
    with open(path) as fp:
        return version_text(fp.read())


def configure_text(name, text, ver, lenient=False):
    """Do what configure does to the two templates, for no particular
    build. lenient: a substitution this script does not know is left
    as 0 rather than refused - for the headers of a release, which only
    need to be read."""
    if name == 'pmix_version.h.in':
        subs = {
            'pmixmajor': ver['major'] + 'L',
            'pmixminor': ver['minor'] + 'L',
            'pmixrelease': ver['release'] + 'L',
            'pmixnumeric': '0x%4.4x%2.2x%2.2x' % (int(ver['major']),
                                                  int(ver['minor']),
                                                  int(ver['release'])),
        }
        out = []
        for line in text.split('\n'):
            # a capability that depends on a configure option describes
            # one build, not the ABI: leave it out
            if re.match(r'^\s*@pmix_cap_\w+@\s*$', line):
                continue
            out.append(line)
        text = '\n'.join(out)
        for k, val in subs.items():
            text = text.replace('@%s@' % k, val)
    elif name == 'pmix_common.h.in':
        text = text.replace('#undef PMIX_HAVE_VISIBILITY',
                            '#define PMIX_HAVE_VISIBILITY 0')
    if lenient:
        text = re.sub(r'@\w+@', '0', text)
        text = re.sub(r'^#undef\s+(\w+)', r'#define \1 0', text, flags=re.M)
    left = re.findall(r'@\w+@|^#undef\s+\w+', text, re.M)
    if left:
        raise GenError('%s: unconfigured %s' % (name, ', '.join(sorted(set(left)))))
    return text


def classify(parsed, stable_names):
    """Mark units and enum members stable, closing over references."""
    definers = {}
    for hdr, (_, _, units, _, _) in parsed.items():
        for u in units:
            for n in u.names:
                definers.setdefault(n, []).append(u)
            for (n, _, _) in u.members:
                definers.setdefault(n, []).append(u)

    stable_members = set()
    work = []

    def make_stable(name):
        if name in stable_members:
            return
        stable_members.add(name)
        work.append(name)

    for n in definers:
        if n in stable_names or _INFRA.match(n):
            make_stable(n)

    required = {}
    while work:
        n = work.pop()
        for u in definers.get(n, ()):
            refs = set()
            if n in u.names:
                u.stable = True
                # the other names it defines - a structure's tag - come
                # with it
                for other in u.names:
                    make_stable(other)
                refs = set(_IDENT.findall(u.code)) - set(u.names)
                # a definition does not depend on its own enum members
                refs -= {m[0] for m in u.members}
            else:
                # an enum member keeps its enum, and what its value names
                refs = set(u.names) | u.member_refs.get(n, set())
            for r in refs:
                if r in definers and r not in stable_members:
                    if not (r in stable_names or _INFRA.match(r)):
                        required.setdefault(r, n)
                    make_stable(r)
    return stable_members, required


def guard_lines(lines, mlines, units, segment, incomment, stable_members, name):
    """The header's lines with the guard inserted."""
    # spans of lines to guard: (start, end)
    spans = []
    owned = set()
    for u in units:
        owned.update(range(u.start, u.end + 1))
    for u in units:
        if not u.stable:
            s = u.start
            # take the comment block directly above with it - but not the
            # continued description of the definition before it
            while (s > 0 and not mlines[s - 1].strip() and lines[s - 1].strip() and
                   segment[s - 1] == segment[u.start] and s - 1 not in owned):
                s -= 1
            spans.append((s, u.end, u))
        elif u.members:
            prov = [(m, ln, hv) for (m, ln, hv) in u.members
                    if m not in stable_members]
            if not prov:
                continue
            seen_guarded = False
            for (m, ln, hv) in u.members:
                if m not in stable_members:
                    seen_guarded = True
                elif seen_guarded and not hv:
                    raise GenError('%s: guarding %s would change the value of %s'
                                   % (name, ', '.join(p[0] for p in prov), m))
            for (m, ln, hv) in prov:
                if ln in u.braces:
                    raise GenError('%s:%d: %s shares a line with a brace of its enum'
                                   % (name, ln + 1, m))
                others = [x for x in u.members if x[1] == ln and x[0] != m]
                if any(o[0] in stable_members for o in others):
                    raise GenError('%s:%d: %s shares a line with a stable member'
                                   % (name, ln + 1, m))
                spans.append((ln, ln, None))
    spans.sort(key=lambda x: (x[0], x[1]))
    for (s, e, u) in spans:
        if segment[s] != segment[e]:
            raise GenError('%s:%d: a guard would cross a conditional' % (name, s + 1))

    # merge spans separated only by blank or comment lines
    merged = []
    for (s, e, _) in spans:
        if merged:
            ps, pe = merged[-1]
            between = range(pe + 1, s)
            if (all(not mlines[k].strip() for k in between) and
                    segment[pe] == segment[s] and s > pe):
                merged[-1] = (ps, max(pe, e))
                continue
        if merged and s <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], e))
            continue
        merged.append((s, e))

    for (s, e) in merged:
        if incomment[s] or (e + 1 < len(lines) and incomment[e + 1]):
            raise GenError('%s:%d: a guard would open or close inside a comment'
                           % (name, (s if incomment[s] else e + 1) + 1))

    opens = {s for (s, _) in merged}
    closes = {e for (_, e) in merged}
    out = []
    for k, line in enumerate(lines):
        if k in opens:
            out.append('#if !%s' % GUARD)
        out.append(line)
        if k in closes:
            out.append('#endif /* !%s */' % GUARD)
    return out


def banner(src):
    return ('/* Generated from include/%s by include/abi/generate_abi.py.\n'
            ' * Do not edit: see docs/building-apps/standard-abi.rst. */\n') % src


def guard_default():
    return ('\n/* Define %s to 1 to see only the stable PMIx Standard ABI */\n'
            '#ifndef %s\n#define %s 0\n#endif\n') % (GUARD, GUARD, GUARD)


def insert_after_include_guard(lines, name):
    for k in range(len(lines) - 1):
        a = re.match(r'#\s*ifndef\s+(\w+_H_?)\s*$', lines[k])
        if a and re.match(r'#\s*define\s+' + a.group(1) + r'\b', lines[k + 1]):
            return lines[:k + 2] + guard_default().split('\n') + lines[k + 2:]
    raise GenError('%s: no include guard' % name)


def fns_header(parsed):
    out = [banner('pmix*.h').rstrip('\n').replace(
               'Generated from include/pmix*.h', 'Generated from the include/ headers'),
           '',
           '/*',
           ' * A function-pointer type for every PMIx_ function, for programs',
           ' * that dlopen() a PMIx library and dlsym() its API: PMIx_Foo_bar',
           ' * has type pmix_foo_bar_fn_t.',
           ' *',
           ' * The PMIx_ macros call library functions too. A program that',
           ' * dlopens the library cannot use them; it looks up the function',
           ' * each one calls instead (PMIX_INFO_LOAD calls PMIx_Info_load).',
           ' *',
           ' * PMIx_server_init and PMIx_tool_set_server_module are macros',
           ' * that pass the size of the host\'s pmix_server_module_t to',
           ' * PMIx_server_init2 and PMIx_tool_set_server_module2. Look those',
           ' * up, not the symbols of the macros\' names.',
           ' */',
           '',
           '#ifndef PMIx_FNS_H',
           '#define PMIx_FNS_H',
           ] + guard_default().split('\n') + [
           '#include <pmix_tool.h>',
           '',
           '#if defined(c_plusplus) || defined(__cplusplus)',
           'extern "C" {',
           '#endif',
           '']
    done = set()
    for hdr in HEADERS:
        units = [u for u in parsed[hdr][2] if u.kind == 'func'
                 and u.names[0].startswith('PMIx_') and u.names[0] not in done]
        if not units:
            continue
        out.append('/* from %s */' % hdr.replace('.in', ''))
        guarded = False
        for u in units:
            name = u.names[0]
            if name in done:
                continue    # declared twice
            done.add(name)
            ret, params = u.decl
            tdef = 'typedef %s (*pmix_%s_fn_t)(%s);' % (ret, name[5:].lower(), params)
            want = not u.stable
            if want != guarded:
                out.append('#if !%s' % GUARD if want else '#endif /* !%s */' % GUARD)
                guarded = want
            out.append(tdef)
        if guarded:
            out.append('#endif /* !%s */' % GUARD)
        out.append('')
    out += ['#if defined(c_plusplus) || defined(__cplusplus)',
            '}',
            '#endif',
            '',
            '#endif /* PMIx_FNS_H */',
            '']
    return '\n'.join(out)


def fill(template, ver):
    """A template with the two ABI versions, and the release, filled in."""
    with open(template) as fp:
        text = fp.read()
    text = text.replace('@STABLE@', '%s.%s' % (ver['std_major'], ver['std_minor']))
    text = text.replace('@PROVISIONAL@', ver['provisional'])
    return text.replace('@RELEASE@', '%s.%s.%s%s' % (ver['major'], ver['minor'],
                                                     ver['release'], ver.get('greek', '')))


def _names(names):
    return ', '.join('`%s`' % n for n in names)


def readme(template, ver, required, status, newer):
    """The README for the headers, from README.md.in."""
    groups = (('Functions', lambda n: n.startswith('PMIx_')),
              ('Types', lambda n: n.endswith('_t')),
              ('Constants', lambda n: True))
    left = sorted(n for n in required if n not in status)
    parts = []
    for title, want in groups:
        names = [n for n in left if want(n)]
        left = [n for n in left if n not in names]
        if names:
            parts.append('%s: %s.' % (title, _names(names)))
    for what in ('deprecated', 'marks provisional'):
        old = sorted(n for n in required if status.get(n) == what.split()[-1])
        if old:
            users = sorted({required[n] for n in old})
            parts.append('The Standard %s %s, but %s %s %s.'
                         % (what, _names(old), _names(users),
                            'uses' if len(users) == 1 else 'use',
                            'it' if len(old) == 1 else 'them'))
    text = fill(template, ver).replace('@REQUIRED@', '\n\n'.join(parts) if parts else '(none)')
    return text.replace('@NEWER@', _names(newer) if newer else '(none)')


def signature(parsed, stable_members, ver):
    """A hash of each stable definition, comments and spacing aside."""
    rows = set()
    for hdr in HEADERS:
        if hdr == 'pmix_version.h.in':
            continue        # the release's own numbers
        lines, _, units, _, _ = parsed[hdr]
        clines = mask('\n'.join(lines), keep_strings=True).split('\n')
        for u in units:
            if not u.stable or not u.names or all(_INFRA.match(n) for n in u.names):
                continue
            guarded = {ln for (m, ln, _) in u.members if m not in stable_members}
            text = ' '.join(clines[k].rstrip().rstrip('\\')
                            for k in range(u.start, u.end + 1) if k not in guarded)
            text = ' '.join(text.split())
            rows.add('%s %s' % (u.names[0], hashlib.sha256(text.encode()).hexdigest()[:16]))
    head = ('# The stable PMIx Standard ABI %s.%s: a hash of each stable\n'
            '# definition, comments and spacing aside. make check compares the\n'
            '# generated headers with this file (test/unit/std_abi.sh), so that\n'
            '# no stable definition changes unnoticed. To record a deliberate\n'
            '# change - an erratum in the Standard, say - run\n'
            '#     make -C include/abi update-stable-abi\n'
            '# and say what changed in docs/building-apps/standard-abi.rst.\n'
            % (ver['std_major'], ver['std_minor']))
    return head + '\n'.join(sorted(rows, key=lambda r: (r.lower(), r))) + '\n'


def parse_headers(read, ver, lenient=False):
    """Parse the headers, read(name) giving the text of each."""
    return {hdr: parse(hdr, configure_text(hdr, read(hdr), ver, lenient))
            for hdr in HEADERS}


def _digest(text):
    return hashlib.sha256(text.encode()).hexdigest()[:16]


def definitions(parsed):
    """Every name the headers define, with (hash, text) of its
    definition, comments and spacing aside: an enum member on its own,
    so that a new member changes no other. The version header's names
    carry None: their values are the release's own numbers."""
    defs = {}
    for hdr in HEADERS:
        lines, _, units, _, _ = parsed[hdr]
        clines = mask('\n'.join(lines), keep_strings=True).split('\n')
        for u in units:
            names = [n for n in u.names if not _INFRA.match(n)]
            members = [m[0] for m in u.members]
            if not names and not members:
                continue
            if hdr == 'pmix_version.h.in':
                for n in names + members:
                    defs.setdefault(n, None)
                continue
            text = ' '.join(clines[k].rstrip().rstrip('\\') for k in range(u.start, u.end + 1))
            text = ' '.join(text.split())
            if members:
                ob, cb = text.index('{'), text.rindex('}')
                for part in text[ob + 1:cb].split(','):
                    part = part.strip()
                    mm = re.match(r'(\w+)', part)
                    if mm:
                        defs.setdefault(mm.group(1), (_digest(part), part))
                text = text[:ob + 1] + ' ' + text[cb:]
            for n in names:
                # the first declaration of a name declared twice
                defs.setdefault(n, (_digest(text), text))
    return defs


def _git(srcdir, *args):
    try:
        p = subprocess.run(['git', '-C', srcdir] + list(args), stdout=subprocess.PIPE,
                           stderr=subprocess.DEVNULL, universal_newlines=True)
    except OSError:
        return None
    return p.stdout if p.returncode == 0 else None


def release_tags(srcdir, ver):
    """The tags vX.Y.0 from FIRST_RELEASE to this release's own X.Y,
    oldest first - or None when they cannot be known: srcdir is not a
    git clone (a tarball), or its tags were not fetched."""
    top = _git(srcdir, 'rev-parse', '--show-toplevel')
    if top is None or os.path.realpath(top.strip()) != os.path.realpath(srcdir):
        return None
    tags = _git(srcdir, 'tag', '-l', 'v*')
    if not tags:
        return None
    own = (int(ver['major']), int(ver['minor']))
    found = []
    for tag in tags.split():
        m = re.match(r'^v(\d+)\.(\d+)\.0$', tag)
        if m and FIRST_RELEASE <= (int(m.group(1)), int(m.group(2))) <= own:
            found.append(((int(m.group(1)), int(m.group(2))), tag))
    return [tag for (_, tag) in sorted(found)]


def release_definitions(srcdir, tag):
    """definitions() of the headers a release tag holds."""
    def read(name):
        text = _git(srcdir, 'show', '%s:%s' % (tag, name))
        if text is None:
            raise GenError('cannot read %s at %s' % (name, tag))
        return text
    try:
        return definitions(parse_headers(lambda h: read('include/' + h),
                                         version_text(read('VERSION')), lenient=True))
    except GenError as e:
        raise GenError('the headers of %s: %s' % (tag, e))


def _series(tag):
    return '.'.join(re.match(r'v(\d+)\.(\d+)', tag).groups())


def provisional_version(srcdir, ver, now):
    """The provisional ABI: what make dist recorded in VERSION, or the
    newest release's X.Y if these headers define nothing it did not, or
    else this release's own MAJOR.MINOR."""
    if ver.get('std_abi_provisional'):
        return ver['std_abi_provisional']
    own = '%s.%s' % (ver['major'], ver['minor'])
    tags = release_tags(srcdir, ver)
    if not tags:
        return own
    if set(now) - set(release_definitions(srcdir, tags[-1])):
        return own
    return _series(tags[-1])


def read_fixes(path):
    """{name: set of hashes} the fixes file accepts."""
    fixes = {}
    try:
        with open(path) as fp:
            for line in fp:
                f = line.split('#', 1)[0].split()
                if len(f) == 2:
                    fixes.setdefault(f[0], set()).add(f[1])
    except OSError:
        pass
    return fixes


def check_releases(srcdir, ver, now, fixes):
    """What these headers do that no release allows, or None when the
    release tags cannot be read."""
    tags = release_tags(srcdir, ver)
    if tags is None:
        return None
    problems = []
    seen = set()
    for tag in reversed(tags):
        old = release_definitions(srcdir, tag)
        for name in sorted(old):
            if old[name] is None or name in seen:
                continue
            seen.add(name)
            if name not in now:
                problems.append('%s: %s defines it, and these headers do not. A released '
                                'definition is never removed: deprecate it instead.'
                                % (name, tag))
            elif now[name] is not None and now[name][0] != old[name][0] and \
                    now[name][0] not in fixes.get(name, ()):
                problems.append(
                    '%s: changed since %s\n'
                    '    was: %s\n'
                    '    now: %s\n'
                    '  A released definition does not change. If this is a bug fix,\n'
                    '  add this line to include/abi/%s, saying what it fixes:\n'
                    '    %s %s  # <what was wrong>'
                    % (name, tag, old[name][1], now[name][1], FIXES, name, now[name][0]))
        own = 'v%s.%s.0' % (ver['major'], ver['minor'])
        if tag == own:
            added = sorted(set(now) - set(old))
            if added:
                problems.append(
                    'VERSION says %s.%s.%s%s, a v%s.%s.x release - and %s has shipped. These '
                    'headers define what %s did not: %s.\n'
                    '  A v%s.%s.x patch release adds no definitions: they belong in the next '
                    'minor or major release. (On master, VERSION should name that release.)'
                    % (ver['major'], ver['minor'], ver['release'], ver.get('greek', ''),
                       ver['major'], ver['minor'], own, own, ', '.join(added),
                       ver['major'], ver['minor']))
    return problems


def write_if_changed(path, text):
    """Replace path with text, unless it already holds it. The new
    content is written to a fresh file beside it and renamed into place,
    so a reader never sees a partial header."""
    try:
        with open(path) as fp:
            if fp.read() == text:
                return False
    except OSError:
        pass
    fd, tmp = tempfile.mkstemp(dir=os.path.dirname(path) or '.',
                               prefix='.' + os.path.basename(path) + '.')
    try:
        with os.fdopen(fd, 'w') as fp:
            fp.write(text)
        # mkstemp makes the file private; give it the usual mode
        mask = os.umask(0)
        os.umask(mask)
        os.chmod(tmp, 0o666 & ~mask)
        os.replace(tmp, path)
    except BaseException:
        os.unlink(tmp)
        raise
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--srcdir', required=True, help='top of the PMIx source tree')
    ap.add_argument('--outdir', help='where to write the headers')
    ap.add_argument('--report', help='write the classification report here')
    ap.add_argument('--provisional-version', action='store_true',
                    help='print the provisional ABI version, and write nothing')
    ap.add_argument('--check-releases', action='store_true',
                    help='check the headers against the tagged releases, and write '
                    'nothing: exit 0 if they pass, 1 if not, 77 if there are no tags')
    args = ap.parse_args()
    if not (args.outdir or args.provisional_version or args.check_releases):
        ap.error('one of --outdir, --provisional-version, --check-releases is required')

    incdir = os.path.join(args.srcdir, 'include')
    ver = read_version(os.path.join(args.srcdir, 'VERSION'))
    stable_names, status = read_baseline(
        os.path.join(args.srcdir, 'docs', 'standard', 'baseline.txt'))
    here = os.path.dirname(os.path.abspath(__file__))
    floor = read_names(os.path.join(here, 'v5.0.7-exports.txt'))

    def read(hdr):
        with open(os.path.join(incdir, hdr)) as fp:
            return fp.read()

    try:
        parsed = parse_headers(read, ver)
        now = definitions(parsed)
        if args.check_releases:
            problems = check_releases(args.srcdir, ver, now, read_fixes(
                os.path.join(args.srcdir, 'include', 'abi', FIXES)))
            if problems is None:
                print('no release tags to check against: not a git clone, or its '
                      'tags were not fetched')
                return 77
            for p in problems:
                print(p)
            return 1 if problems else 0
        ver['provisional'] = provisional_version(args.srcdir, ver, now)
        if args.provisional_version:
            print(ver['provisional'])
            return 0
        stable_members, required = classify(parsed, stable_names)

        defined = set()
        for hdr in HEADERS:
            for u in parsed[hdr][2]:
                defined.update(u.names)
                defined.update(m[0] for m in u.members)

        os.makedirs(args.outdir, exist_ok=True)
        for hdr in HEADERS:
            lines, mlines, units, segment, incomment = parsed[hdr]
            out = guard_lines(lines, mlines, units, segment, incomment,
                              stable_members, hdr)
            out = insert_after_include_guard(out, hdr)
            name = hdr.replace('.in', '')
            write_if_changed(os.path.join(args.outdir, name),
                             banner(name) + '\n'.join(out))
        write_if_changed(os.path.join(args.outdir, 'pmix_fns.h'),
                         fns_header(parsed))
        # the stable functions the first releases to report this stable
        # ABI do not export
        newer = sorted({u.names[0] for hdr in HEADERS for u in parsed[hdr][2]
                        if u.kind == 'func' and u.stable and
                        u.names[0].startswith('PMIx_') and u.names[0] not in floor})
        write_if_changed(os.path.join(args.outdir, 'README.md'),
                         readme(os.path.join(here, 'README.md.in'), ver, required,
                                status, newer))
        write_if_changed(os.path.join(args.outdir, 'abi-query-dlopen.c'),
                         fill(os.path.join(here, 'example', 'abi-query-dlopen.c.in'), ver))
        write_if_changed(os.path.join(args.outdir, 'abi-stable.txt'),
                         signature(parsed, stable_members, ver))
    except GenError as e:
        print('generate_abi.py: error: %s' % e, file=sys.stderr)
        return 1

    if args.report:
        missing = sorted(n for n in stable_names if n not in defined)
        provisional = sorted(n for n in defined
                             if n not in stable_members and not _INFRA.match(n))
        with open(args.report, 'w') as fp:
            fp.write('# stable ABI %s.%s, provisional ABI %s\n'
                     % (ver['std_major'], ver['std_minor'], ver['provisional']))
            for what, title in ((None, 'not in the Standard'),
                                ('deprecated', 'deprecated by the Standard'),
                                ('provisional', 'provisional in the Standard')):
                fp.write('\n# required by the stable ABI (%s)\n' % title)
                for n in sorted(required):
                    if status.get(n) == what:
                        fp.write('%s  (used by %s)\n' % (n, required[n]))
            fp.write('\n# stable functions v5.0.7 does not export\n')
            for n in newer:
                fp.write(n + '\n')
            fp.write('\n# in the Standard, not defined by these headers\n')
            for n in missing:
                fp.write(n + '\n')
            fp.write('\n# provisional\n')
            for n in provisional:
                fp.write(n + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
