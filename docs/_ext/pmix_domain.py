# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# A small Sphinx domain for the PMIx documentation.
#
# It supplies what the man pages cannot express in plain RST:
#
#   .. pmix:attribute-catalog:: ../include/pmix_common.h.in
#      :deprecated: ../include/pmix_deprecated.h
#
#       Builds the attribute reference straight from the headers, so the
#       name, string value, type and description of every attribute come
#       from the one place they are already maintained.
#
#   :pmix:attr:`PMIX_TIMEOUT`
#
#       Links to that attribute's catalog entry.  An attribute that is
#       not in the headers is a build warning, so a typo or a removed
#       attribute in a man page fails the -W build.
#
#   .. pmix:availability::
#
#      PMIx_Get
#      PMIx_Get_nb
#
#       Lists the symbols a page documents.  Each is shown with the
#       first release that contained it, or as not yet released, and
#       flagged if it is deprecated.  Renders as a short list on the page
#       and feeds the index below.
#
#   .. pmix:availability-index::
#
#       Every symbol listed by a pmix:availability directive, grouped by
#       the release that introduced it.
#
#   .. pmix:adr:: 0002
#
#       The header of an Architecture Decision Record: its status and
#       the symbols it adds to or deprecates in the PMIx Standard.  See
#       pmix_standard.py for the format.
#
#   :pmix:adr:`0002`
#
#       Links to that ADR.
#
#   .. pmix:proposed:: 0002
#
#       Text describing a change that ADR 0002 proposes.  Marked as
#       pending in the library documentation; left out of the standalone
#       Standard until the committee accepts the ADR.
#
#   .. pmix:standard-index:: agenda | backlog | history
#
#       ADRs before the committee; public symbols not in the Standard
#       and in no ADR; and the Standard's contents by version.
#
# Every symbol shown with its release is also shown with its status in
# the PMIx Standard (pmix_standard.py).  Setting pmix_standard_build to
# 'ratified' (or 'draft', which also takes in what is ready for vote)
# builds the standalone Standard: what is not in it is left out of the
# attribute catalog, the AVAILABILITY lists, and the attribute lists of
# every page, and references to the pages left out become plain text.
#
# Where the facts come from:
#
#   - release:     docs/availability.txt, generated from the git release
#                  tags by docs/update-availability.py.  A symbol missing
#                  from it is not yet released - or, when building a
#                  release (pmix_release set in conf.py), new in it.
#   - deprecated:  defined in pmix_deprecated.h.
#   - exists:      defined in a public header (pmix_headers.py).
#   - Standard:    docs/standard/baseline.txt and the ADRs
#                  (pmix_standard.py).

import os
import re

from docutils import nodes
from docutils.parsers.rst import directives
from docutils.statemachine import StringList

from sphinx import addnodes
from sphinx.directives import ObjectDescription
from sphinx.domains import Domain, ObjType
from sphinx.roles import XRefRole
from sphinx.util import logging
from sphinx.util.docutils import SphinxDirective
from sphinx.util.nodes import make_refnode, nested_parse_with_titles

import pmix_headers
import pmix_standard

logger = logging.getLogger(__name__)

UNRELEASED = 'unreleased'


def attr_anchor(name):
    return f'pmix-attr-{name}'


def api_anchor(name):
    return f'pmix-avail-{name}'


def rst_escape(text):
    # Header comments are plain text: keep RST from reading *, `, |
    # or a trailing _ as markup.
    return re.sub(r'([\\*`|_])', r'\\\1', text)

###########################################################################
# Facts about symbols, loaded once per build
###########################################################################

