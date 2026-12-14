#
# Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
#
# Copyright (c) 2021-2022 Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#

# The PMIx Standard ABI headers, generated from these
SUBDIRS = abi

# Install the PMIx headers unless told not to

if WANT_PRIMARY_HEADERS

include_HEADERS = \
        pmix.h \
        pmix_server.h \
        pmix_tool.h \
        pmix_deprecated.h

nodist_include_HEADERS = \
    pmix_common.h \
    pmix_version.h

endif
