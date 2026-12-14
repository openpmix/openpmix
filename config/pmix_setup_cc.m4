dnl -*- shell-script -*-
dnl
dnl Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
dnl                         University Research and Technology
dnl                         Corporation.  All rights reserved.
dnl Copyright (c) 2004-2006 The University of Tennessee and The University
dnl                         of Tennessee Research Foundation.  All rights
dnl                         reserved.
dnl Copyright (c) 2004-2008 High Performance Computing Center Stuttgart,
dnl                         University of Stuttgart.  All rights reserved.
dnl Copyright (c) 2004-2006 The Regents of the University of California.
dnl                         All rights reserved.
dnl Copyright (c) 2007-2009 Sun Microsystems, Inc.  All rights reserved.
dnl Copyright (c) 2008-2015 Cisco Systems, Inc.  All rights reserved.
dnl Copyright (c) 2012-2017 Los Alamos National Security, LLC. All rights
dnl                         reserved.
dnl Copyright (c) 2015-2019 Research Organization for Information Science
dnl                         and Technology (RIST).  All rights reserved.
dnl Copyright (c) 2018-2020 Intel, Inc.  All rights reserved.
dnl Copyright (c) 2020-2023 Triad National Security, LLC. All rights
dnl                         reserved.
dnl Copyright (c) 2021      IBM Corporation.  All rights reserved.
dnl
dnl Copyright (c) 2021-2023 Nanook Consulting.  All rights reserved.
dnl Copyright (c) 2022      Amazon.com, Inc. or its affiliates.  All Rights reserved.
dnl Copyright (c) 2026      Jeffrey M. Squyres.  All rights reserved.
dnl $COPYRIGHT$
dnl
dnl Additional copyrights may follow
dnl
dnl $HEADER$
dnl

dnl PMIX_CC_HELPER(check-message, cache-variable, prologue, body)
dnl
dnl Check whether a test program compiles and links, saving the result
dnl (1 or 0) in the cache variable $2 (which must therefore be named
dnl "pmix_cv_...").
AC_DEFUN([PMIX_CC_HELPER],[
    AC_CACHE_CHECK([$1], [$2],
                   [AC_LINK_IFELSE([AC_LANG_PROGRAM([$3],[$4])],
                                   [$2=1],
                                   [$2=0])])
])


dnl _PMIX_CC_HELPER(check-message, result-variable, prologue, body)
dnl
dnl Like PMIX_CC_HELPER, but does not cache the result. Use this only
dnl for checks whose results depend on transient CFLAGS values (e.g.,
dnl testing candidate C11 flags) and therefore must not be cached.
AC_DEFUN([_PMIX_CC_HELPER],[
    PMIX_VAR_SCOPE_PUSH([pmix_cc_helper_result])
    AC_MSG_CHECKING([$1])

    AC_LINK_IFELSE([AC_LANG_PROGRAM([$3],[$4])],
                   [$2=1
                    pmix_cc_helper_result=yes],
                   [$2=0
                    pmix_cc_helper_result=no])

    AC_MSG_RESULT([$pmix_cc_helper_result])
    PMIX_VAR_SCOPE_POP
])


