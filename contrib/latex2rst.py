#!/usr/bin/env python3
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Migration helper: move content out of the LaTeX PMIx Standard and
# into the OpenPMIx Sphinx documentation. It reads a clone of the
# LaTeX Standard (https://github.com/pmix/pmix-standard), named with
# --std, including its release tags.
#
# Usage:
#   latex2rst.py --std <pmix-standard clone> <mode> ...
#
# Modes:
#
#   harvest       Scan every chapter and record, for each declared API,
#                 struct, macro, constant, attribute and envar, the
#                 version it was introduced in and its status.
#                 Written as JSON.
#
#   baseline      Write docs/standard/baseline.txt: what the last
#                 published Standard (a git tag) contains, which
#                 include/abi/generate_abi.py reads to tell the stable
#                 Standard ABI from the rest. With --changes, also list
#                 what the Standard's master branch changed since.
#
#   convert-all   Convert the chapters to RST, one file per chapter.
#                 The prose is kept.  Sections that define an API,
#                 struct or macro are replaced by a pointer to its man
#                 page, which now carries that definition.  Attribute
#                 and constant declarations become lists, with
#                 attributes linked to the generated attribute catalog.
#                 \ref labels are resolved across all chapters.
#                 Anything not understood is reported, not lost.
#
#   availability  Add an AVAILABILITY section to OpenPMIx man pages,
#                 listing the public symbols each page documents.
#
#   attr-roles    Turn the attribute names leading the list items of
#                 OpenPMIx man pages into :pmix:attr: references.
#
# This is a one-time migration tool, not part of any build.

import argparse
import collections
import json
import os
import re
import shutil
import subprocess
import sys
import textwrap

WIDTH = 79

# Chapters in document order, and the RST file each becomes.  Terms was
# converted and edited separately; it is listed so that references to
# it resolve.  The Revisions chapter is replaced by the generated API
# history and is not converted.
CHAPTERS = [
    ('Chap_Introduction.tex', 'introduction'),
    ('Chap_Terms.tex', 'terms'),
    ('Chap_API_Struct.tex', 'data-structures'),
    ('Chap_API_Init.tex', 'initialization'),
    ('Chap_API_Sync.tex', 'synchronization'),
    ('Chap_API_Sharing_Basics.tex', 'data-sharing'),
    ('Chap_API_Reserved_Keys.tex', 'reserved-keys'),
    ('Chap_API_Query.tex', 'query'),
    ('Chap_API_Publish.tex', 'publish-lookup'),
    ('Chap_API_Proc_Mgmt.tex', 'process-management'),
    ('Chap_API_Job_Mgmt.tex', 'job-management'),
    ('Chap_API_Event.tex', 'events'),
    ('Chap_API_Data_Mgmt.tex', 'data-management'),
    ('Chap_API_Security.tex', 'security'),
    ('Chap_API_Server.tex', 'server'),
    ('Chap_API_Fabric.tex', 'fabric'),
    ('Chap_API_Sets_Groups.tex', 'sets-groups'),
    ('Chap_API_Tools.tex', 'tools'),
    ('Chap_API_Storage.tex', 'storage'),
    ('App_Python.tex', 'python'),
    ('App_Use_Cases.tex', 'use-cases'),
]
ALREADY_CONVERTED = {'terms'}

###########################################################################
# Low-level LaTeX parsing helpers
###########################################################################

def strip_comments(text):
    """Drop LaTeX comments (an unescaped % to end of line)."""
    out = []
    for line in text.splitlines():
        m = re.search(r'(?<!\\)%', line)
        if m:
            # A line that is nothing but a comment disappears entirely,
            # so it does not turn into a paragraph break.
            if line[:m.start()].strip() == '':
                continue
            line = line[:m.start()]
        out.append(line)
    return '\n'.join(out)


def parse_group(s, i, open_c='{', close_c='}'):
    """s[i] is open_c.  Return (contents, index just past the close)."""
    assert s[i] == open_c
    depth = 0
    j = i
    while j < len(s):
        c = s[j]
        if c == '\\':
            j += 2
            continue
        if c == open_c:
            depth += 1
        elif c == close_c:
            depth -= 1
            if depth == 0:
                return s[i + 1:j], j + 1
        j += 1
    raise ValueError(f"unbalanced {open_c} at offset {i}")


def skip_ws(s, i):
    while i < len(s) and s[i] in ' \t\n':
        i += 1
    return i


def parse_args(s, i, n, optional=False):
    """Parse an optional [..] then n {..} groups starting at s[i]."""
    opt = None
    j = i
    if optional:
        k = skip_ws(s, j)
        if k < len(s) and s[k] == '[':
            opt, j = parse_group(s, k, '[', ']')
    args = []
    for _ in range(n):
        k = skip_ws(s, j)
        if k >= len(s) or s[k] != '{':
            break
        a, j = parse_group(s, k)
        args.append(a)
    return opt, args, j


def latex_unescape(s):
    """Text destined for an RST literal: drop LaTeX escapes and macros."""
    s = s.replace('\\textbackslash', '\\\\')
    s = re.sub(r'\\(allowbreak|-|/)', '', s)
    for _ in range(4):
        s = re.sub(r'\\[a-zA-Z]+\*?\{([^{}]*)\}', r'\1', s)
    s = re.sub(r'\\([_{}%&#$])', r'\1', s)
    s = s.replace('\\\\', '').replace('~', ' ')
    return s.strip()

###########################################################################
# Harvest
###########################################################################

DECLARE_RE = re.compile(
    r'\\declare(api|struct|macro|Attribute|constitemvalue|constitem|Envar)'
    r'(Provisional|DEPNODISP|DEP|RM)?\{([^}]+)\}')
VERSION_RE = re.compile(r'\\(copySignature|versionMarkerProvisional|versionMarker)'
                        r'\{([^}]*)\}(?:\{([^}]*)\})?')

KIND = {'api': 'apis', 'struct': 'structs', 'macro': 'macros',
        'Attribute': 'attributes', 'constitem': 'constants',
        'constitemvalue': 'constants', 'Envar': 'envars'}
# a heading: what a provisional chapter or section declares is provisional
SECTION_RE = re.compile(r'^\s*\\(chapter|section|subsection|subsubsection|'
                        r'provisionalChapter|provisionalSection)\*?\{', re.M)
STATUS = {None: 'stable', 'Provisional': 'provisional', 'DEP': 'deprecated',
          'DEPNODISP': 'deprecated', 'RM': 'removed'}