class SymbolInfo:

    def __init__(self, app):
        include = os.path.normpath(os.path.join(app.srcdir,
                                                app.config.pmix_include_dir))
        avail = os.path.join(app.srcdir, app.config.pmix_availability_file)
        self.files = [os.path.join(include, h) for h in pmix_headers.PUBLIC_HEADERS] \
            + [avail]
        self.defined = pmix_headers.public_symbols(include)
        self.deprecated = pmix_headers.deprecated_symbols(include)
        self.versions = pmix_headers.read_versions(avail)
        self.this_release = app.config.pmix_release
        self.standard = pmix_standard.Standard(app.srcdir,
                                               app.config.pmix_standard_baseline,
                                               app.config.pmix_adr_dir)
        self.files += self.standard.files()
        self.mode = app.config.pmix_standard_build     # None, 'ratified', 'draft'
        if self.mode not in (None, 'ratified', 'draft'):
            raise ValueError(f'pmix_standard_build: {self.mode!r}')

    def included(self, name):
        """Does name belong in the document being built?"""
        if self.mode is None:
            return True
        return self.standard.status(name).ready(draft=self.mode == 'draft')

    def release(self, name):
        """First release containing name, or UNRELEASED."""
        if name in self.versions:
            return self.versions[name]
        return self.this_release or UNRELEASED

    def describe(self, name):
        """Short text: 'first released in v1.0.0', 'not yet released'."""
        rel = self.release(name)
        if rel == UNRELEASED:
            return 'not yet released'
        return f'first released in v{rel}'


def std_parts(info, name, short=False):
    """[(text, ADR or None)] describing name's place in the Standard.

    The ADR, where there is one, is shown as a link after its text."""
    st = info.standard.status(name)
    parts = []
    if st.in_standard:
        parts.append((f'Standard v{st.version}' if short
                      else f'in the Standard since v{st.version}', None))
        if st.deprecated is not None:
            ver = f' v{st.deprecated}' if st.deprecated else ''
            parts.append(('deprecated' if short else
                          f'deprecated by the Standard{ver}', None))
    else:
        adr = st.pending_add()
        if adr is None:
            parts.append(('not in the Standard', None))
        elif adr.status == 'ready-for-vote':
            parts.append(('ready for vote' if short else
                          'not yet in the Standard; ready for vote in', adr))
        else:
            parts.append(('proposed' if short else
                          'not in the Standard; proposed in', adr))
    adr = st.pending_deprecation()
    if adr is not None and not short:
        verb = 'ready for vote' if adr.status == 'ready-for-vote' else 'proposed'
        parts.append((f'deprecation {verb} in', adr))
    return parts


def adr_xref(env, adr):
    """A link to an ADR, resolved by the domain."""
    node = addnodes.pending_xref('', nodes.Text(adr.label), refdomain='pmix',
                                 reftype='adr', reftarget=adr.number,
                                 refexplicit=True, refwarn=True)
    node['refdoc'] = env.docname
    return node


def append_std(env, para, name, short=False):
    for i, (text, adr) in enumerate(std_parts(symbols(env), name, short)):
        para += nodes.Text(('; ' if i else '') + text)
        if adr is not None:
            para += nodes.Text(' ')
            para += adr_xref(env, adr)


def symbols(env):
    return env.app.pmix_symbols


def note_sources(env):
    for f in symbols(env).files:
        env.note_dependency(f)

###########################################################################
# Attributes
###########################################################################

class PMIxAttribute(ObjectDescription):
    """One catalog entry.  Normally generated by the catalog directive."""

    has_content = True
    required_arguments = 1
    option_spec = {
        'string': directives.unchanged,
        'type': directives.unchanged,
    }

    def handle_signature(self, sig, signode):
        name = sig.strip()
        info = symbols(self.env)
        signode += addnodes.desc_name(name, name)
        if 'string' in self.options:
            s = f'  "{self.options["string"]}"'
            signode += addnodes.desc_annotation(s, s)
        if 'type' in self.options:
            t = f'  ({self.options["type"]})'
            signode += addnodes.desc_annotation(t, t)
        if info.mode is None:
            rel = info.release(name)
            note = 'not yet released' if rel == UNRELEASED else f'v{rel}'
            if name in info.deprecated:
                note += ', deprecated'
            note += '; '
        else:
            note = ''
        note += ', '.join(t for t, _ in std_parts(info, name, short=True))
        signode += addnodes.desc_annotation(f'  [{note}]', f'  [{note}]')
        return name

    def add_target_and_index(self, name, sig, signode):
        anchor = attr_anchor(name)
        signode['ids'].append(anchor)
        domain = self.env.get_domain('pmix')
        if name in domain.attributes:
            other = domain.attributes[name][0]
            logger.warning(f'duplicate PMIx attribute {name} '
                           f'(also in {other})', location=signode)
        domain.attributes[name] = (self.env.docname, anchor)
        self.indexnode['entries'].append(
            ('single', f'{name} (attribute)', anchor, '', None))


