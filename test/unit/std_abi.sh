#!/bin/sh
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# The PMIx Standard ABI headers (include/abi), compiled with nothing but
# themselves on the include path:
#
#  - each header compiles on its own, in full and in stable-only mode;
#  - a provisional function compiles in full mode and is an error in
#    stable-only mode;
#  - no stable definition differs from the one recorded in
#    include/abi/stable-<version>.txt;
#  - in a git clone, no definition a tagged release made differs from
#    it, but for the bug fixes include/abi/fixes.txt records, and a
#    patch release adds none (generate_abi.py --check-releases);
#  - stable-only code that uses the Standard's macros links against the
#    library built here, and so does the address of every function the
#    headers declare: each is exported;
#  - the dlopen example finds the library built here, and reads back the
#    stable and provisional ABI versions configure set.
#
# Without a shared library to link and dlopen, the test reports SKIP.
#
# The Makefile passes CC, CFLAGS, CPPFLAGS, LDFLAGS, LIBS and the
# directories in the environment. Only the ABI headers' directory is on
# the include path.

top_builddir=${ABI_TOP_BUILDDIR:?}
top_srcdir=${ABI_TOP_SRCDIR:?}
prov=${ABI_PROVISIONAL:?}

if test -f "$top_builddir/include/abi/pmix_fns.h"; then
    abidir=$top_builddir/include/abi
else
    abidir=$top_srcdir/include/abi
fi

# configure's CPPFLAGS name the library's own include directories; drop
# every include path, so that nothing but the ABI headers can be found
noinc() {
    out=
    skip=no
    for f in "$@"; do
        if test $skip = yes; then
            skip=no
            continue
        fi
        case $f in
            -I|-iquote|-isystem|-idirafter) skip=yes ;;
            -I*|-iquote*|-isystem*|-idirafter*) ;;
            *) out="$out $f" ;;
        esac
    done
    echo "$out"
}
CPPFLAGS=$(noinc $CPPFLAGS)
CFLAGS=$(noinc $CFLAGS)

scratch=$(mktemp -d "${TMPDIR:-/tmp}/stdabi.XXXXXX") || exit 99
trap 'rm -rf "$scratch"' EXIT

nfail=0
fail() {
    echo "FAIL: $*"
    nfail=$((nfail + 1))
}

compile() {
    # compile <source> [flags...]
    src=$1
    shift
    $CC -I"$abidir" $CPPFLAGS $CFLAGS "$@" -c "$src" -o "$scratch/out.o" \
        > "$scratch/cc.log" 2>&1
}

# every header on its own
for h in pmix.h pmix_server.h pmix_tool.h pmix_common.h pmix_version.h pmix_fns.h; do
    printf '#include <%s>\nint main(void) { return 0; }\n' "$h" > "$scratch/hdr.c"
    for mode in 0 1; do
        if ! compile "$scratch/hdr.c" -DPMIX_ABI_STABLE_ONLY=$mode; then
            fail "$h does not compile on its own (PMIX_ABI_STABLE_ONLY=$mode)"
            cat "$scratch/cc.log"
        fi
    done
done

# a provisional function: there in full mode, gone in stable-only mode
cat > "$scratch/prov.c" <<'EOF'
#include <pmix_fns.h>
int main(void)
{
    pmix_resource_block_fn_t fn = PMIx_Resource_block;
    return NULL == fn;
}
EOF
if ! compile "$scratch/prov.c"; then
    fail "a provisional function does not compile in full mode"
    cat "$scratch/cc.log"
fi
if compile "$scratch/prov.c" -DPMIX_ABI_STABLE_ONLY=1; then
    fail "a provisional function compiles in stable-only mode"
elif ! grep -q 'pmix_resource_block_fn_t\|PMIx_Resource_block' "$scratch/cc.log"; then
    fail "stable-only mode fails, but not on the provisional function"
    cat "$scratch/cc.log"
fi

# the stable definitions, as recorded
stable=$("$top_srcdir/config/pmix_get_version.sh" "$top_srcdir/VERSION" --std-abi-stable-version)
recorded=$top_srcdir/include/abi/stable-$stable.txt
if ! test -f "$recorded"; then
    fail "nothing records stable ABI $stable: no $recorded"
elif ! diff "$recorded" "$abidir/abi-stable.txt" > "$scratch/sig.log" 2>&1; then
    fail "a stable definition changed (< recorded, > now):"
    grep '^[<>] [A-Za-z]' "$scratch/sig.log"
    echo "If the change is deliberate, see docs/building-apps/standard-abi.rst."
fi

# the definitions of every tagged release (a git clone has Python; a
# tarball, which has no tags to check against, may not)
py=${PYTHON:-python3}
if ! "$py" -c 'import sys' > /dev/null 2>&1; then
    echo "NOTE: not checked against the releases: no Python"
else
    "$py" -B "$top_srcdir/include/abi/generate_abi.py" --srcdir "$top_srcdir" \
        --check-releases > "$scratch/rel.log" 2>&1
    case $? in
        0) ;;
        77) echo "NOTE: not checked against the releases: $(cat "$scratch/rel.log")" ;;
        *) fail "the headers break what a release defined:"
           cat "$scratch/rel.log"
           echo "See docs/building-apps/standard-abi.rst." ;;
    esac