def harvest(stddir):
    data = {k: {} for k in set(KIND.values())}
    chapters = sorted(f for f in os.listdir(stddir)
                      if f.startswith(('Chap_', 'App_')) and f.endswith('.tex'))
    for chap in chapters:
        with open(os.path.join(stddir, chap)) as fp:
            text = strip_comments(fp.read())
        events = []
        for m in DECLARE_RE.finditer(text):
            events.append((m.start(), 'decl', m))
        for m in VERSION_RE.finditer(text):
            events.append((m.start(), 'ver', m))
        for m in SECTION_RE.finditer(text):
            events.append((m.start(), 'sect', m))
        events.sort(key=lambda e: e[0])

        last = None          # most recent declared API/struct/macro
        # the level of the enclosing provisional chapter or section
        prov_level = None
        for _, what, m in events:
            if what == 'sect':
                level = LEVEL[m.group(1)]
                if prov_level is not None and level <= prov_level:
                    prov_level = None
                if m.group(1).startswith('provisional') and prov_level is None:
                    prov_level = level
                continue
            if what == 'decl':
                kind = KIND[m.group(1)]
                name = m.group(3).replace('\\_', '_').strip()
                entry = data[kind].setdefault(name, {})
                entry['status'] = STATUS[m.group(2)]
                if prov_level is not None and entry['status'] == 'stable':
                    entry['status'] = 'provisional'
                entry['source'] = chap
                # a version marker that follows applies to this one
                if kind in ('apis', 'structs', 'macros'):
                    last = entry
                continue
            macro, a1, a2 = m.group(1), m.group(2), m.group(3)
            if macro == 'copySignature':
                name = a1.replace('\\_', '_').strip()
                for kind in ('apis', 'structs'):
                    if name in data[kind]:
                        data[kind][name].setdefault('since', a2)
                        break
                else:
                    if last is not None:
                        last.setdefault('since', a2)
            elif last is not None:
                last.setdefault('since', a1)
                if macro == 'versionMarkerProvisional':
                    last['status'] = 'provisional'
    return data


def flatten(data):
    """{name: entry} across all kinds, ignoring removed entries."""
    out = {}
    for kind, entries in data.items():
        for name, entry in entries.items():
            if entry.get('status') != 'removed':
                out[name] = dict(entry, kind=kind)
    return out

###########################################################################
# Baseline: what the last published Standard contains
###########################################################################

STD_TAG_RE = re.compile(r'^v\d+\.\d+$')


def git(*args, cwd):
    return subprocess.run(['git', *args], cwd=cwd, check=True,
                          capture_output=True, text=True).stdout


def harvest_tag(stddir, tag, workdir):
    """Harvest the LaTeX as of a git tag."""
    dest = os.path.join(workdir, tag)
    shutil.rmtree(dest, ignore_errors=True)
    os.makedirs(dest)
    archive = subprocess.run(['git', 'archive', tag], cwd=stddir, check=True,
                             capture_output=True).stdout
    subprocess.run(['tar', '-x', '-C', dest], input=archive, check=True)
    return harvest(dest)


def first_tag_mentioning(stddir, tags):
    """{name: first Standard tag whose LaTeX mentions it}."""
    first = {}
    for tag in tags:
        out = subprocess.run(
            ['git', 'grep', '-h', '-o', '-E',
             r'(PMIx|PMIX|pmix)(\\?_[A-Za-z0-9]+)+', tag, '--', '*.tex'],
            cwd=stddir, capture_output=True, text=True).stdout
        for name in set(out.split()):
            first.setdefault(name.replace('\\_', '_'), tag[1:])
    return first


def baseline(stddir, tag, output, changes, include_dir, workdir):
    """Write the baseline (the Standard as of tag) and, if changes names
    a file, the changes made on master since then."""
    tags = sorted((t for t in git('tag', cwd=stddir).split() if STD_TAG_RE.match(t)),
                  key=lambda t: tuple(int(p) for p in t[1:].split('.')))
    tags = tags[:tags.index(tag) + 1]
    published = flatten(harvest_tag(stddir, tag, workdir))
    dated = first_tag_mentioning(stddir, tags)

    with open(output, 'w') as fp:
        fp.write(f'# The PMIx Standard {tag}, the last version published from the\n'
                 '# LaTeX document: every API, data structure, macro, constant\n'
                 '# and attribute it defines, with the Standard version that\n'
                 '# introduced it, and "deprecated" if that Standard deprecated it\n'
                 '# or "provisional" if that Standard marked it provisional.\n'
                 '#\n'
                 '# Generated by contrib/latex2rst.py from a clone of\n'
                 '# https://github.com/pmix/pmix-standard, with its tags:\n'
                 '#\n'
                 '#   contrib/latex2rst.py --std <clone> baseline \\\n'
                 '#       --docs docs --workdir <scratch directory>\n'
                 '#\n'
                 '# include/abi/generate_abi.py reads this file: what it lists,\n'
                 '# and the Standard marks neither deprecated nor provisional, is\n'
                 '# the stable Standard ABI. Everything else the library\'s headers\n'
                 '# define is provisional.\n'
                 '#\n'
                 '# Versions come from the version markers in the LaTeX where it\n'
                 '# has them, and otherwise from the first Standard release whose\n'
                 '# text mentions the name (v2.0 was the first published).\n')
        for name in sorted(published, key=lambda n: (n.lower(), n)):
            e = published[name]
            ver = e.get('since') or dated.get(name) or tag[1:]
            flag = (' ' + e['status']) if e['status'] in ('deprecated', 'provisional') else ''
            fp.write(f'{name} {ver}{flag}\n')
    print(f'{output}: {len(published)} symbols in the Standard {tag}')
    if changes is None:
        return

    # What master changed since the tag, for the ADR that ratifies it
    current = flatten(harvest(stddir))
    sys.path.insert(0, os.path.join(include_dir, '..', 'docs', '_ext'))
    import pmix_headers
    library = pmix_headers.public_symbols(include_dir)
    added = sorted(set(current) - set(published), key=str.lower)
    newly_dep = sorted((n for n in current if n in published
                        and current[n]['status'] == 'deprecated'
                        and published[n]['status'] != 'deprecated'), key=str.lower)
    removed = sorted(set(published) - set(current), key=str.lower)
    with open(changes, 'w') as fp:
        fp.write('Adds:\n')
        fp.writelines(f'   {n}\n' for n in added if n in library)
        fp.write('Deprecates:\n')
        fp.writelines(f'   {n}\n' for n in newly_dep + removed if n in library)
        fp.write('# added on master, not defined by the library:\n')
        fp.writelines(f'#   {n}\n' for n in added if n not in library)
        fp.write('# deprecated or removed on master, not defined by the library:\n')
        fp.writelines(f'#   {n}\n' for n in newly_dep + removed if n not in library)
    print(f'{changes}: since {tag}, master adds {len(added)} and deprecates '
          f'or removes {len(newly_dep) + len(removed)}')

###########################################################################
# The document: section tree, dropped sections, labels
###########################################################################

HEADING_RE = re.compile(r'^\s*\\(chapter|section|subsection|subsubsection|'
                        r'provisionalChapter|provisionalSection)\*?\{')