def parse_header(path):
    """Yield ('section', title) and ['attr', name, string, desc]."""
    with open(path) as fp:
        lines = fp.read().splitlines()

    # Attributes live between these two markers in pmix_common.h.in.
    start = next((i for i, l in enumerate(lines)
                  if 'define a set of "standard" PMIx attributes' in l), 0)
    end = next((i for i, l in enumerate(lines)
                if 'PROCESS STATE DEFINITIONS' in l), len(lines))

    define = re.compile(r'^#define\s+(PMIX_\w+)\s+"([^"]*)"\s*(?://\s*(.*))?$')
    cont = re.compile(r'^\s+//\s?(.*)$')
    i = start + 1
    current = None
    while i < end:
        line = lines[i]
        i += 1
        if line.startswith('/*'):
            # a section comment, possibly spanning several lines
            text = line
            while '*/' not in text and i < end:
                text += ' ' + lines[i].strip()
                i += 1
            text = re.sub(r'^/\*+|\*+/$', '', text.strip()).strip(' *')
            if current is not None:
                yield current
                current = None
            yield ('section', text)
            continue
        m = define.match(line)
        if m:
            if current is not None:
                yield current
            current = ['attr', m.group(1), m.group(2), m.group(3) or '']
            continue
        m = cont.match(line)
        if m and current is not None:
            current[3] += ' ' + m.group(1).strip()
            continue
        if current is not None:
            yield current
            current = None
    if current is not None:
        yield current


def parse_header_all(path):
    """Every attribute define in a file (pmix_deprecated.h has no markers)."""
    define = re.compile(r'^#define\s+(PMIX_\w+)\s+"(pmix[^"]*)"\s*(?://\s*(.*))?$')
    with open(path) as fp:
        for line in fp:
            m = define.match(line.rstrip())
            if m:
                yield ('attr', m.group(1), m.group(2), m.group(3) or '')


def section_title(text):
    # "query keys - value type shown is the ..." -> "Query keys"
    title = re.split(r' - |;|\(|:|\. ', text)[0].strip().rstrip('.')
    return title[:1].upper() + title[1:]


def split_type(desc):
    m = re.match(r'^\s*\(([^)]*)\)\s*(.*)$', desc)
    if m:
        return m.group(1).strip(), m.group(2).strip()
    return None, desc.strip()