fi

# the Standard's macros, in stable-only mode, linked against this library
# (the Standard deprecated PMIX_INFO_LOAD for the PMIx_Info_load function,
# so stable-only mode has only the function)
cat > "$scratch/stable.c" <<'EOF'
#include <pmix.h>
int main(void)
{
    pmix_info_t *info;
    pmix_pdata_t pdata;
    pmix_value_t *val;
    pmix_proc_t proc;
    pmix_data_buffer_t *buf;
    char **argv = NULL;
    int rc;

    PMIX_INFO_CREATE(info, 1);
    PMIx_Info_load(&info[0], PMIX_TIMEOUT, &(int){5}, PMIX_INT);
    PMIX_PDATA_CONSTRUCT(&pdata);
    PMIX_LOAD_PROCID(&proc, "abi", 0);
    PMIX_PDATA_LOAD(&pdata, &proc, "key", "value", PMIX_STRING);
    PMIX_PDATA_DESTRUCT(&pdata);
    PMIX_VALUE_CREATE(val, 1);
    PMIX_VALUE_RELEASE(val);
    PMIX_DATA_BUFFER_CREATE(buf);
    PMIX_DATA_BUFFER_RELEASE(buf);
    PMIX_ARGV_APPEND(rc, argv, "x");
    PMIX_ARGV_FREE(argv);
    PMIX_INFO_FREE(info, 1);
    return PMIX_SUCCESS == rc ? 0 : 1;
}
EOF
lib=
for f in "$top_builddir/src/.libs/libpmix.so" "$top_builddir/src/.libs/libpmix.dylib"; do
    if test -f "$f"; then
        lib=$f
        break
    fi
done
link() {
    $CC $CFLAGS $LDFLAGS "$scratch/out.o" -o "$scratch/a.out" \
        -L"$top_builddir/src/.libs" -lpmix $LIBS > "$scratch/cc.log" 2>&1
}
if ! compile "$scratch/stable.c" -DPMIX_ABI_STABLE_ONLY=1; then
    fail "the Standard's macros do not compile in stable-only mode"
    cat "$scratch/cc.log"
elif test -z "$lib"; then
    echo "SKIP: no shared libpmix in $top_builddir/src/.libs to link"
elif ! link; then
    fail "a function the Standard's macros call is not exported"
    cat "$scratch/cc.log"
fi

# the address of every function the headers declare
printf '#include <pmix_fns.h>\n' > "$scratch/decl.c"
if ! $CC -I"$abidir" $CPPFLAGS $CFLAGS -E "$scratch/decl.c" > "$scratch/decl.i" 2> "$scratch/cc.log"; then
    fail "the headers do not preprocess"
    cat "$scratch/cc.log"
else
    {
        echo '#include <pmix_fns.h>'
        echo 'typedef void (*fn_t)(void);'
        echo 'static fn_t fns[] = {'
        awk '{
            gsub(/[[:space:]]*\(/, "( ")
            n = split($0, w, /[^A-Za-z0-9_(]+/)
            for (i = 1; i <= n; i++) {
                if (w[i] ~ /^PMIx_[A-Za-z0-9_]*\($/) {
                    sub(/\($/, "", w[i])
                    print w[i]
                }
            }
        }' "$scratch/decl.i" | sort -u | sed 's/.*/    (fn_t) &,/'
        echo '};'
        echo 'int main(void) { return NULL == fns[0]; }'
    } > "$scratch/every.c"
    nfn=$(grep -c '(fn_t) PMIx_' "$scratch/every.c")
    if test "$nfn" -lt 100; then
        fail "found only $nfn functions in the headers"
    elif ! compile "$scratch/every.c"; then
        fail "the address of every function does not compile"
        cat "$scratch/cc.log"
    elif test -n "$lib" && ! link; then
        fail "a function the headers declare is not exported"
        cat "$scratch/cc.log"
    fi
fi

# the dlopen example, against this library
if test -z "$lib"; then
    echo "SKIP: no shared libpmix in $top_builddir/src/.libs to dlopen"
else
    if ! $CC $CPPFLAGS $CFLAGS $LDFLAGS -I"$abidir" "$abidir/abi-query-dlopen.c" \
            -o "$scratch/abi-query" $LIBS > "$scratch/cc.log" 2>&1; then
        fail "the dlopen example does not build"
        cat "$scratch/cc.log"
    else
        if ! "$scratch/abi-query" "$lib" > "$scratch/run.log" 2>&1; then
            fail "the dlopen example failed"
            cat "$scratch/run.log"
        else
            grep -qx "Stable ABI: $stable" "$scratch/run.log" ||
                fail "the library does not report stable ABI $stable"
            grep -qx "Provisional ABI: $prov" "$scratch/run.log" ||
                fail "the library does not report provisional ABI $prov"
            cat "$scratch/run.log"
        fi
    fi
fi

if test $nfail -ne 0; then
    echo "std_abi: $nfail failure(s)"
    exit 1
fi
if test -z "$lib"; then
    echo "std_abi: SKIPPED the checks that need a shared library"
    exit 77
fi
echo "std_abi: PASSED"
exit 0