LEVEL = {'chapter': 0, 'provisionalChapter': 0, 'section': 1,
         'provisionalSection': 1, 'subsection': 2, 'subsubsection': 3}
UNDERLINE = '=-^~"'
DEFINES_RE = re.compile(r'\\declare(apiProvisional|apiDEPNODISP|apiDEP|api|'
                        r'structProvisional|struct|macro\w*)\{([^}]+)\}'
                        r'|\\declareapibinding\{[^}]*\}\{([^}]+)\}')
LABEL_RE = re.compile(r'\\label\{([^}]+)\}')


class Section:
    def __init__(self, chapter, slug, level, title):
        self.chapter = chapter      # output slug of the chapter file
        self.slug = slug
        self.level = level
        self.title = title
        self.lines = []
        self.children = []
        self.parent = None
        self.dropped = False
        self.defines = []           # API/struct/macro names defined here
        self.anchor = None          # RST label, for kept sections


def build_tree(chapter_slug, text):
    root = Section(chapter_slug, chapter_slug, -1, '')
    cur = root
    for line in text.splitlines():
        m = HEADING_RE.match(line)
        if m:
            title, end = parse_group(line.strip(), line.strip().index('{'))
            rest = line.strip()[end:]
            level = LEVEL[m.group(1)]
            while cur.level >= level:
                cur = cur.parent
            node = Section(chapter_slug, chapter_slug, level, title)
            node.parent = cur
            cur.children.append(node)
            cur = node
            if rest.strip():
                node.lines.append(rest)
            continue
        cur.lines.append(line)
    return root


def walk(node):
    yield node
    for c in node.children:
        yield from walk(c)


def rst_label(latex_label):
    return 'std-' + re.sub(r'[^A-Za-z0-9]+', '-', latex_label).strip('-').lower()

###########################################################################
# Converter
###########################################################################