class PMIxAttributeCatalog(SphinxDirective):

    required_arguments = 1
    option_spec = {'deprecated': directives.unchanged}

    def run(self):
        note_sources(self.env)
        header = os.path.normpath(os.path.join(self.env.srcdir, self.arguments[0]))
        deprecated = {}
        if 'deprecated' in self.options:
            dep = os.path.normpath(os.path.join(self.env.srcdir,
                                                self.options['deprecated']))
            for item in parse_header_all(dep):
                deprecated[item[1]] = item

        info = symbols(self.env)
        out = []
        pending = []        # entries of the current section
        title = None
        seen = set()
        used_titles = set()

        def emit_section():
            if not any(info.included(p[0]) for p in pending):
                pending.clear()
                return
            t = section_title(title or 'General attributes')
            if t in used_titles and title and ' - ' in title:
                # e.g. "session operational attributes - called by RTE"
                t += f' ({title.split(" - ", 1)[1].strip()})'
            used_titles.add(t)
            out.extend([t, '-' * len(t), ''])
            for name, string, desc in pending:
                if not info.included(name):
                    continue
                typ, text = split_type(desc)
                out.append(f'.. pmix:attribute:: {name}')
                out.append(f'   :string: {string}')
                if typ:
                    out.append(f'   :type: {typ}')
                out.append('')
                if text:
                    out.append('   ' + rst_escape(text))
                    out.append('')
            pending.clear()

        for item in parse_header(header):
            if item[0] == 'section':
                emit_section()
                title = item[1]
                continue
            _, name, string, desc = item
            if name in seen:
                continue
            seen.add(name)
            pending.append((name, string, desc))
        emit_section()

        rest = [d for n, d in deprecated.items() if n not in seen]
        if rest:
            title = 'Deprecated attributes'
            for _, name, string, desc in rest:
                pending.append((name, string, desc))
            emit_section()

        node = nodes.section()
        node.document = self.state.document
        nested_parse_with_titles(self.state, StringList(out, source=header), node)
        return node.children

###########################################################################
# Availability
###########################################################################

class availability_index(nodes.General, nodes.Element):
    pass


class PMIxAvailability(SphinxDirective):

    has_content = True

    def run(self):
        note_sources(self.env)
        info = symbols(self.env)
        domain = self.env.get_domain('pmix')
        items = nodes.bullet_list()
        targets = []
        for n, line in enumerate(self.content):
            parts = line.split()
            if not parts:
                continue
            location = (self.env.docname, self.content_offset + n + 1)
            if len(parts) != 1:
                logger.warning(f'bad pmix:availability line: {line!r} '
                               '(want one symbol name per line)', location=location)
                continue
            name = parts[0]
            if name not in info.defined:
                logger.warning(f'{name} is not defined in the public PMIx headers',
                               location=location, type='pmix', subtype='symbol')
            if not info.included(name):
                continue
            domain.availability[name] = (self.env.docname, api_anchor(name))
            targets.append(nodes.target('', '', ids=[api_anchor(name)]))

            para = nodes.paragraph()
            para += nodes.literal(name, name)
            para += nodes.Text(' — ')
            if info.mode is None:
                para += nodes.Text(f'{info.describe(name)}')
                if name in info.deprecated:
                    para += nodes.Text(' (')
                    para += nodes.emphasis('deprecated', 'deprecated')
                    para += nodes.Text(')')
                para += nodes.Text('; ')
            append_std(self.env, para, name)
            items += nodes.list_item('', para)
        return targets + [items]


class PMIxAvailabilityIndex(SphinxDirective):

    def run(self):
        note_sources(self.env)
        return [availability_index('')]


def process_availability_index(app, doctree, fromdocname):
    domain = app.env.get_domain('pmix')
    info = app.pmix_symbols
    for node in doctree.findall(availability_index):
        by_release = {}
        for name, (doc, anchor) in domain.availability.items():
            by_release.setdefault(info.release(name), []).append((name, doc, anchor))

        # newest first, with what is not yet released at the top
        def order(rel):
            return (1,) if rel == UNRELEASED else (0,) + pmix_headers.version_key(rel)

        content = []
        for rel in sorted(by_release, key=order, reverse=True):
            title = 'Not yet released' if rel == UNRELEASED else f'First released in v{rel}'
            content.append(nodes.rubric(text=title))
            blist = nodes.bullet_list()
            for name, doc, anchor in sorted(by_release[rel], key=lambda e: e[0].lower()):
                para = nodes.paragraph()
                para += make_refnode(app.builder, fromdocname, doc, anchor,
                                     nodes.literal(name, name))
                if name in info.deprecated:
                    para += nodes.Text(' (')
                    para += nodes.emphasis('deprecated', 'deprecated')
                    para += nodes.Text(')')
                blist += nodes.list_item('', para)
            content.append(blist)
        node.replace_self(content)

