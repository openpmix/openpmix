#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#

# The PMIx Standard ABI headers: the library's own headers, with
# everything outside the stable Standard ABI marked provisional. See
# docs/building-apps/standard-abi.rst.

abi_headers = \
        pmix.h \
        pmix_common.h \
        pmix_server.h \
        pmix_tool.h \
        pmix_deprecated.h \
        pmix_version.h \
        pmix_fns.h

# what the ABI tarball holds
abi_generated = $(abi_headers) README.md abi-query-dlopen.c
# and a hash of each stable definition, for make check
abi_outputs = $(abi_generated) abi-stable.txt

# Installed beside the internal headers, out of the way of the
# library's own pmix.h
if WANT_PRIMARY_HEADERS
pmixabidir = $(pmixincludedir)/abi
pmixabi_HEADERS = $(abi_headers)
endif

EXTRA_DIST = \
        generate_abi.py \
        README.md.in \
        example/abi-query-dlopen.c.in \
        example/Makefile.example \
        v5.0.7-exports.txt \
        fixes.txt \
        stable-$(PMIX_STD_ABI_STABLE_VERSION).txt \
        abi.stamp \
        $(abi_outputs)

BUILT_SOURCES = abi.stamp

# A git clone regenerates the headers whenever their sources change. A
# tarball ships them, with a stamp newer than its sources, and has no
# Python to run the generator with.
if PMIX_DEVEL_BUILD
abi_deps = \
        $(srcdir)/generate_abi.py \
        $(srcdir)/README.md.in \
        $(srcdir)/example/abi-query-dlopen.c.in \
        $(srcdir)/v5.0.7-exports.txt \
        $(top_srcdir)/VERSION \
        $(top_srcdir)/docs/standard/baseline.txt \
        $(top_srcdir)/include/pmix.h \
        $(top_srcdir)/include/pmix_common.h.in \
        $(top_srcdir)/include/pmix_server.h \
        $(top_srcdir)/include/pmix_tool.h \
        $(top_srcdir)/include/pmix_deprecated.h \
        $(top_srcdir)/include/pmix_version.h.in
else
abi_deps =
endif

abi.stamp: $(abi_deps)
	$(PMIX_V_GEN) $(PYTHON) $(srcdir)/generate_abi.py \
		--srcdir $(top_srcdir) --outdir . && \
	touch $@

# An output that is missing, here and in the source tree, is made again
$(abi_outputs): abi.stamp
	@test -f $@ || test -f $(srcdir)/$@ || \
	    { rm -f abi.stamp && $(MAKE) $(AM_MAKEFLAGS) abi.stamp; }

# Record the stable definitions as they now are, after a deliberate
# change to one (see docs/building-apps/standard-abi.rst)
update-stable-abi: abi.stamp
	if test -f abi-stable.txt; then d=.; else d=$(srcdir); fi; \
	cp $$d/abi-stable.txt $(srcdir)/stable-$(PMIX_STD_ABI_STABLE_VERSION).txt

# The tarball of the ABI headers alone, published beside the library's
# tarball for building without an installed PMIx. Named for its stable
# ABI and for the release it came from - its provisional ABI.
abi_distname = pmix-abi-$(PMIX_STD_ABI_STABLE_VERSION)-$(PMIX_VERSION)

dist-abi: abi.stamp
	rm -rf $(abi_distname) "$(abs_top_builddir)/$(abi_distname).tar.gz"
	$(MKDIR_P) $(abi_distname)/include $(abi_distname)/example
	for f in $(abi_generated); do \
	    if test -f $$f; then d=.; else d=$(srcdir); fi; \
	    case $$f in \
	        README.md) t=$(abi_distname) ;; \
	        *.c) t=$(abi_distname)/example ;; \
	        *) t=$(abi_distname)/include ;; \
	    esac; \
	    cp -p $$d/$$f $$t/ || exit 1; \
	done
	cp -p $(srcdir)/example/Makefile.example $(abi_distname)/example/Makefile
	cp -p $(top_srcdir)/LICENSE $(abi_distname)/
	COPYFILE_DISABLE=1 tar -chof - $(abi_distname) | \
	    gzip -9 > "$(abs_top_builddir)/$(abi_distname).tar.gz"
	rm -rf $(abi_distname)
	@echo "Created $(abs_top_builddir)/$(abi_distname).tar.gz"

.PHONY: dist-abi update-stable-abi

if PMIX_DEVEL_BUILD
CLEANFILES += $(abi_outputs) abi.stamp
endif
MAINTAINERCLEANFILES = $(abi_outputs) abi.stamp