class Converter:

    def __init__(self, stddir, mandir, include_dir):
        self.stddir = stddir
        self.warnings = collections.Counter()
        self.missing_man = collections.Counter()
        self.images = {}            # figs/x -> output file name

        self.acronyms = {}
        with open(os.path.join(stddir, 'pmix-standard.tex')) as fp:
            for m in re.finditer(r'\\acrodef\{([^}]+)\}\[([^]]+)\]\{([^}]+)\}',
                                 fp.read()):
                self.acronyms[m.group(1)] = m.group(2)

        # man pages, and the names that the Makefile installs as aliases
        self.man = {}
        for sect in ('1', '3', '5'):
            d = os.path.join(mandir, f'man{sect}')
            for f in os.listdir(d):
                m = re.match(rf'^(.+)\.{sect}\.rst$', f)
                if m:
                    self.man[m.group(1)] = (sect, m.group(1))
        for sect in ('3', '5'):
            d = os.path.join(mandir, f'man{sect}')
            for f in os.listdir(d):
                m = re.match(rf'^(.+)\.{sect}\.rst$', f)
                if not m:
                    continue
                with open(os.path.join(d, f)) as fp:
                    summ = re.search(r'\.\. include_body\s*\n\s*\n(.*?)\|mdash\|', fp.read(), re.S)
                if summ:
                    for n in re.findall(r'`+([A-Za-z_]\w*)`+', summ.group(1)):
                        self.man.setdefault(n, (sect, m.group(1)))
        with open(os.path.join(mandir, '..', 'Makefile.am')) as fp:
            for alias, page in re.findall(r'^\s+(\w+):(\w+)\s*\\?$', fp.read(), re.M):
                if page in self.man:
                    self.man.setdefault(alias, self.man[page])

        sys.path.insert(0, os.path.join(include_dir, '..', 'docs', '_ext'))
        import pmix_headers
        self.defined = pmix_headers.public_symbols(include_dir)
        self.deprecated = pmix_headers.deprecated_symbols(include_dir)
        self.attributes = set()
        for h in ('pmix_common.h.in', 'pmix_deprecated.h'):
            with open(os.path.join(include_dir, h)) as fp:
                self.attributes.update(re.findall(
                    r'^#define\s+(PMIX_\w+)\s+"pmix[^"]*"', fp.read(), re.M))

        self.glossary = set()
        terms = os.path.join(mandir, '..', 'concepts', 'terms.rst')
        if os.path.exists(terms):
            with open(terms) as fp:
                gl = fp.read().split('.. glossary::', 1)[-1]
            self.glossary = {t.strip().lower() for t in re.findall(r'^   (\S[^\n]*)$', gl, re.M)}
        self.attr_desc = {}         # LaTeX descriptions, for \pasteAttributeItem
        self.labels = {}            # LaTeX label -> RST markup
        self.label_titles = {}

        self.macros = {
            # acronyms
            'ac': (1, False, lambda a: self.acronyms.get(a[0], a[0])),
            'acs': (1, False, lambda a: self.acronyms.get(a[0], a[0])),
            'acf': (1, False, lambda a: self.acronyms.get(a[0], a[0])),
            'acp': (1, False, lambda a: self.acronyms.get(a[0], a[0]) + 's'),
            # cross references
            'refapi': (1, True, lambda a: self.manref(a[0])),
            'refapiDEP': (1, True, lambda a: self.manref(a[0])),
            'refapibinding': (1, True, lambda a: self.lit(a[0])),
            'refstruct': (1, True, lambda a: self.manref(a[0])),
            'specrefstruct': (1, True, lambda a: self.manref(a[0])),
            'refattr': (1, True, lambda a: self.attrref(a[0])),
            'refAttributeItem': (1, True, lambda a: self.attrref(a[0])),
            'refconst': (1, True, lambda a: self.lit(a[0])),
            'refmacro': (1, True, lambda a: self.manref(a[0])),
            'refenvar': (1, True, lambda a: self.lit(a[0])),
            'refarg': (1, True, lambda a: self.lit(a[0])),
            'argref': (1, True, lambda a: self.lit(a[0])),
            'refterm': (1, True, lambda a: self.termref(a[0])),
            'ref': (1, True, lambda a: self.secref(a[0])),
            'chapterref': (1, True, lambda a: self.secref(a[0])),
            'specref': (1, True, lambda a: self.secref(a[0])),
            'appendixref': (1, True, lambda a: self.secref(a[0])),
            'pageref': (1, True, lambda a: ''),
            'refsection': (2, None, lambda a: self.secref(a[0], a[1])),
            'hyperref': (0, None, None),        # handled specially
            'label': (1, True, lambda a: ''),
            'index': (1, True, lambda a: ''),
            'cite': (1, True, lambda a: ''),
            # terms
            'declareterm': (1, False, lambda a: self.mark(f'*{a[0]}*')),
            'declaretermAlt': (2, False, lambda a: self.mark(f'*{a[0]}*')),
            'declaretermIdx': (2, False, lambda a: self.mark(f'*{a[0]}*')),
            # fonts
            'code': (1, True, lambda a: self.lit(a[0])),
            'texttt': (1, True, lambda a: self.lit(a[0])),
            'url': (1, True, lambda a: a[0]),
            'href': (2, None, lambda a: self.mark(f'`{a[1]} <{a[0]}>`__')),
            'footnote': (1, False, lambda a: f' ({a[0]})'),
            'emph': (1, False, self.emph),
            'textit': (1, False, self.emph),
            'var': (1, False, self.emph),
            'textbf': (1, False, self.strong),
            'hl': (1, False, lambda a: a[0]),
            'color': (1, True, lambda a: ''),
            'textbackslash': (0, None, lambda a: '\\\\'),
            'PMIx': (0, None, lambda a: 'PMIx'),
            'returnsimple': (0, None, lambda a: self.convert(
                r'Returns \refconst{PMIX_SUCCESS} or a negative value indicating the error.')),
            'returnsimplenb': (0, None, lambda a: self.convert(
                r'A successful return indicates that the request is being processed '
                r'and the result will be returned in the provided \refarg{cbfunc}. '
                r'The callback function, \refarg{cbfunc}, is only called when '
                r'\refconst{PMIX_SUCCESS} is returned.')),
            'pylabel': (1, True, lambda a: ''),
            'refpy': (1, True, lambda a: self.secref('appB:' + a[0], self.lit(a[0]))),
            'versionMarker': (1, True, lambda a: ''),
            'versionMarkerProvisional': (1, True, lambda a: ''),
            'pasteSignature': (1, True, lambda a: self.manref(a[0])),
            # generated by the pre-pass
            'pmixattrhead': (2, True, lambda a: self.attrhead(a[0], a[1])),
            'pmixconsthead': (2, True, lambda a: self.consthead(a[0], a[1])),
        }
        for m in ('small', 'large', 'centering', 'sigspace', 'noindent',
                  'baselineskip', 'textwidth', 'textheight', 'linewidth',
                  'newline', 'allowbreak', 'hfill', 'divider', 'provisionalMarker',
                  'begingroup', 'endgroup', 'clearpage', 'newpage', 'medskip',
                  'smallskip', 'bigskip'):
            self.macros[m] = (0, None, lambda a: '')
        for m in ('hspace', 'vspace'):
            self.macros[m] = (1, True, lambda a: '')

    # -- markup helpers -------------------------------------------------------
    #
    # Generated markup is bracketed by \x01 .. \x02 so that finish() can
    # separate it from adjacent word characters, which RST requires.

    @staticmethod
    def mark(s):
        return f'\x01{s}\x02'

    def lit(self, s):
        return self.mark(f'``{s}``') if s else ''

    def manref(self, name):
        if name not in self.man:
            alias = None
            if re.match(r'^pmix_server_\w+_fn_t$', name):
                alias = 'pmix_server_module_t'
            m = re.match(r'^PMIX_([A-Z0-9_]+?)_(STATIC_INIT|CONSTRUCT|DESTRUCT|CREATE|FREE|RELEASE|LOAD)$', name)
            if m:
                alias = 'pmix_' + m.group(1).lower() + '_t'
            if alias in self.man:
                sect, page = self.man[alias]
                return self.mark(f':ref:`{name} <man{sect}-{page}>`')
        if name in self.man:
            sect, page = self.man[name]
            return self.mark(f':ref:`{name}({sect}) <man{sect}-{page}>`')
        self.missing_man[name] += 1
        return self.lit(name)

    def termref(self, term):
        if term.lower() in self.glossary:
            return self.mark(f':term:`{term}`')
        return self.mark(f'*{term}*')

    def attrref(self, name):
        if name in self.attributes:
            return self.mark(f':pmix:attr:`{name}`')
        self.warnings[f'attribute {name} is not in the headers: left as literal'] += 1
        return self.lit(name)

    def attrhead(self, name, typ):
        dep = ' (deprecated)' if name in self.deprecated else ''
        typ = typ.replace('*', '\\*')
        return self.attrref(name) + (f' ({typ})' if typ else '') + dep

    def consthead(self, name, value):
        dep = ' (deprecated)' if name in self.deprecated else ''
        value = value.replace('*', '\\*')
        return self.lit(name) + (f' ({value})' if value else '') + dep

    def secref(self, label, text=None):
        if label in self.labels:
            target = self.labels[label]
            if text and target.startswith('\x01:ref:`std-'):
                anchor = target[len('\x01:ref:`'):-2]
                return self.mark(f':ref:`{text} <{anchor}>`')
            return target
        self.warnings[f'unresolved reference \\ref{{{label}}}'] += 1
        return text or self.lit(label)

    def emph(self, a):
        # RST cannot nest inline markup: leave already-marked text alone
        return a[0] if '\x01' in a[0] or not a[0].strip() else self.mark(f'*{a[0].strip()}*')

    def strong(self, a):
        return a[0] if '\x01' in a[0] or not a[0].strip() else self.mark(f'**{a[0].strip()}**')

    # -- inline driver ------------------------------------------------------

    def inline(self, s):
        out = []
        i = 0
        while i < len(s):
            c = s[i]
            if c != '\\':
                if c == '~':
                    out.append(' ')
                elif c in '*|':
                    out.append('\\' + c)
                elif c == '_' and not (i + 1 < len(s) and (s[i + 1].isalnum() or s[i + 1] == '_')):
                    out.append('\\_')
                elif c in '{}':
                    pass            # grouping braces
                else:
                    out.append(c)
                i += 1
                continue
            m = re.match(r'\\([a-zA-Z]+)\*?', s[i:])
            if not m:
                # escaped character: \_ \{ \} \% \& \# \\ (line break)
                nxt = s[i + 1:i + 2]
                if nxt == '\\':
                    out.append(' ')
                elif nxt == '_':
                    out.append('\\_' if not (i + 2 < len(s) and s[i + 2].isalnum()) else '_')
                elif nxt in '*|':
                    out.append('\\' + nxt)
                else:
                    out.append(nxt)
                i += 2
                continue
            name = m.group(1)
            j = i + m.end()
            if name == 'hyperref':
                opt, args, j = parse_args(s, j, 1, optional=True)
                text = self.inline(args[0]) if args else ''
                out.append(self.secref(opt, text) if opt else text)
                i = j
                continue
            if name not in self.macros:
                self.warnings[f'unknown macro \\{name}: dropped'] += 1
                i = j
                continue
            nargs, raw, fn = self.macros[name]
            _, args, j = parse_args(s, j, nargs)
            if raw is True:
                args = [latex_unescape(a) for a in args]
            elif raw is None:
                args = [latex_unescape(a) if k == 0 and name in ('href', 'refsection')
                        else self.inline(a) for k, a in enumerate(args)]
            else:
                args = [self.inline(a) for a in args]
            while len(args) < nargs:
                args.append('')
            out.append(fn(args))
            i = j
        return ''.join(out)

    def convert(self, s):
        """Convert a run of LaTeX text (a paragraph) to RST."""
        s = s.replace('``', '"').replace("''", '"').replace('`', "'")
        return self.finish(self.inline(s))

    @staticmethod
    def finish(s):
        s = s.replace('---', ' \x03 ')
        s = re.sub(r'(?<=[\w)])\x01', r'\\ ', s)
        s = re.sub(r'\x02(?=[\w(])', r'\\ ', s)
        s = s.replace('\x01', '').replace('\x02', '').replace('\x03', '|mdash|')
        s = s.replace('--', '\u2013')
        return re.sub(r'[ \t]+', ' ', s)