###########################################################################
# The PMIx Standard: ADRs, proposed text, and the generated lists
###########################################################################

STATUS_TEXT = {
    'proposed': 'Proposed - not yet ready for the committee',
    'ready-for-vote': 'Ready for vote',
    'rejected': 'Rejected by the committee',
    'withdrawn': 'Withdrawn',
    'superseded': 'Superseded',
}


def adr_status_text(adr):
    if adr.status == 'accepted':
        return f'Accepted into the PMIx Standard v{adr.standard}'
    return STATUS_TEXT.get(adr.status, str(adr.status))


class standard_list(nodes.General, nodes.Element):
    """Placeholder, filled in once every document has been read, so that
    the symbols in it can link to wherever they are documented."""


class PMIxADR(SphinxDirective):

    has_content = True
    required_arguments = 1
    option_spec = {
        'status': directives.unchanged_required,
        'standard': directives.unchanged,
        'proposed': directives.unchanged,
        'decided': directives.unchanged,
        'supersedes': directives.unchanged,
        'superseded-by': directives.unchanged,
    }

    def run(self):
        note_sources(self.env)
        info = symbols(self.env)
        lines = [f'.. pmix:adr:: {self.arguments[0]}'] \
            + [f'   :{k}: {v}' for k, v in self.options.items()] \
            + ['   ' + l for l in self.content]
        number, options, adds, deprecates, errors = pmix_standard.parse_adr_lines(lines)
        for e in errors:
            logger.warning(e, location=self.get_location())
        for name in adds + deprecates:
            if name not in info.defined:
                logger.warning(f'{name} is not defined in the public PMIx headers',
                               location=self.get_location(), type='pmix',
                               subtype='symbol')
        adr = info.standard.adr(number)
        if adr is None or adr.docname != self.env.docname:
            logger.warning(f'ADR {number} is not in {self.config.pmix_adr_dir}/ '
                           f'as {number}-*.rst', location=self.get_location())

        fields = nodes.field_list()

        def field(name, body):
            f = nodes.field()
            f += nodes.field_name(name, name)
            b = nodes.field_body()
            b += body if isinstance(body, nodes.Node) else nodes.paragraph(text=body)
            f += b
            fields.append(f)

        status = pmix_standard.ADR(None, None)
        status.options = options
        field('Status', nodes.paragraph('', '', nodes.strong(text=adr_status_text(status))))
        for key, label in (('proposed', 'Proposed'), ('decided', 'Decided'),
                           ('supersedes', 'Supersedes'),
                           ('superseded-by', 'Superseded by')):
            if options.get(key):
                field(label, options[key])
        result = [fields]
        for what, names in (('adds', adds), ('deprecates', deprecates)):
            if names:
                para = nodes.paragraph()
                verb = 'Adds to' if what == 'adds' else 'Deprecates in'
                para += nodes.strong(text=f'{verb} the Standard ({len(names)}):')
                result.append(para)
                node = standard_list('', kind='symbols', names=names, std=False)
                result.append(node)
        return result


class PMIxADRRole(XRefRole):
    innernodeclass = nodes.inline

    def process_link(self, env, refnode, has_explicit_title, title, target):
        if not has_explicit_title:
            title = f'ADR-{target}'
        return title, target


