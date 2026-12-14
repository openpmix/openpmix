#!/usr/bin/env python3
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# include/abi/generate_abi.py, run over a small scratch tree whose
# headers hold one of each kind of definition:
#
#  - what the baseline lists stays unguarded; what it does not, and what
#    it lists as deprecated, is guarded - with an attribute's continued
#    description, and a declaration's comment, but never with the
#    description of the stable attribute above it;
#  - a stable macro takes the function it calls into the stable ABI, and
#    the report names it;
#  - a trailing provisional enum member is guarded on its own;
#  - what the Standard marks provisional is guarded;
#  - a stable definition takes with it what it names through a struct
#    tag, a second typedef name, a constant of an untyped enum, or an
#    enum member's value;
#  - a guard never opens or closes inside a comment that a definition
#    starts on its own line;
#  - pmix_fns.h guards the typedef of a provisional function only, and
#    holds one typedef for a function declared twice;
#  - abi-stable.txt hashes the stable definitions only;
#  - the templates are configured;
#  - against a release tagged in a scratch git repository: the
#    provisional ABI stays the release's until something is added, and
#    then is the release's own; an added enum member changes nothing
#    released; a changed definition is refused until fixes.txt records
#    it; a removed one is refused, and so is an addition in a patch
#    release; a tag before v7.0.0 or of a release candidate counts for
#    nothing; without tags nothing is checked, and a tarball's VERSION
#    gives the number;
# and the shapes it must refuse rather than guess at: an enum member
# whose removal would renumber a later one, a provisional member sharing
# a line with a stable one or with a brace of its enum, a declaration
# cut by an #if - one that closes inside it, and one that opens inside
# it - and a guard that would close inside a comment.

import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile

GUARD = '#if !PMIX_ABI_STABLE_ONLY'

BASELINE = '''\
pmix_status_t 1.0
pmix_enum_t 2.0
PMIX_A 2.0
PMIX_B 2.0
PMIX_STD_MACRO 2.0
PMIX_STD_ATTR 2.0
PMIX_OLD_ATTR 2.0 deprecated
PMIX_SPROV_ATTR 4.1 provisional
PMIX_STD_TAGGED 2.0
PMIX_STD_MULTI 2.0
PMIX_STD_UNTYPED 2.0
PMIX_STD_BLOCK 2.0
PMIx_Stable 1.0
'''

VERSION = '''\
major=7
minor=0
release=0
greek=a1
std_major=5
std_minor=0
'''

COMMON = '''\
#ifndef PMIx_COMMON_H
#define PMIx_COMMON_H

#undef PMIX_HAVE_VISIBILITY

#include <pmix_version.h>

typedef int pmix_status_t;
typedef int pmix_newtype_t;

#define PMIX_STD_MACRO(x) PMIx_Helper(x)
#define PMIX_STD_ATTR   "pmix.std"      // (bool) a stable attribute
                                        //        whose description continues
#define PMIX_OLD_ATTR   "pmix.old"      // (bool) an old attribute
#define PMIX_NEW_ATTR   "pmix.new"      // (bool) a new attribute
                                        //        described at length
#define PMIX_SPROV_ATTR "pmix.sprov"    // (bool) provisional in the Standard
#define PMIX_STD_BLOCK  1               /* a stable constant whose
                                           comment runs on */
#define PMIX_NEW_BLOCK  2               /* a new constant whose
                                           comment runs on */
#define PMIX_NEW_AFTER  3

typedef struct pmix_tagged {
    int a;
} pmix_tagged_t;
#define PMIX_STD_TAGGED sizeof(struct pmix_tagged)

typedef struct {
    int b;
} pmix_multi_t, *pmix_multi_ptr_t;
#define PMIX_STD_MULTI(p) ((pmix_multi_t *) (p))

enum pmix_untyped {
    PMIX_UNTYPED_X = 1
};
#define PMIX_STD_UNTYPED PMIX_UNTYPED_X

typedef enum {@ENUM@ pmix_enum_t;

#include <pmix_deprecated.h>
#endif
'''