###########################################################################
# Pre-pass: declarations, figures and code imports become simple lines
###########################################################################

DECL_ITEM_RE = re.compile(
    r'\\(declareAttribute(?:Provisional|DEP|RM)?'
    r'|pasteAttributeItemBegin|pasteAttributeItemEnd|pasteAttributeItem'
    r'|declareconstitemvalue(?:Provisional|DEP|RM)?'
    r'|declareconstitem(?:Provisional|DEP|RM)?'
    r'|declareEnvar(?:Provisional|DEP|RM)?)(?![a-zA-Z])')
CONST_END_RE = re.compile(r'\\(declareconstitem|declareEnvar)|\\end\{constantdesc\}|\n\s*\n')


def prepass(conv, text):
    text = prepass_decls(conv, text)
    text = figures(conv, text)
    return code_imports(conv, text)


def _item(out, head, desc):
    """An item for a declaration: inline if it already sits in an \\item."""
    if re.search(r'\\item\s*$', ''.join(out[-1:])):
        out.append(f'{head} --- {desc}')
    else:
        out.append(f'\n\\begin{{pmixlist}}\n\\item {head} --- {desc}\n\\end{{pmixlist}}\n')


def prepass_decls(conv, text):
    out = []
    i = 0
    while True:
        m = DECL_ITEM_RE.search(text, i)
        if not m:
            out.append(text[i:])
            break
        out.append(text[i:m.start()])
        name = m.group(1)
        j = m.end()
        removed = name.endswith('RM')
        if name.startswith('declareAttribute'):
            _, (attr, _s, typ, desc), j = parse_args(text, j, 4)
            attr = latex_unescape(attr)
            if not removed:
                _item(out, f'\\pmixattrhead{{{attr}}}{{{typ}}}', prepass_decls(conv, desc))
        elif name == 'pasteAttributeItem':
            _, (attr,), j = parse_args(text, j, 1)
            attr = latex_unescape(attr)
            typ, desc = conv.attr_desc.get(attr, ('', ''))
            if attr in conv.attributes or attr in conv.attr_desc:
                _item(out, f'\\pmixattrhead{{{attr}}}{{{typ}}}', prepass_decls(conv, desc))
        elif name == 'pasteAttributeItemBegin':
            _, (attr,), j = parse_args(text, j, 1)
            attr = latex_unescape(attr)
            typ, _d = conv.attr_desc.get(attr, ('', ''))
            end = text.find('\\pasteAttributeItemEnd', j)
            body = text[j:end] if end >= 0 else ''
            j = end + len('\\pasteAttributeItemEnd') if end >= 0 else j
            _item(out, f'\\pmixattrhead{{{attr}}}{{{typ}}}', prepass_decls(conv, body.strip()))
        elif name == 'pasteAttributeItemEnd':
            pass
        else:
            # constants and envars: name, optional value, then a
            # description running to the next declaration
            nargs = 2 if name.startswith('declareconstitemvalue') else 1
            _, args, j = parse_args(text, j, nargs)
            const = latex_unescape(args[0]) if args else '?'
            value = latex_unescape(args[1]) if len(args) > 1 else ''
            e = CONST_END_RE.search(text, j)
            end = e.start() if e else len(text)
            desc = ' '.join(text[j:end].split())
            j = end
            if not removed:
                _item(out, f'\\pmixconsthead{{{const}}}{{{value}}}', desc)
        i = j
    text = ''.join(out)
    # one list, not one per item
    text = re.sub(r'\\end\{pmixlist\}\s*\\begin\{pmixlist\}', '', text)
    text = re.sub(r'\\(begin|end)\{constantdesc\}', '', text)
    return text


FIG_RE = re.compile(r'\\begin\{(figure\*?|subfigure)\}.*?\\end\{\1\}', re.S)


def figures(conv, text):
    def repl(m):
        block = m.group(0)
        if m.group(1) == 'subfigure':
            return block
        subs = re.findall(r'\\begin\{subfigure\}.*?\\end\{subfigure\}', block, re.S)
        if subs:
            # one figure per subfigure, each with its own caption and
            # label; the outer label goes on the first
            outer = LABEL_RE.findall(re.sub(r'\\begin\{subfigure\}.*?\\end\{subfigure\}', '', block, flags=re.S))
            lines = []
            for n, sub in enumerate(subs):
                img = re.search(r'\\includegraphics(?:\[[^]]*\])?\{([^}]+)\}', sub).group(1)
                c = re.search(r'\\caption\{', sub)
                cap = parse_group(sub, c.end() - 1)[0] if c else ''
                lab = LABEL_RE.search(sub)
                labels = ([outer[0]] if outer and n == 0 else []) + ([lab.group(1)] if lab else [])
                lines.append(f'\\pmixfigure{{{img}}}{{{cap}}}{{{",".join(labels)}}}')
            return '\n' + '\n'.join(lines) + '\n'
        imgs = re.findall(r'\\includegraphics(?:\[[^]]*\])?\{([^}]+)\}', block)
        cap = ''
        caps = list(re.finditer(r'\\caption\{', block))
        if caps:
            cap, _ = parse_group(block, caps[-1].end() - 1)
        labs = list(LABEL_RE.finditer(block))
        lab = labs[-1] if labs else None
        lines = []
        for n, img in enumerate(imgs):
            last = n == len(imgs) - 1
            lines.append(f'\\pmixfigure{{{img}}}{{{cap if last else ""}}}'
                         f'{{{lab.group(1) if lab and last else ""}}}')
        return '\n' + '\n'.join(lines) + '\n'
    return FIG_RE.sub(repl, text)


def code_imports(conv, text):
    def repl(m):
        path = os.path.join(conv.stddir, m.group(1))
        try:
            with open(path) as fp:
                code = fp.read()
        except OSError:
            conv.warnings[f'code import {m.group(1)} not found (run bin/process-example.py)'] += 1
            return ''
        lang = 'python' if '.py' in path else 'c'
        return '\n\\begin{codepar' + lang + '}\n' + code.rstrip('\n') + '\n\\end{codepar}\n'
    return re.sub(r'\\pmixCodeImportC(?:\[[^]]*\])?\{([^}]+)\}', repl, text)

###########################################################################
# Block conversion
###########################################################################