class PMIxProposed(SphinxDirective):
    """Text describing a change that an open ADR proposes."""

    has_content = True
    required_arguments = 1

    def run(self):
        note_sources(self.env)
        info = symbols(self.env)
        adr = info.standard.adr(self.arguments[0])
        if adr is None:
            logger.warning(f'pmix:proposed: no ADR {self.arguments[0]}',
                           location=self.get_location())
            return []
        if adr.status in ('rejected', 'withdrawn', 'superseded'):
            logger.warning(f'pmix:proposed: {adr.label} is {adr.status}; '
                           'remove the text', location=self.get_location())
        if adr.status == 'accepted' or (info.mode is None and adr.is_open()) \
                or (info.mode == 'draft' and adr.status == 'ready-for-vote'):
            pass
        else:
            return []
        body = nodes.container()
        self.state.nested_parse(self.content, self.content_offset, body)
        if adr.status == 'accepted':
            return body.children
        note = nodes.admonition(classes=['note'])
        title = nodes.title()
        title += nodes.Text('Proposed change, ')
        title += nodes.Text(f'{adr_status_text(adr).lower()}: ')
        title += adr_xref(self.env, adr)
        note += title
        note += body.children
        return [note]


class PMIxStandardIndex(SphinxDirective):

    required_arguments = 1

    def run(self):
        note_sources(self.env)
        kind = self.arguments[0]
        if kind not in ('agenda', 'backlog', 'history'):
            logger.warning(f'pmix:standard-index: unknown list {kind!r}',
                           location=self.get_location())
            return []
        return [standard_list('', kind=kind)]


def symbol_ref(app, fromdocname, name):
    """name as a literal, linked to where it is documented."""
    domain = app.env.get_domain('pmix')
    lit = nodes.literal(name, name)
    target = domain.attributes.get(name) or domain.availability.get(name)
    if target is None or app.builder.format == 'man':
        return lit
    return make_refnode(app.builder, fromdocname, target[0], target[1], lit)


def adr_ref(app, fromdocname, adr, text=None):
    text = text or adr.label
    if app.builder.format == 'man' or adr.docname not in app.env.all_docs:
        return nodes.inline(text=text)
    return make_refnode(app.builder, fromdocname, adr.docname, None,
                        nodes.inline(text=text))


def symbol_list(app, fromdocname, names, std=True):
    info = app.pmix_symbols
    blist = nodes.bullet_list()
    for name in sorted(names, key=str.lower):
        para = nodes.paragraph()
        para += symbol_ref(app, fromdocname, name)
        notes = []
        if info.mode is None and name in info.defined:
            rel = info.release(name)
            notes.append('not yet released' if rel == UNRELEASED else f'v{rel}')
            if name in info.deprecated:
                notes.append('deprecated')
        if std:
            st = info.standard.status(name)
            if st.deprecated is not None:
                notes.append('deprecated by the Standard'
                             + (f' v{st.deprecated}' if st.deprecated else ''))
        if notes:
            para += nodes.Text(f' ({", ".join(notes)})')
        blist += nodes.list_item('', para)
    return blist


def build_agenda(app, fromdocname):
    info = app.pmix_symbols
    out = []
    for status, heading in (('ready-for-vote', 'Ready for vote'),
                            ('proposed', 'In preparation')):
        adrs = [a for a in info.standard.adrs if a.status == status]
        out.append(nodes.rubric(text=heading))
        if not adrs:
            out.append(nodes.paragraph(text='None.'))
            continue
        blist = nodes.bullet_list()
        for adr in adrs:
            para = nodes.paragraph()
            title = adr.title or adr.label
            if not title.startswith(adr.label):
                title = f'{adr.label}: {title}'
            para += adr_ref(app, fromdocname, adr, title)
            counts = []
            if adr.adds:
                counts.append(f'adds {len(adr.adds)}')
            if adr.deprecates:
                counts.append(f'deprecates {len(adr.deprecates)}')
            if counts:
                para += nodes.Text(f' ({", ".join(counts)})')
            blist += nodes.list_item('', para)
        out.append(blist)
    return out