ENUM_OK = '\n    PMIX_A,\n    PMIX_B,\n    PMIX_C\n}'
ENUM_REF = '\n    PMIX_C = 4,\n    PMIX_A = PMIX_C + 1,\n    PMIX_B\n}'
ENUM_SHIFT = '\n    PMIX_A,\n    PMIX_C,\n    PMIX_B\n}'
ENUM_SHARED = '\n    PMIX_A, PMIX_C,\n    PMIX_B = 5\n}'
ENUM_CLOSE = '\n    PMIX_A,\n    PMIX_B,\n    PMIX_C }'
ENUM_OPEN = ' PMIX_C = 7,\n    PMIX_A = 0,\n    PMIX_B = 1\n}'
ENUM_COMMENT = ('\n    PMIX_A,\n    PMIX_B,\n    PMIX_C  /* a new member\n'
                '               described at length */\n}')

PMIX_H = '''\
#ifndef PMIx_H
#define PMIx_H
#include <pmix_common.h>

PMIX_EXPORT pmix_status_t PMIx_Stable(int a);
PMIX_EXPORT pmix_status_t PMIx_Helper(int a);
PMIX_EXPORT pmix_status_t PMIx_Twice(int a);
PMIX_EXPORT pmix_status_t PMIx_Twice(int a);

/* a provisional API */
@PROV@

#endif
'''

PROV_OK = '''PMIX_EXPORT pmix_status_t PMIx_Prov(pmix_newtype_t a,
                                    int b);'''
PROV_CUT = '''#if defined(SOMETHING)
PMIX_EXPORT pmix_status_t PMIx_Prov(pmix_newtype_t a,
#endif
                                    int b);'''
PROV_CUT_INSIDE = '''PMIX_EXPORT pmix_status_t PMIx_Prov(pmix_newtype_t a,
#if defined(SOMETHING)
                                    int b);
#endif'''

SIMPLE = '''\
#ifndef PMIx_{0}_H
#define PMIx_{0}_H
{1}
#endif
'''

VERSION_H = '''\
#ifndef PMIx_VERSION_H
#define PMIx_VERSION_H
#define PMIX_VERSION_MAJOR @pmixmajor@
#define PMIX_VERSION_MINOR @pmixminor@
#define PMIX_VERSION_RELEASE @pmixrelease@
#define PMIX_NUMERIC_VERSION @pmixnumeric@
@pmix_cap_legacy_clients@
#endif
'''


def make_tree(root, enum=ENUM_OK, prov=PROV_OK):
    inc = os.path.join(root, 'include')
    std = os.path.join(root, 'docs', 'standard')
    os.makedirs(inc)
    os.makedirs(std)
    files = {
        os.path.join(root, 'VERSION'): VERSION,
        os.path.join(std, 'baseline.txt'): BASELINE,
        os.path.join(inc, 'pmix_common.h.in'): COMMON.replace('@ENUM@', enum),
        os.path.join(inc, 'pmix.h'): PMIX_H.replace('@PROV@', prov),
        os.path.join(inc, 'pmix_server.h'): SIMPLE.format('SERVER', '#include <pmix.h>'),
        os.path.join(inc, 'pmix_tool.h'): SIMPLE.format('TOOL', '#include <pmix_server.h>'),
        os.path.join(inc, 'pmix_deprecated.h'): SIMPLE.format('DEPRECATED', ''),
        os.path.join(inc, 'pmix_version.h.in'): VERSION_H,
    }
    for path, text in files.items():
        with open(path, 'w') as fp:
            fp.write(text)


def set_version(root, version, extra=''):
    major, minor, release = re.match(r'(\d+)\.(\d+)\.(\d+)', version).groups()
    greek = version[len('%s.%s.%s' % (major, minor, release)):]
    text = VERSION
    for k, v in (('major', major), ('minor', minor), ('release', release), ('greek', greek)):
        text = re.sub(r'^%s=.*$' % k, '%s=%s' % (k, v), text, flags=re.M)
    with open(os.path.join(root, 'VERSION'), 'w') as fp:
        fp.write(text + extra)


def edit(root, name, old, new):
    path = os.path.join(root, 'include', name)
    with open(path) as fp:
        text = fp.read()
    assert old in text, old
    with open(path, 'w') as fp:
        fp.write(text.replace(old, new, 1))