dnl PMIX_PROG_CC_C11_HELPER(flag, action-if-supported, action-if-not)
dnl
dnl Check whether $CC supports the C11 features that PMIx requires when
dnl invoked with the extra compiler flag $1 (which may be empty). These
dnl results are specific to the flag under test, so they are not cached;
dnl the cached per-feature checks are in PMIX_SETUP_CC.
AC_DEFUN([PMIX_PROG_CC_C11_HELPER],[
    PMIX_VAR_SCOPE_PUSH([pmix_prog_cc_c11_helper_CFLAGS_save pmix_prog_cc_c11_helper__Thread_local_available pmix_prog_cc_c11_helper_atomic_var_available pmix_prog_cc_c11_helper_atomic_fetch_xor_explicit_available])

    pmix_prog_cc_c11_helper_CFLAGS_save=$CFLAGS
    CFLAGS="$CFLAGS $1"

    _PMIX_CC_HELPER([if $CC $1 supports C11 _Thread_local], [pmix_prog_cc_c11_helper__Thread_local_available],
                    [],[[static _Thread_local int  foo = 1;++foo;]])

    _PMIX_CC_HELPER([if $CC $1 supports C11 atomic variables], [pmix_prog_cc_c11_helper_atomic_var_available],
                    [[#include <stdatomic.h>]], [[static atomic_long foo = 1;++foo;]])

    _PMIX_CC_HELPER([if $CC $1 supports C11 atomic_fetch_xor_explicit], [pmix_prog_cc_c11_helper_atomic_fetch_xor_explicit_available],
                    [[#include <stdatomic.h>
#include <stdint.h>]],[[_Atomic uint32_t a; uint32_t b; atomic_fetch_xor_explicit(&a, b, memory_order_relaxed);]])

    AS_IF([test $pmix_prog_cc_c11_helper__Thread_local_available -eq 1 && test $pmix_prog_cc_c11_helper_atomic_var_available -eq 1 && test $pmix_prog_cc_c11_helper_atomic_fetch_xor_explicit_available -eq 1],
          [$2],
          [$3])

    CFLAGS=$pmix_prog_cc_c11_helper_CFLAGS_save

    PMIX_VAR_SCOPE_POP
])

AC_DEFUN([PMIX_PROG_CC_C11],[
    PMIX_VAR_SCOPE_PUSH([pmix_prog_cc_c11_flags])
    if test -z "$pmix_cv_c11_supported" ; then
        pmix_cv_c11_supported=no
        pmix_cv_c11_flag_required=yes

        AC_MSG_CHECKING([if $CC requires a flag for C11])

        AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#if __STDC_VERSION__ < 201112L
#error "Without any CLI flags, this compiler does not support C11"
#endif
                                           ]],[])],
                          [pmix_cv_c11_flag_required=no])

        AC_MSG_RESULT([$pmix_cv_c11_flag_required])

        if test "x$pmix_cv_c11_flag_required" = "xno" ; then
            AC_MSG_NOTICE([verifying $CC supports C11 without a flag])
            PMIX_PROG_CC_C11_HELPER([], [], [pmix_cv_c11_flag_required=yes])
        fi

        if test "x$pmix_cv_c11_flag_required" = "xyes" ; then
            pmix_prog_cc_c11_flags="-std=gnu11 -std=c11 -c11"

            AC_MSG_NOTICE([checking if $CC supports C11 with a flag])
            pmix_cv_c11_flag=
            for flag in $(echo $pmix_prog_cc_c11_flags | tr ' ' '\n') ; do
                PMIX_PROG_CC_C11_HELPER([$flag],[pmix_cv_c11_flag=$flag],[])
                if test "x$pmix_cv_c11_flag" != "x" ; then
                    pmix_cv_c11_supported=yes
                    break
                fi
            done
        else
            AC_MSG_NOTICE([no flag required for C11 support])
            pmix_cv_c11_supported=yes
        fi
    fi

    dnl This must be outside the cache-check block above so that it also
    dnl happens when all the results above were restored from a cache
    dnl file.
    if test "$pmix_cv_c11_supported" = "yes" && test -n "$pmix_cv_c11_flag" ; then
        PMIX_APPEND_UNIQ([CFLAGS], ["$pmix_cv_c11_flag"])
        AC_MSG_NOTICE([using $pmix_cv_c11_flag to enable C11 support])
    fi

    PMIX_VAR_SCOPE_POP
])


# PMIX_CHECK_CC_IQUOTE()
# ----------------------
# Check if the compiler supports the -iquote option. This options
# removes the specified directory from the search path when using
# #include <>. This check works around an issue caused by C++20
# which added a <version> header. This conflicts with the
# VERSION file at the base of our source directory on case-
# insensitive filesystems.
AC_DEFUN([PMIX_CHECK_CC_IQUOTE],[
    PMIX_VAR_SCOPE_PUSH([pmix_check_cc_iquote_CFLAGS_save])
    pmix_check_cc_iquote_CFLAGS_save=${CFLAGS}
    CFLAGS="${CFLAGS} -iquote ."
    AC_MSG_CHECKING([for $CC option to add a directory only to the search path for the quote form of include])
    AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[]],[])],
              [pmix_cc_iquote="-iquote"],
              [pmix_cc_iquote="-I"])
    CFLAGS=${pmix_check_cc_iquote_CFLAGS_save}
    PMIX_VAR_SCOPE_POP
    AC_MSG_RESULT([$pmix_cc_iquote])
])


