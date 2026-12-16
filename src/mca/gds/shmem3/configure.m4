# -*- shell-script -*-
#
# Copyright (c) 2021-2024 Nanook Consulting  All rights reserved.
# Copyright (c) 2022      Amazon.com, Inc. or its affiliates.
#                         All Rights reserved.
# Copyright (c) 2023      Triad National Security, LLC. All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#

AC_DEFUN([MCA_pmix_gds_shmem3_CONFIG], [
    AC_CONFIG_FILES([src/mca/gds/shmem3/Makefile])
    dnl We rely on large virtual address spaces in gds/shmem3, so make sure that
    dnl we are dealing with a 64-bit architecture. For example, a 32-bit virtual
    dnl address space is probably too small for the 'virtual memory hole'
    dnl finding that we do here. Below assumes support for only 32- and 64-bit
    dnl architectures.
    dnl Each segment is a memfd, sealed against writing once it is built
    dnl (PMIX_HAVE_MEMFD, from config/pmix.m4): without that there is no
    dnl way to hand one out read-only to every reader.
    AS_IF([test $ac_cv_sizeof_void_p -ne 4 && test $oac_have_apple = 0 &&
           test "$pmix_have_memfd" = "1"],
          [$1
           pmix_gds_shmem3=yes],
          [$2
           pmix_gds_shmem3=no])

    PMIX_SUMMARY_ADD([GDS], [Shared-Memory], [], [$pmix_gds_shmem3])
])dnl