ADMONITIONS = {
    'notestart': ('note', None), 'noteend': None,
    'rationalestart': ('admonition', 'Rationale'), 'rationaleend': None,
    'adviceuserstart': ('admonition', 'Advice to users'), 'adviceuserend': None,
    'adviceimplstart': ('admonition', 'Implementation note'),
    'adviceimplend': None,
    'advicermstart': ('admonition', 'Advice to host environments'),
    'advicermend': None,
    'reqattrstart': ('rubric', 'Attributes supported by the PMIx library'),
    'reqattrend': None,
    'optattrstart': ('rubric', 'Attributes requiring host environment support'),
    'optattrend': None,
}
DROP = {'noteheader', 'cspecificstart', 'cspecificend', 'pyspecificstart',
        'pyspecificend', 'returnstart', 'returnend', 'divider', 'begingroup',
        'endgroup', 'centering', 'clearpage', 'newpage', 'noindent',
        'summary', 'format', 'descr', 'comments'}
LISTS = {'itemize': '*', 'compactitemize': '*', 'compactitem': '*',
         'pmixlist': '*', 'enumerate': '#.', 'alphaenum': '#.',
         'compactalphaenum': '#.', 'description': '*'}
IGNORED_ENVS = {'center', 'small', 'landscape', 'adjustwidth', 'flushleft',
                'subfigure', 'minipage'}


def convert_section_text(conv, text, base_indent=0):
    """Convert the body text of one section to RST lines."""
    lines = text.splitlines()
    out = []
    para = []
    stack = [{'kind': 'top', 'indent': base_indent}]

    def cur_indent():
        return stack[-1]['indent']

    def emit(line=''):
        out.append(line.rstrip())

    def blank():
        if out and out[-1] != '':
            out.append('')

    def flush():
        if not para:
            return
        ctx = stack[-1]
        text = conv.convert(' '.join(p.strip() for p in para)).strip()
        para.clear()
        if not text:
            return
        ind = ' ' * ctx['indent']
        first = ind
        if ctx.get('tight'):
            ctx['tight'] = False
        elif ctx.get('prefix'):
            first = ' ' * ctx['base'] + ctx['prefix'] + ' '
            ctx['prefix'] = None
            blank()
        else:
            blank()
        for ln in textwrap.wrap(text, WIDTH, initial_indent=first,
                                subsequent_indent=ind, break_on_hyphens=False,
                                break_long_words=False):
            emit(ln)
        blank()

    i = 0
    while i < len(lines):
        line = lines[i].strip()
        i += 1

        if line == '':
            flush()
            continue

        m = re.match(r'^\\begin\{(\w+\*?)\}(\[[^]]*\])?(\{[^}]*\})*\s*$', line)
        env = m.group(1) if m else None
        if env in LISTS:
            flush()
            stack.append({'kind': 'list', 'marker': LISTS[env],
                          'base': cur_indent(), 'indent': cur_indent(),
                          'glossary': None})
            continue
        m2 = re.match(r'^\\end\{(\w+\*?)\}\s*$', line)
        if m2 and m2.group(1) in LISTS:
            flush()
            if stack[-1]['kind'] == 'list':
                stack.pop()
            continue
        if (env in IGNORED_ENVS) or (m2 and m2.group(1) in IGNORED_ENVS):
            continue

        if line.startswith('\\item') and stack[-1]['kind'] == 'list':
            flush()
            ctx = stack[-1]
            rest = line[len('\\item'):]
            label = None
            if rest.startswith('['):
                label, k = parse_group(rest, 0, '[', ']')
                rest = rest[k:]
            rest = rest.strip()
            if ctx['glossary'] is None:
                ctx['glossary'] = bool(re.match(r'\\declareterm', rest))
                if ctx['glossary']:
                    blank()
                    emit(' ' * ctx['base'] + '.. glossary::')
                    blank()
            if ctx['glossary']:
                tm = re.match(r'\\declareterm(?:Alt|Idx)?\{([^}]+)\}', rest)
                term = tm.group(1) if tm else '??'
                blank()
                emit(' ' * (ctx['base'] + 3) + term)
                ctx['indent'] = ctx['base'] + 6
                ctx['prefix'] = None
                ctx['tight'] = True
            else:
                ctx['indent'] = ctx['base'] + len(ctx['marker']) + 1
                ctx['prefix'] = ctx['marker']
            if label:
                rest = f'\\textbf{{{label}}} --- ' + rest
            if rest:
                para.append(rest)
            continue

        m = re.match(r'^\\begin\{(codepar\w*|verbatim)\}', line)
        if m:
            flush()
            lang = {'codeparpython': 'python', 'verbatim': 'text'}.get(m.group(1))
            ind = ' ' * cur_indent()
            blank()
            emit(f'{ind}.. code-block:: {lang}')
            blank()
            code = []
            while i < len(lines) and not re.match(r'^\s*\\end\{(codepar|verbatim)\}', lines[i]):
                code.append(lines[i])
                i += 1
            i += 1
            code = textwrap.dedent('\n'.join(code)).splitlines()
            if lang is None:
                joined = '\n'.join(code)
                if re.search(r'^\s*(\\?\$|shell\$)', joined, re.M):
                    lang = 'text'
                elif re.search(r'^\s*(from \w+ import|import \w+|def \w+\(.*\):)', joined, re.M):
                    lang = 'python'
                else:
                    lang = 'c'
            out[-2] = f'{ind}.. code-block:: {lang}'
            for c in code:
                if m.group(1) != 'verbatim':
                    c = c.replace('\\_', '_').replace('\\{', '{').replace('\\}', '}') \
                         .replace('\\\\', '').replace('\\&', '&').replace('\\%', '%') \
                         .replace('\\$', '$').replace('\\#', '#')
                    c = re.sub(r'\\hspace\*?\{[^}]*\}', '    ', c)
                emit(f'{ind}   {c}' if c.strip() else '')
            blank()
            continue

        if line.startswith('\\begin{longtable}') or line.startswith('\\begin{tabular}'):
            flush()
            body = []
            while i < len(lines) and not re.match(r'^\s*\\end\{(longtable|tabular)\}', lines[i]):
                body.append(lines[i])
                i += 1
            i += 1
            emit_table(conv, '\n'.join(body), cur_indent(), emit, blank)
            continue

        m = re.match(r'^\\pmixfigure\{([^}]*)\}\{(.*)\}\{([^}]*)\}$', line)
        if m:
            flush()
            img = conv.image(m.group(1))
            ind = ' ' * cur_indent()
            blank()
            for lab in filter(None, m.group(3).split(',')):
                emit(f'{ind}.. _{rst_label(lab)}:')
            if m.group(3):
                blank()
            emit(f'{ind}.. figure:: /images/concepts/{img}')
            emit(f'{ind}   :align: center')
            if m.group(2):
                blank()
                emit(f'{ind}   ' + conv.convert(m.group(2)).strip())
            blank()
            continue

        m = re.match(r'^\\littleheader\{(.*)\}\s*$', line)
        if m:
            flush()
            blank()
            emit(' ' * cur_indent() + '.. rubric:: ' + conv.convert(m.group(1)).strip())
            blank()
            continue

        m = re.match(r'^\\([a-zA-Z]+)\s*(\{\})?\s*$', line)
        if m and m.group(1) in ADMONITIONS:
            flush()
            spec = ADMONITIONS[m.group(1)]
            if spec is None:
                if stack[-1]['kind'] == 'admonition':
                    stack.pop()
                continue
            directive, title = spec
            ind = ' ' * cur_indent()
            blank()
            emit(f'{ind}.. {directive}::' + (f' {title}' if title else ''))
            blank()
            if directive != 'rubric':
                stack.append({'kind': 'admonition', 'indent': cur_indent() + 3})
            continue
        if m and m.group(1) in DROP:
            continue

        para.append(line)

    flush()
    return out