# PMIX_SETUP_CC()
# ---------------
# Do everything required to setup the C compiler.  Safe to AC_REQUIRE
# this macro.
AC_DEFUN([PMIX_SETUP_CC],[
    # AM_PROG_CC_C_O AC_REQUIREs AC_PROG_CC, so we have to be a little
    # careful about ordering here, and AC_REQUIRE these things so that
    # they get stamped out in the right order.

    AC_REQUIRE([_PMIX_START_SETUP_CC])
    AC_REQUIRE([_PMIX_PROG_CC])
    AC_REQUIRE([AM_PROG_CC_C_O])

    # AC_PROG_CC_C99 changes CC (instead of CFLAGS) so save CC (without c99
    # flags) for use in our wrappers.
    WRAPPER_CC="$CC"
    AC_SUBST([WRAPPER_CC])

    PMIX_PROG_CC_C11
    PMIX_CHECK_CC_IQUOTE

    if test $pmix_cv_c11_supported = no ; then
        # C11 is a REQUIREMENT, not a preference. There used to be a fallback
        # here that quietly reconfigured the build for C99 and carried on; it
        # could not work. PMIx uses _Thread_local, _Atomic, the atomic
        # convenience types and <stdatomic.h> unconditionally throughout - see
        # the required-atomics block in config/pmix.m4,
        # src/include/pmix_stdatomic.h and the per-thread counters in
        # src/mca/bfrops/base - so a C99 build got as far as the first
        # translation unit and then failed with unknown-type errors that named
        # neither C11 nor the compiler. Refuse here instead, while the message
        # can still be useful. A compiler can reach this point in C11 mode and
        # still lack one of the features, so the message names them all and
        # points at the checks that say which one failed.
        AC_MSG_WARN([PMIx requires a C11 (or newer) compiler.])
        AC_MSG_WARN([C11 support is not optional: the library uses _Thread_local,])
        AC_MSG_WARN([_Atomic, the C11 atomic convenience types and <stdatomic.h>])
        AC_MSG_WARN([unconditionally, and has no fallback implementation.])
        AC_MSG_WARN([The "supports C11" checks above show which of these])
        AC_MSG_WARN([$CC lacks under each flag that was tried.])
        AC_MSG_WARN([Please select a C11-capable compiler.])
        AC_MSG_ERROR([Cannot continue])
    fi

    dnl These record which C11 features the compiler has. Everything except
    dnl PMIX_C_HAVE___THREAD is now guaranteed to be 1: PMIX_PROG_CC_C11 above
    dnl aborts the configure without _Thread_local and the atomic convenience
    dnl types, and config/pmix.m4 aborts it without the rest of the atomics.
    dnl They are retained, rather than dropped, only because they are emitted
    dnl into the installed pmix_config.h where an external consumer may test
    dnl them. Do not add code inside PMIx that branches on them.
    dnl
    dnl These checks must run on every invocation of configure - including
    dnl when the C11 flag detection above was satisfied from a cache file -
    dnl because their results feed the AC_DEFINEs below. They run after
    dnl PMIX_PROG_CC_C11 so that CFLAGS already contains any flag required
    dnl for C11 support.
    PMIX_CC_HELPER([if $CC supports C11 _Thread_local], [pmix_cv_c_have__thread_local],
                   [],[[static _Thread_local int  foo = 1;++foo;]])
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE__THREAD_LOCAL], [$pmix_cv_c_have__thread_local],
                       [Whether C compiler supports __Thread_local])

    PMIX_CC_HELPER([if $CC supports C11 atomic variables], [pmix_cv_c_have_atomic_conv_var],
                   [[#include <stdatomic.h>]], [[static atomic_long foo = 1;++foo;]])
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE_ATOMIC_CONV_VAR], [$pmix_cv_c_have_atomic_conv_var],
                       [Whether C compiler supports atomic convenience variables in stdatomic.h])

    PMIX_CC_HELPER([if $CC supports C11 _Atomic keyword], [pmix_cv_c_have__atomic],
                   [[#include <stdatomic.h>]],[[static _Atomic long foo = 1;++foo;]])
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE__ATOMIC], [$pmix_cv_c_have__atomic],
                       [Whether C compiler supports __Atomic keyword])

    PMIX_CC_HELPER([if $CC supports C11 _Generic keyword], [pmix_cv_c_have__generic],
                   [[#define FOO(x) (_Generic (x, int: 1))]], [[static int x, y; y = FOO(x);]])
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE__GENERIC], [$pmix_cv_c_have__generic],
                       [Whether C compiler supports __Generic keyword])

    PMIX_CC_HELPER([if $CC supports C11 _Static_assert], [pmix_cv_c_have__static_assert],
                   [[#include <stdint.h>]],[[_Static_assert(sizeof(int64_t) == 8, "WTH");]])
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE__STATIC_ASSERT], [$pmix_cv_c_have__static_assert],
                       [Whether C compiler supports _Static_assert keyword])

    PMIX_CC_HELPER([if $CC supports C11 __c11_atomic functions], [pmix_cv_c_have_clang_builtin_atomic_c11_func],
                   [[#include <stdatomic.h>]],[[atomic_int acnt = 0; __c11_atomic_fetch_add(&acnt, 1, memory_order_relaxed);]])
    if test $pmix_cv_c_have_clang_builtin_atomic_c11_func -eq 1; then
        AC_DEFINE_UNQUOTED([PMIX_HAVE_CLANG_BUILTIN_ATOMIC_C11_FUNC], [$pmix_cv_c_have_clang_builtin_atomic_c11_func],
                           [Whether we have Clang __c11 atomic functions])
    fi

    # Check if compiler support __thread
    #
    # Unlike everything else here this one really is optional - __thread is a
    # GCC extension that predates C11, kept for the informational define below.
    PMIX_CC_HELPER([if $CC supports __thread], [pmix_cv_c_have___thread],
                   [],[[static __thread int  foo = 1;++foo;]])
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE___THREAD], [$pmix_cv_c_have___thread],
                       [Whether C compiler supports __thread])

    OAC_C_COMPILER_VENDOR()

    # GNU C and autotools are inconsistent about whether this is
    # defined so let's make it true everywhere for now...  However, IBM
    # XL compilers on PPC Linux behave really badly when compiled with
    # _GNU_SOURCE defined, so don't define it in that situation.
    #
    # Don't use AC_GNU_SOURCE because it requires that no compiler
    # tests are done before setting it, and we need to at least do
    # enough tests to figure out if we're using XL or not.
    AS_IF([test "$oac_cv_c_compiler_vendor" != "ibm"],
          [AH_VERBATIM([_GNU_SOURCE],
                       [/* Enable GNU extensions on systems that have them.  */
#ifndef _GNU_SOURCE
# undef _GNU_SOURCE
#endif])
           AC_DEFINE([_GNU_SOURCE])])

    # Do we want code coverage
    if test "$WANT_COVERAGE" = "1"; then
        # For compilers > gcc-4.x, use --coverage for
        # compiling and linking to circumvent trouble with
        # libgcov.
        LDFLAGS_orig="$LDFLAGS"
        PMIX_APPEND_UNIQ([LDFLAGS], ["$--coverage"])
        PMIX_COVERAGE_FLAGS=

        _PMIX_CHECK_SPECIFIC_CFLAGS(--coverage, coverage)
        if test "$pmix_cv_cc_coverage" = "1" ; then
            PMIX_COVERAGE_FLAGS="--coverage"
            CLEANFILES="*.gcno ${CLEANFILES}"
            CONFIG_CLEAN_FILES="*.gcda *.gcov ${CONFIG_CLEAN_FILES}"
            AC_MSG_WARN([$PMIX_COVERAGE_FLAGS has been added to CFLAGS (--enable-coverage)])
        else
            _PMIX_CHECK_SPECIFIC_CFLAGS(-ftest-coverage, ftest_coverage)
            _PMIX_CHECK_SPECIFIC_CFLAGS(-fprofile-arcs, fprofile_arcs)
            if test "$pmix_cv_cc_ftest_coverage" = "0" || test "pmix_cv_cc_fprofile_arcs" = "0" ; then
                AC_MSG_WARN([Code coverage functionality is not currently available with $CC])
                AC_MSG_ERROR([Configure: Cannot continue])
            fi
            CLEANFILES="*.bb *.bbg ${CLEANFILES}"
            PMIX_COVERAGE_FLAGS="-ftest-coverage -fprofile-arcs"
        fi
        WANT_DEBUG=1
   fi

    # Do we want debugging?
    if test "$WANT_DEBUG" = "1" && test "$enable_debug_symbols" != "no" ; then
        PMIX_APPEND_UNIQ([CFLAGS], ["-g"])

        AC_MSG_WARN([-g has been added to CFLAGS (--enable-debug)])
    fi

    # Snapshot the flags as they stand, which is before the picky
    # warning flags are added (PMIX_SETUP_PICKY_COMPILERS) and before
    # configure.ac restores the user's own -W flags.  What is left is
    # the optimization and hardening flags without any warning flags --
    # which is what the Python bindings need; see the comment on its
    # only use, in bindings/python/Makefile.am.
    PMIX_CFLAGS_BEFORE_PICKY="$CFLAGS"

    # The flags below are generally gcc-specific; even the
    # gcc-impersonating compilers won't accept them.
    #
    # Note: Some versions of clang (at least >= 3.5 -- perhaps
    # older versions, too?) and xlc with -g (v16.1, perhaps older)
    # will *warn* about -finline-functions, but still allow it.
    # This is very annoying, so check for that warning, too.
    # The clang warning looks like this:
    # clang: warning: optimization flag '-finline-functions' is not supported
    # clang: warning: argument unused during compilation: '-finline-functions'
    # the xlc warning looks like this:
    # warning: "-qinline" is not compatible with "-g". "-qnoinline" is being set.
    _PMIX_CHECK_SPECIFIC_CFLAGS(-finline-functions, finline_functions)

    # Try to enable restrict keyword
    RESTRICT_CFLAGS=
    case "$oac_cv_c_compiler_vendor" in
        intel)
            RESTRICT_CFLAGS="-restrict"
        ;;
        sgi)
            RESTRICT_CFLAGS="-LANG:restrict=ON"
        ;;
    esac
    if test ! -z "$RESTRICT_CFLAGS" ; then
        _PMIX_CHECK_SPECIFIC_CFLAGS($RESTRICT_CFLAGS, restrict)
    fi

    AC_MSG_RESULT(CFLAGS result: $CFLAGS)

    # see if the C compiler supports __builtin_expect
    AC_CACHE_CHECK([if $CC supports __builtin_expect],
        [pmix_cv_cc_supports___builtin_expect],
        [AC_LINK_IFELSE([AC_LANG_PROGRAM([[ ]],
          [[void *ptr = (void*) 0;
           if (__builtin_expect (ptr != (void*) 0, 1)) return 0;
          ]])],
          [pmix_cv_cc_supports___builtin_expect="yes"],
          [pmix_cv_cc_supports___builtin_expect="no"])])
    if test "$pmix_cv_cc_supports___builtin_expect" = "yes" ; then
        have_cc_builtin_expect=1
    else
        have_cc_builtin_expect=0
    fi
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE_BUILTIN_EXPECT], [$have_cc_builtin_expect],
        [Whether C compiler supports __builtin_expect])

    # see if the C compiler supports __builtin_prefetch
    AC_CACHE_CHECK([if $CC supports __builtin_prefetch],
        [pmix_cv_cc_supports___builtin_prefetch],
        [AC_LINK_IFELSE([AC_LANG_PROGRAM([
          [int ptr;
           __builtin_prefetch(&ptr,0,0);]],
          [pmix_cv_cc_supports___builtin_prefetch="yes"],
          [pmix_cv_cc_supports___builtin_prefetch="no"])])])
    if test "$pmix_cv_cc_supports___builtin_prefetch" = "yes" ; then
        have_cc_builtin_prefetch=1
    else
        have_cc_builtin_prefetch=0
    fi
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE_BUILTIN_PREFETCH], [$have_cc_builtin_prefetch],
        [Whether C compiler supports __builtin_prefetch])

    # see if the C compiler supports __builtin_clz
    AC_CACHE_CHECK([if $CC supports __builtin_clz],
        [pmix_cv_cc_supports___builtin_clz],
        [AC_LINK_IFELSE([AC_LANG_PROGRAM([
            [int value = 0xffff; /* we know we have 16 bits set */
             if ((8*sizeof(int)-16) != __builtin_clz(value)) return 0;]],
            [pmix_cv_cc_supports___builtin_clz="yes"],
            [pmix_cv_cc_supports___builtin_clz="no"])])])
    if test "$pmix_cv_cc_supports___builtin_clz" = "yes" ; then
        have_cc_builtin_clz=1
    else
        have_cc_builtin_clz=0
    fi
    AC_DEFINE_UNQUOTED([PMIX_C_HAVE_BUILTIN_CLZ], [$have_cc_builtin_clz],
        [Whether C compiler supports __builtin_clz])

    # Preload the optflags for the case where the user didn't specify
    # any.  If we're using GNU compilers, use -O3 (since it GNU
    # doesn't require all compilation units to be compiled with the
    # same level of optimization -- selecting a high level of
    # optimization is not prohibitive).  If we're using anything else,
    # be conservative and just use -O.
    #
    if test "$WANT_DEBUG" = "1"; then
        OPTFLAGS=
    else
        if test "$GCC" = yes; then
            OPTFLAGS="-O3"
        else
            OPTFLAGS="-O"
        fi
    fi

    PMIX_ENSURE_CONTAINS_OPTFLAGS("$PMIX_CFLAGS_BEFORE_PICKY")
    PMIX_CFLAGS_BEFORE_PICKY="$co_result"
    AC_SUBST([PMIX_CFLAGS_BEFORE_PICKY])

    AC_MSG_CHECKING([for C optimization flags])
    PMIX_ENSURE_CONTAINS_OPTFLAGS(["$CFLAGS"])
    AC_MSG_RESULT([$co_result])
    CFLAGS="$co_result"
])