def git(root, *args):
    subprocess.run(['git', '-c', 'user.name=abi', '-c', 'user.email=abi@example.invalid',
                    '-c', 'commit.gpgsign=false', '-c', 'tag.gpgsign=false',
                    '-c', 'init.defaultBranch=main'] + list(args),
                   cwd=root, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def release(root, tag):
    """Commit the tree, and tag it."""
    git(root, 'add', '-A')
    git(root, 'commit', '-q', '-m', tag)
    git(root, 'tag', tag)


def ask(script, root, what):
    p = subprocess.run([sys.executable, '-B', script, '--srcdir', root, what],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       universal_newlines=True)
    return p.returncode, p.stdout.strip()


def run(script, root):
    out = os.path.join(root, 'out')
    report = os.path.join(root, 'report.txt')
    p = subprocess.run([sys.executable, script, '--srcdir', root,
                        '--outdir', out, '--report', report],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       universal_newlines=True)
    return p.returncode, p.stdout, out, report


def load_generator(script):
    # no __pycache__ beside the generator, in the source tree
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location('generate_abi', script)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def guarded_lines(text):
    """The lines of a generated header that sit inside the guard."""
    inside, depth, guard_depth = set(), 0, None
    for n, line in enumerate(text.split('\n')):
        s = line.strip()
        if re.match(r'#\s*if', s):
            depth += 1
            if s == GUARD and guard_depth is None:
                guard_depth = depth
            continue
        if re.match(r'#\s*endif', s):
            if guard_depth == depth:
                guard_depth = None
            depth -= 1
            continue
        if guard_depth is not None:
            inside.add(n)
    return inside


def find(text, needle):
    for n, line in enumerate(text.split('\n')):
        if needle in line:
            return n
    raise AssertionError('%r not in the output' % needle)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    script = os.path.join(here, '..', '..', 'include', 'abi', 'generate_abi.py')
    gen = load_generator(script)
    nfail = 0

    def check(cond, what):
        nonlocal nfail
        if not cond:
            print('FAIL: ' + what)
            nfail += 1

    scratch = tempfile.mkdtemp(prefix='genabi.')
    try:
        # the normal case
        root = os.path.join(scratch, 'ok')
        make_tree(root)
        rc, msg, out, report = run(script, root)
        check(rc == 0, 'a well-formed tree is refused: ' + msg)
        if rc == 0:
            with open(os.path.join(out, 'pmix_common.h')) as fp:
                common = fp.read()
            with open(os.path.join(out, 'pmix.h')) as fp:
                pmix = fp.read()
            with open(os.path.join(out, 'pmix_fns.h')) as fp:
                fns = fp.read()
            with open(os.path.join(out, 'pmix_version.h')) as fp:
                version = fp.read()
            with open(report) as fp:
                rep = fp.read()
            with open(os.path.join(out, 'abi-stable.txt')) as fp:
                sig = fp.read()
            g = guarded_lines(common)
            check(find(common, 'pmix_status_t;') not in g, 'a stable type is guarded')
            check(find(common, 'pmix_newtype_t;') in g, 'a provisional type is not guarded')
            check(find(common, 'PMIX_STD_MACRO') not in g, 'a stable macro is guarded')
            check(find(common, 'whose description continues') not in g,
                  'a guard begins inside a stable attribute\'s description')
            check(find(common, 'PMIX_OLD_ATTR') in g, 'a deprecated attribute is not guarded')
            check(find(common, 'PMIX_NEW_ATTR') in g, 'a provisional attribute is not guarded')
            check(find(common, 'described at length') in g,
                  'an attribute\'s continued description is left outside its guard')
            check(find(common, 'PMIX_SPROV_ATTR') in g,
                  'what the Standard marks provisional is not guarded')
            check(find(common, 'pmix_tagged_t;') not in g,
                  'a structure a stable macro names by its tag is guarded')
            check(find(common, 'pmix_multi_ptr_t;') not in g,
                  'a typedef a stable macro names by its first of two names is guarded')
            check(find(common, 'PMIX_UNTYPED_X = 1') not in g,
                  'an untyped enum whose constant a stable macro names is guarded')
            check(find(common, 'PMIX_STD_BLOCK') not in g, 'a stable constant is guarded')
            check(find(common, 'PMIX_NEW_BLOCK') in g and
                  find(common, 'PMIX_NEW_AFTER') in g, 'a provisional constant is not guarded')
            starts = gen.comment_starts(common)
            for n, line in enumerate(common.split('\n')):
                if line.startswith(('#if !PMIX_ABI', '#endif /* !PMIX_ABI')):
                    check(not starts[n], 'a guard sits inside a comment, at line %d' % (n + 1))
            check(find(common, 'PMIX_A,') not in g, 'a stable enum member is guarded')
            check(find(common, 'PMIX_C') in g, 'a trailing provisional enum member is not guarded')
            check('#define PMIX_HAVE_VISIBILITY 0' in common, 'visibility is not configured')
            g = guarded_lines(pmix)
            check(find(pmix, 'PMIx_Stable(') not in g, 'a stable function is guarded')
            check(find(pmix, 'PMIx_Helper(') not in g,
                  'a function a stable macro calls is guarded')
            check(find(pmix, 'PMIx_Prov(') in g, 'a provisional function is not guarded')
            check(find(pmix, 'a provisional API') in g,
                  'a provisional function\'s comment is left outside its guard')
            check(re.search(r'^PMIx_Helper\s+\(used by PMIX_STD_MACRO\)', rep, re.M) is not None,
                  'the report does not name what the stable ABI requires')
            g = guarded_lines(fns)
            check(find(fns, 'pmix_stable_fn_t') not in g, 'a stable function\'s typedef is guarded')
            check(find(fns, 'pmix_prov_fn_t') in g, 'a provisional function\'s typedef is not guarded')
            check(fns.count('pmix_twice_fn_t') == 1,
                  'a function declared twice has %d typedefs' % fns.count('pmix_twice_fn_t'))
            check(re.search(r'^PMIx_Stable [0-9a-f]+$', sig, re.M) is not None and
                  re.search(r'^PMIx_Prov ', sig, re.M) is None and
                  re.search(r'^PMIX_SPROV_ATTR ', sig, re.M) is None,
                  'abi-stable.txt does not hash exactly the stable definitions')
            check('PMIX_VERSION_MAJOR 7L' in version and '0x00070000' in version,
                  'the version template is not configured')
            check('@' not in version, 'a configure-dependent line is left in')

        # a stable enum member takes the member its value names
        root = os.path.join(scratch, 'enumref')
        make_tree(root, enum=ENUM_REF)
        rc, msg, out, report = run(script, root)
        check(rc == 0, 'an enum member valued by another is refused: ' + msg)
        if rc == 0:
            with open(os.path.join(out, 'pmix_common.h')) as fp:
                common = fp.read()
            check(find(common, 'PMIX_C = 4') not in guarded_lines(common),
                  'the member a stable member\'s value names is guarded')

        # the releases
        have_git = subprocess.run(['git', '--version'], stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL).returncode == 0 \
            if shutil.which('git') else False
        if not have_git:
            print('NOTE: no git: the release checks are not tested')
        else:
            def tree(name):
                root = os.path.join(scratch, name)
                make_tree(root)
                git(root, 'init', '-q')
                set_version(root, '7.0.0')
                release(root, 'v7.0.0')
                return root

            def prov(root, want, what):
                rc, out = ask(script, root, '--provisional-version')
                check(rc == 0 and out == want, '%s: provisional ABI %r, not %s (rc %d)'
                      % (what, out, want, rc))

            def releases(root, want_rc, expect, what):
                rc, out = ask(script, root, '--check-releases')
                check(rc == want_rc and expect in out, '%s: rc %d, not %d, and %r:\n%s'
                      % (what, rc, want_rc, expect, out))
                return out

            root = tree('rel-same')
            set_version(root, '7.0.1')
            prov(root, '7.0', 'a patch release that adds nothing')
            releases(root, 0, '', 'a patch release that adds nothing')
            set_version(root, '8.0.0', 'greek=a1\n')
            prov(root, '7.0', 'a major release that adds nothing')

            root = tree('rel-added')
            set_version(root, '8.0.0')
            edit(root, 'pmix_common.h.in', '#define PMIX_NEW_AFTER  3',
                 '#define PMIX_NEW_AFTER  3\n#define PMIX_ADDED 4')
            prov(root, '8.0', 'a release that adds a definition')
            releases(root, 0, '', 'a release that adds a definition')
            set_version(root, '7.0.1')
            releases(root, 1, 'A v7.0.x patch release adds no definitions',
                     'a patch release that adds a definition')

            root = tree('rel-member')
            set_version(root, '8.0.0')
            edit(root, 'pmix_common.h.in', '    PMIX_C\n}', '    PMIX_C,\n    PMIX_D\n}')
            prov(root, '8.0', 'a release that adds an enum member')
            releases(root, 0, '', 'a release that adds an enum member')

            root = tree('rel-changed')
            set_version(root, '8.0.0')
            edit(root, 'pmix_common.h.in', '"pmix.std"', '"pmix.std2"')
            out = releases(root, 1, 'PMIX_STD_ATTR: changed since v7.0.0',
                           'a changed definition')
            line = re.search(r'^\s*(PMIX_STD_ATTR [0-9a-f]{16})\s', out, re.M)
            check(line is not None, 'no line to record the fix with:\n' + out)
            if line:
                os.makedirs(os.path.join(root, 'include', 'abi'))
                with open(os.path.join(root, 'include', 'abi', 'fixes.txt'), 'w') as fp:
                    fp.write('# fixes\n%s  # the string was wrong\n' % line.group(1))
                releases(root, 0, '', 'a changed definition fixes.txt records')
                edit(root, 'pmix_common.h.in', '"pmix.std2"', '"pmix.std3"')
                releases(root, 1, 'PMIX_STD_ATTR: changed',
                         'a definition changed again after its fix')

            root = tree('rel-removed')
            edit(root, 'pmix_common.h.in', '#define PMIX_NEW_AFTER  3\n', '')
            releases(root, 1, 'PMIX_NEW_AFTER: v7.0.0 defines it', 'a removed definition')

            # only vX.Y.0 from v7.0.0 on is a release
            root = os.path.join(scratch, 'rel-old')
            make_tree(root)
            git(root, 'init', '-q')
            set_version(root, '6.0.0')
            release(root, 'v6.0.0')
            set_version(root, '7.0.0', 'greek=rc1\n')
            release(root, 'v7.0.0rc1')
            edit(root, 'pmix_common.h.in', '#define PMIX_NEW_AFTER  3\n', '')
            releases(root, 0, '', 'a change since v6.0.0 or v7.0.0rc1')
            prov(root, '7.0', 'no release from v7.0.0 on')

            # no tags, no git, a tarball
            root = os.path.join(scratch, 'rel-notags')
            make_tree(root)
            git(root, 'init', '-q')
            releases(root, 77, 'no release tags', 'a clone without tags')
            root = os.path.join(scratch, 'rel-tarball')
            make_tree(root)
            releases(root, 77, 'no release tags', 'a tarball')
            prov(root, '7.0', 'a tarball without a recorded number')
            set_version(root, '8.0.0', 'std_abi_provisional=7.0\n')
            prov(root, '7.0', 'a tarball whose VERSION records the number')

        # the shapes it must refuse
        for name, kw, expect in (
                ('shift', {'enum': ENUM_SHIFT}, 'would change the value'),
                ('shared', {'enum': ENUM_SHARED}, 'shares a line with a stable'),
                ('close', {'enum': ENUM_CLOSE}, 'brace of its enum'),
                ('open', {'enum': ENUM_OPEN}, 'brace of its enum'),
                ('comment', {'enum': ENUM_COMMENT}, 'inside a comment'),
                ('cut', {'prov': PROV_CUT}, 'cross a conditional'),
                ('cut-inside', {'prov': PROV_CUT_INSIDE}, 'cross a conditional')):
            root = os.path.join(scratch, name)
            make_tree(root, **kw)
            rc, msg, out, report = run(script, root)
            check(rc != 0 and expect in msg,
                  '%s: expected an error saying "%s", got rc=%d: %s'
                  % (name, expect, rc, msg.strip()))
    finally:
        shutil.rmtree(scratch)

    if nfail:
        print('check_generate_abi: %d failure(s)' % nfail)
        return 1
    print('check_generate_abi: PASSED')
    return 0


if __name__ == '__main__':
    sys.exit(main())