def emit_table(conv, body, indent, emit, blank):
    body = re.sub(r'\\(hline|endhead|endfirsthead|endfoot|endlastfoot)', '', body)
    cap = ''
    c = re.search(r'\\caption\{', body)
    label = None
    if c:
        cap, end = parse_group(body, c.end() - 1)
        body = body[:c.start()] + body[end:]
    lab = LABEL_RE.search(body)
    if lab:
        label = lab.group(1)
        body = LABEL_RE.sub('', body)
    rows = [r for r in re.split(r'\\\\', body) if r.strip()]
    rows = [[conv.convert(cell.strip()).strip() for cell in re.split(r'(?<!\\)&', r)]
            for r in rows]
    ind = ' ' * indent
    blank()
    if label:
        emit(f'{ind}.. _{rst_label(label)}:')
        blank()
    emit(f'{ind}.. list-table:: ' + conv.convert(cap).strip())
    emit(f'{ind}   :header-rows: 1')
    blank()
    width = max(len(r) for r in rows)
    for r in rows:
        r = r + [''] * (width - len(r))
        for k, cell in enumerate(r):
            emit(f'{ind}   {"*" if k == 0 else " "} - {cell}')
    blank()

###########################################################################
# Whole-document conversion
###########################################################################

def convert_all(conv, outdir, imgdir):
    os.makedirs(outdir, exist_ok=True)
    os.makedirs(imgdir, exist_ok=True)
    conv.imgdir = imgdir

    # pass 1: trees, dropped sections, attribute descriptions, labels
    trees = []
    for tex, slug in CHAPTERS:
        with open(os.path.join(conv.stddir, tex)) as fp:
            text = strip_comments(fp.read())
        for m in re.finditer(r'\\declareAttribute(?:Provisional|DEP)?\{', text):
            _, args, _ = parse_args(text, m.end() - 1, 4)
            if len(args) == 4:
                conv.attr_desc.setdefault(latex_unescape(args[0]), (args[2], args[3]))
        trees.append((tex, slug, build_tree(slug, text)))

    used_anchors = set()
    for tex, slug, root in trees:
        for node in walk(root):
            if node.parent and node.parent.dropped:
                node.dropped = True
            body = '\n'.join(node.lines)
            defs = [latex_unescape(a or c) for _, a, c in DEFINES_RE.findall(body)]
            if defs and node.level >= 1 and not node.dropped:
                node.dropped = True
                node.defines = list(dict.fromkeys(defs))
            sect_body = re.sub(r'\\begin\{(figure\*?|longtable)\}.*?\\end\{\1\}', '', body, flags=re.S)
            labels = LABEL_RE.findall(sect_body) + \
                ['appB:' + x for x in re.findall(r'\\pylabel\{([^}]+)\}', body)]
            if node.dropped:
                anchor_node = node
                while anchor_node.parent and anchor_node.parent.dropped and not anchor_node.defines:
                    anchor_node = anchor_node.parent
                target = (conv.manref(anchor_node.defines[0]) if anchor_node.defines
                          else None)
                for lab in labels:
                    if target:
                        conv.labels[lab] = target
            else:
                if labels and node.level >= 0:
                    node.anchor = rst_label(labels[0])
                    # the Standard reuses a few labels: keep anchors unique
                    k = 2
                    while node.anchor in used_anchors:
                        node.anchor = rst_label(labels[0]) + f'-{k}'
                        k += 1
                    used_anchors.add(node.anchor)
                elif node.level == 0:
                    node.anchor = rst_label(f'chap-{slug}')
                for lab in labels:
                    if node.anchor:
                        conv.labels.setdefault(lab, Converter.mark(f':ref:`{node.anchor}`'))
            for lab in labels:
                if lab.startswith('attr:'):
                    conv.labels[lab] = conv.attrref(lab[5:])
                elif lab.startswith(('apifn:', 'struct:', 'sig:')):
                    conv.labels[lab] = conv.manref(lab.split(':', 1)[1])
    # labels on figures and tables are emitted where they are drawn
    for tex, slug, root in trees:
        with open(os.path.join(conv.stddir, tex)) as fp:
            text = fp.read()
        for blk in re.findall(r'\\begin\{(?:figure\*?|longtable)\}.*?\\end\{(?:figure\*?|longtable)\}',
                              text, re.S):
            for lab in LABEL_RE.findall(blk):
                conv.labels[lab] = Converter.mark(f':ref:`{rst_label(lab)}`')
    # the terms chapter was converted by hand: it has one label
    conv.labels['chap:terms'] = Converter.mark(':ref:`std-chap-terms`')
    conv.missing_man.clear()

    # pass 2: write the chapters
    written = []
    for tex, slug, root in trees:
        if slug in ALREADY_CONVERTED:
            continue
        out = []
        for node in walk(root):
            if node.level < 0:
                body = '\n'.join(node.lines)
                if body.strip():
                    out.extend(convert_section_text(conv, prepass(conv, body)))
                continue
            if node.dropped and not node.defines:
                continue
            title = conv.convert(node.title).strip()
            title = re.sub(r'\s*\\?\(Provisional\\?\)\s*$', '', title)
            if out and out[-1] != '':
                out.append('')
            if node.anchor:
                out.extend(['', f'.. _{node.anchor}:', ''])
            out.extend([title, UNDERLINE[node.level] * max(len(title), 3), ''])
            if node.dropped:
                refs = ', '.join(conv.convert(f'\\refapi{{{d}}}') for d in node.defines)
                out.extend([f'See {refs}.', ''])
                continue
            out.extend(convert_section_text(conv, prepass(conv, '\n'.join(node.lines))))
        text = '\n'.join(out)
        text = re.sub(r'\n{3,}', '\n\n\n', text).strip('\n') + '\n'
        with open(os.path.join(outdir, f'{slug}.rst'), 'w') as fp:
            fp.write(text)
        written.append(slug)
    return written