AC_DEFUN([_PMIX_START_SETUP_CC],[
    pmix_show_subtitle "C compiler and preprocessor"

	# $%@#!@#% AIX!!  This has to be called before anything invokes the C
    # compiler.
    dnl AC_AIX
])


AC_DEFUN([_PMIX_PROG_CC],[
    #
    # Check for the compiler
    #
    PMIX_VAR_SCOPE_PUSH([pmix_cflags_save dummy pmix_cc_arvgv0])
    pmix_cflags_save="$CFLAGS"
    AC_PROG_CC
    BASECC="`basename $CC`"
    CFLAGS="$pmix_cflags_save"
    AC_DEFINE_UNQUOTED(PMIX_CC, "$CC", [PMIx underlying C compiler])
    set dummy $CC
    pmix_cc_argv0=[$]2
    PMIX_WHICH([$pmix_cc_argv0], [PMIX_CC_ABSOLUTE])
    AC_SUBST(PMIX_CC_ABSOLUTE)
    PMIX_VAR_SCOPE_POP
])

AC_DEFUN([PMIX_SETUP_PICKY_COMPILERS],[
    if test $WANT_PICKY_COMPILER -eq 1 && test "$oac_cv_c_compiler_vendor" != "portland group"; then
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wundef, Wundef)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wno-long-long, Wno_long_long, int main() { long long x; })
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wsign-compare, Wsign_compare)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wmissing-prototypes, Wmissing_prototypes)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wstrict-prototypes, Wstrict_prototypes)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wcomment, Wcomment)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wshadow, Wshadow)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Werror-implicit-function-declaration, Werror_implicit_function_declaration)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wno-long-double, Wno_long_double, int main() { long double x; })
        _PMIX_CHECK_SPECIFIC_CFLAGS(-fno-strict-aliasing, fno_strict_aliasing, int main () { int x; })
        _PMIX_CHECK_SPECIFIC_CFLAGS(-pedantic, pedantic)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wall, Wall)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Wextra, Wextra)
        _PMIX_CHECK_SPECIFIC_CFLAGS(-Werror, Werror)
        if test $WANT_MEMORY_SANITIZERS -eq 1 && test "$oac_cv_c_compiler_vendor" != "portland group"; then
            _PMIX_CHECK_SPECIFIC_CFLAGS(-fsanitize=address, fsanaddress)
            _PMIX_CHECK_SPECIFIC_CFLAGS(-fsanitize=undefined, fsanundefined)
        fi
    fi

])