def build_backlog(app, fromdocname):
    """Current public symbols that are neither in the Standard nor in
    any open ADR, by release, newest first."""
    info = app.pmix_symbols
    by_release = {}
    for name in info.defined - info.deprecated:
        st = info.standard.status(name)
        if st.in_standard or st.pending_add():
            continue
        by_release.setdefault(info.release(name), []).append(name)

    def order(rel):
        return (1,) if rel == UNRELEASED else (0,) + pmix_headers.version_key(rel)

    total = sum(len(v) for v in by_release.values())
    out = [nodes.paragraph(text=f'{total} symbols.')]
    for rel in sorted(by_release, key=order, reverse=True):
        title = 'Not yet released' if rel == UNRELEASED else f'First released in v{rel}'
        out.append(nodes.rubric(text=f'{title} ({len(by_release[rel])})'))
        out.append(symbol_list(app, fromdocname, by_release[rel], std=False))
    return out


def build_history(app, fromdocname):
    """What each version of the Standard added, newest first."""
    info = app.pmix_symbols
    by_version, missing, ready = {}, [], []
    names = set(info.standard.baseline) | info.defined
    for name in names:
        st = info.standard.status(name)
        if not st.in_standard:
            if info.mode == 'draft' and st.ready(draft=True):
                ready.append(name)
            continue
        if name not in info.defined:
            missing.append(name)
            continue
        by_version.setdefault(st.version, []).append(name)
    out = []
    if ready:
        out.append(nodes.rubric(text=f'Ready for vote ({len(ready)})'))
        out.append(symbol_list(app, fromdocname, ready))
    for ver in sorted(by_version, key=pmix_standard.std_version_key, reverse=True):
        out.append(nodes.rubric(text=f'Added in the Standard v{ver} '
                                f'({len(by_version[ver])})'))
        out.append(symbol_list(app, fromdocname, by_version[ver]))
    if missing and info.mode is None:
        out.append(nodes.rubric(text=f'In the Standard, but not defined by the '
                                f'library ({len(missing)})'))
        out.append(symbol_list(app, fromdocname, missing))
    return out


def process_standard_lists(app, doctree, fromdocname):
    for node in list(doctree.findall(standard_list)):
        kind = node['kind']
        if kind == 'symbols':
            content = [symbol_list(app, fromdocname, node['names'], node['std'])]
        elif kind == 'agenda':
            content = build_agenda(app, fromdocname)
        elif kind == 'backlog':
            content = build_backlog(app, fromdocname)
        else:
            content = build_history(app, fromdocname)
        node.replace_self(content)

###########################################################################
# The standalone Standard
###########################################################################

def leading_attrs(item):
    """The attribute references an item starts with, as in
    "* PMIX_A / PMIX_B (bool) - ...", or None."""
    if isinstance(item, nodes.definition_list_item):
        para = item.next_node(nodes.term)
    else:
        para = item.next_node(nodes.paragraph)
    if para is None:
        return None
    names = []
    for child in para.children:
        if isinstance(child, addnodes.pending_xref) and child.get('refdomain') == 'pmix' \
                and child.get('reftype') == 'attr':
            names.append(child['reftarget'])
        elif isinstance(child, nodes.Text) and re.match(r'^\s*/?\s*$', str(child)):
            continue
        else:
            break
    return names or None


def drop_unstandardized(app, doctree):
    """Remove list items that describe attributes not in the Standard."""
    info = app.pmix_symbols
    if info.mode is None:
        return
    for item in list(doctree.findall(nodes.list_item)) \
            + list(doctree.findall(nodes.definition_list_item)):
        names = leading_attrs(item)
        if names and not any(info.included(n) for n in names):
            parent = item.parent
            parent.remove(item)
            if not parent.children:
                parent.parent.remove(parent)


def missing_reference(app, env, node, contnode):
    """In the standalone Standard, references to pages left out of it
    become plain text."""
    if app.pmix_symbols.mode is not None and node.get('refdomain') == 'std':
        return contnode
    return None

###########################################################################
# Domain
###########################################################################

class PMIxAttrRole(XRefRole):
    innernodeclass = nodes.literal