def _image(conv, ref):
    """Copy or convert a figure into the docs image directory."""
    base = os.path.join(conv.stddir, ref)
    cands = [base] if os.path.splitext(ref)[1] else \
        [base + ext for ext in ('.png', '.jpg', '.pdf')]
    src = next((c for c in cands if os.path.exists(c)), None)
    if not src:
        conv.warnings[f'figure {ref} not found'] += 1
        return os.path.basename(ref) + '.png'
    name, ext = os.path.splitext(os.path.basename(src))
    if ext == '.pdf':
        dst = name + '.png'
        if not os.path.exists(os.path.join(conv.imgdir, dst)):
            # pdftoppm (poppler) honors the page's crop box and rotation
            subprocess.run(['pdftoppm', '-png', '-r', '150', '-singlefile',
                            '-cropbox', src,
                            os.path.join(conv.imgdir, name)],
                           check=True, capture_output=True)
    else:
        dst = name + ext
        shutil.copy(src, os.path.join(conv.imgdir, dst))
    conv.images[ref] = dst
    return dst


Converter.image = _image

###########################################################################
# Availability block for man pages
###########################################################################

def availability(manpages, include_dir):
    """Add an AVAILABILITY section to each man page.

    It lists the symbols named in the page's summary line (the line after
    ".. include_body", up to the em dash) that the public headers
    define.  Pages that already have the section are left alone.
    """
    sys.path.insert(0, os.path.join(include_dir, '..', 'docs', '_ext'))
    import pmix_headers
    defined = pmix_headers.public_symbols(include_dir)
    added = 0
    for manpage in manpages:
        with open(manpage) as fp:
            text = fp.read()
        if 'pmix:availability::' in text:
            continue
        m = re.search(r'\.\. include_body\s*\n\s*\n(.*?)\|mdash\|', text, re.S)
        if not m:
            print(f'{manpage}: no summary line - skipped', file=sys.stderr)
            continue
        names = []
        for n in re.findall(r'`+([A-Za-z_][A-Za-z0-9_]*)`+', m.group(1)):
            if n in defined and n not in names:
                names.append(n)
            elif n not in defined:
                print(f'{manpage}: {n} is not in the public headers - not listed',
                      file=sys.stderr)
        if not names:
            continue
        block = ('AVAILABILITY\n------------\n\n.. pmix:availability::\n\n'
                 + ''.join(f'   {n}\n' for n in names) + '\n\n')
        for anchor in ('.. include:: /man/no-blocking', '.. seealso::'):
            i = text.find(anchor)
            if i >= 0:
                text = text[:i] + block + text[i:]
                break
        else:
            text = text.rstrip('\n') + '\n\n\n' + block.rstrip('\n') + '\n'
        with open(manpage, 'w') as fp:
            fp.write(text)
        added += 1
    print(f'availability added to {added} pages')

###########################################################################
# Attribute cross-references in a man page
###########################################################################

def attr_roles(manpage, headers):
    """Turn the attribute names that lead a list item into :pmix:attr:.

    Only names defined as attributes in the given headers are touched,
    and only in the item's lead (before the first |mdash|), so prose
    mentions and constants such as PMIX_RANK_WILDCARD are left alone.
    """
    attrs = set()
    for h in headers:
        with open(h) as fp:
            attrs.update(re.findall(r'^#define\s+(PMIX_\w+)\s+"pmix[^"]*"',
                                    fp.read(), re.M))
    with open(manpage) as fp:
        lines = fp.read().split('\n')
    changed = 0
    in_lead = False
    for n, line in enumerate(lines):
        if re.match(r'^\s*\* ``PMIX_', line):
            in_lead = True
        elif not line.strip():
            in_lead = False
        if not in_lead:
            continue
        lead, sep, tail = line.partition('|mdash|')

        def sub(m):
            nonlocal changed
            if m.group(1) in attrs:
                changed += 1
                return f':pmix:attr:`{m.group(1)}`'
            return m.group(0)
        lines[n] = re.sub(r'``(PMIX_\w+)``', sub, lead) + sep + tail
        if sep:
            in_lead = False
    with open(manpage, 'w') as fp:
        fp.write('\n'.join(lines))
    print(f'{manpage}: {changed} attribute references')

###########################################################################

def main():
    ap = argparse.ArgumentParser(description='LaTeX PMIx Standard to OpenPMIx docs')
    ap.add_argument('--std', required=True,
                    help='clone of the LaTeX PMIx Standard, with its tags')
    sub = ap.add_subparsers(dest='mode', required=True)
    h = sub.add_parser('harvest')
    h.add_argument('-o', '--output', required=True)
    b = sub.add_parser('baseline')
    b.add_argument('--tag', default='v5.0', help='last published Standard')
    b.add_argument('--docs', required=True, help='OpenPMIx docs directory')
    b.add_argument('--changes',
                   help='where to write the symbols master changed since --tag')
    b.add_argument('--workdir', required=True, help='scratch directory')
    c = sub.add_parser('convert-all')
    c.add_argument('--docs', required=True, help='OpenPMIx docs directory')
    a = sub.add_parser('availability')
    a.add_argument('manpage', nargs='+')
    a.add_argument('--include', required=True, help='OpenPMIx include directory')
    r = sub.add_parser('attr-roles')
    r.add_argument('manpage', nargs='+')
    r.add_argument('--header', action='append', required=True)
    args = ap.parse_args()

    if args.mode == 'harvest':
        data = harvest(args.std)
        with open(args.output, 'w') as fp:
            json.dump(data, fp, indent=1, sort_keys=True)
        for k in sorted(data):
            print(f"{k:12} {len(data[k]):4} declared")
    elif args.mode == 'baseline':
        docs = os.path.abspath(args.docs)
        os.makedirs(os.path.join(docs, 'standard'), exist_ok=True)
        baseline(args.std, args.tag, os.path.join(docs, 'standard', 'baseline.txt'),
                 args.changes, os.path.join(docs, '..', 'include'), args.workdir)
    elif args.mode == 'convert-all':
        docs = os.path.abspath(args.docs)
        conv = Converter(args.std, os.path.join(docs, 'man'),
                         os.path.join(docs, '..', 'include'))
        written = convert_all(conv, os.path.join(docs, 'concepts'),
                              os.path.join(docs, 'images', 'concepts'))
        print(f"wrote {len(written)} chapters: {' '.join(written)}")
        print(f"{len(conv.images)} figures")
        for w, n in sorted(conv.warnings.items()):
            print(f"warning: {w}" + (f" (x{n})" if n > 1 else ''), file=sys.stderr)
        if conv.missing_man:
            print(f"no man page for {len(conv.missing_man)} referenced names: "
                  + ' '.join(sorted(conv.missing_man)), file=sys.stderr)
    elif args.mode == 'attr-roles':
        for m in args.manpage:
            attr_roles(m, args.header)
    else:
        availability(args.manpage, args.include)


if __name__ == '__main__':
    main()