class PMIxDomain(Domain):
    name = 'pmix'
    label = 'PMIx'
    object_types = {'attribute': ObjType('attribute', 'attr')}
    directives = {
        'attribute': PMIxAttribute,
        'attribute-catalog': PMIxAttributeCatalog,
        'availability': PMIxAvailability,
        'availability-index': PMIxAvailabilityIndex,
        'adr': PMIxADR,
        'proposed': PMIxProposed,
        'standard-index': PMIxStandardIndex,
    }
    roles = {'attr': PMIxAttrRole(), 'adr': PMIxADRRole()}
    initial_data = {'attributes': {}, 'availability': {}}

    @property
    def attributes(self):
        return self.data['attributes']

    @property
    def availability(self):
        return self.data['availability']

    def clear_doc(self, docname):
        for key in ('attributes', 'availability'):
            for name, val in list(self.data[key].items()):
                if val[0] == docname:
                    del self.data[key][name]

    def merge_domaindata(self, docnames, otherdata):
        for key in ('attributes', 'availability'):
            for name, val in otherdata[key].items():
                if val[0] in docnames:
                    self.data[key][name] = val

    def resolve_xref(self, env, fromdocname, builder, typ, target, node, contnode):
        if typ == 'adr':
            adr = env.app.pmix_symbols.standard.adr(target)
            if adr is None:
                logger.warning(f'unknown ADR {target}', location=node,
                               type='pmix', subtype='adr')
                return contnode
            if builder.format == 'man' or adr.docname not in env.all_docs:
                return contnode
            return make_refnode(builder, fromdocname, adr.docname, None,
                                contnode, adr.label)
        if target in self.attributes:
            if builder.format == 'man':
                # a link has nowhere to go in a man page; the man writer
                # would print the anchor as "<#pmix-attr-...>" noise
                return contnode
            doc, anchor = self.attributes[target]
            return make_refnode(builder, fromdocname, doc, anchor, contnode,
                                target)
        info = env.app.pmix_symbols
        if info.mode is not None and target in info.defined:
            # an attribute left out of the standalone Standard
            return contnode
        logger.warning(f'unknown PMIx attribute {target}', location=node,
                       type='pmix', subtype='attr')
        return contnode

    def resolve_any_xref(self, env, fromdocname, builder, target, node, contnode):
        if target in self.attributes:
            if builder.format == 'man':
                return [('pmix:attr', contnode)]
            doc, anchor = self.attributes[target]
            return [('pmix:attr', make_refnode(builder, fromdocname, doc,
                                               anchor, contnode, target))]
        return []

    def get_objects(self):
        for name, (doc, anchor) in self.attributes.items():
            yield (name, name, 'attribute', doc, anchor, 1)


def load_symbols(app):
    app.pmix_symbols = SymbolInfo(app)
    for path, problem in app.pmix_symbols.standard.problems:
        logger.warning(problem, location=os.path.relpath(path, app.srcdir),
                       type='pmix', subtype='standard')


def setup(app):
    app.add_config_value('pmix_include_dir', '../include', 'env')
    app.add_config_value('pmix_availability_file', 'availability.txt', 'env')
    # set when building a release: symbols in no earlier release are
    # then shown as new in this one rather than as not yet released
    app.add_config_value('pmix_release', None, 'env')
    app.add_config_value('pmix_standard_baseline', 'standard/baseline.txt', 'env')
    app.add_config_value('pmix_adr_dir', 'standard/adr', 'env')
    # None: the library documentation.  'ratified' or 'draft': the
    # standalone Standard, with or without what is ready for vote.
    app.add_config_value('pmix_standard_build', None, 'env')
    app.add_domain(PMIxDomain)
    app.add_node(availability_index)
    app.add_node(standard_list)
    app.connect('builder-inited', load_symbols)
    app.connect('doctree-read', drop_unstandardized)
    app.connect('doctree-resolved', process_availability_index)
    app.connect('doctree-resolved', process_standard_lists)
    app.connect('missing-reference', missing_reference)
    return {'version': '0.3', 'parallel_read_safe': True,
            'parallel_write_safe': True}
