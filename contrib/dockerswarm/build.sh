#!/bin/bash
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# Build PMIx (your *live* working tree) plus the PRRTE launcher for the group
# test swarm (README.md) -- no commit required, never stale.
#
# This harness is PMIx-centric: the code under test is the openpmix tree this
# script lives in.  PRRTE is only the launcher: its source is kept in the shared
# volume at the HEAD of $PRRTE_REF (seeded from the copy baked into the image,
# then fetched forward on every build) and is compiled against your PMIx here,
# so the launcher's PMIx *server* library is the one you are testing -- which is
# what makes it exercise server-side collective code.
#
# The PMIx tree is built OUT OF TREE (VPATH) so the source stays pristine:
#
#   ./build.sh          # or 'linux': build (in a container) into the shared
#                       #   /opt/prte volume that the swarm nodes mount
#   ./build.sh macos    # build natively on this host (single-host smoke)
#   ./build.sh image    # (re)build just the base container image
#
# Two clones on one host: export PMIX_SWARM (see swarm-common.sh) and each
# gets its own containers, volume, and network.  The macOS build is already
# per-clone -- it lives under <repo>/vpath-macos-*.
#
# Because a VPATH configure refuses to run while the source tree still has an
# in-tree build, this script runs `make distclean` (once) at the repo root and
# then `./autogen.pl`.  After that, ALL builds are out-of-tree and your
# top-level source dir stays clean.
#
# Requires: docker (for linux/image), git, and a working autotools toolchain.

set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(git -C "$here" rev-parse --show-toplevel)"     # the openpmix tree

# PMIX_SWARM, IMAGE, VOLUME -- which swarm this build is for.  Set PMIX_SWARM
# in the whole shell and a second clone of openpmix gets its own containers,
# volume, and network instead of fighting over this one.
. "$here/swarm-common.sh"

PRRTE_REF="${PRRTE_REF:-master}"        # baked-image PRRTE branch
PRRTE_REPO="${PRRTE_REPO:-https://github.com/openpmix/prrte.git}"
# PRRTE_REPO may also name a PRRTE clone on this host - for a PMIx change
# that needs a PRRTE branch nobody has pushed. Its git directory is
# mounted into the builder, read-only, and the branch cloned from there.
# A worktree names the clone it belongs to: its branches live there.
PRRTE_MOUNT=()
if [ -d "$PRRTE_REPO" ]; then
    _gd="$(git -C "$PRRTE_REPO" rev-parse --path-format=absolute --git-common-dir)" || {
        echo "PRRTE_REPO=$PRRTE_REPO is not a git clone" >&2; exit 2; }
    PRRTE_MOUNT=(-v "$_gd":/prrte-repo:ro)
    PRRTE_REPO=/prrte-repo
fi

# the group example programs that exercise the construction methods; built as
# standalone clients against the installed PMIx and launched by prterun/prun.
# run-tests.sh drives the construction methods plus three fault/notification
# exercisers: group_die and connect_die (a participant leaves before
# contributing) drive the lost-connection accounting, and group_leave (a member
# voluntarily departs a live group) drives the group-leave notification path.
#
# The EVENT_EXAMPLES exercise the dynamic, event-driven group operations and
# their fault paths, and are driven by the companion run-group-events.sh:
# group_invite (leader invites, invitees join, the group forms and every member
# is notified of completion), group_invite_timeout (an invitee never responds,
# so the leader's PMIX_TIMEOUT fires, reports the non-responder, and forms the
# group on those that accepted), group_invite_decline (an invitee explicitly
# declines, so the construct resolves immediately -- no timeout -- reporting the
# decliner and forming the group on those that accepted), group_invite_abort (an
# invitee declines an all-or-nothing invite -- no PMIX_GROUP_OPTIONAL -- so the
# whole construct aborts and every participant is notified),
# group_invite_others (the leader tries to invite the others without joining,
# which is not a legal group and is refused),
# group_invite_suppress (the leader also registers an ordinary handler for
# PMIX_GROUP_INVITE_ACCEPTED that ends the event chain, which used to suppress
# the library's own answer counter and hang the invite forever -- openpmix#4059),
# group_invite_nb (the leader invites with PMIx_Group_invite_nb and the invitees
# accept with a real PMIx_Group_join_nb callback: the non-blocking invite used to
# announce nothing at all, and join used to complete before the construct
# resolved, returning no group data), and
# group_destruct_die (a member is lost mid PMIx_Group_destruct, so the destruct
# must complete on the survivors -- the destruct analog of group_die).
GROUP_EXAMPLES="group group_bootstrap group_dmodex group_lcl_cid asyncgroup multi_nspace_group"
EVENT_EXAMPLES="group_invite group_invite_others group_invite_suppress group_invite_nb group_invite_timeout group_invite_decline group_invite_abort group_destruct_die group_construct_abort group_daemon_fail"
# The topology/locality exerciser, driven by run-topology.sh: every rank loads
# the topology its LOCAL server handed it (the hwloc shmem segment, or XML as
# the fallback -- neither path exists in a standalone process) and then compares
# PMIX_LOCALITY_STRING with every peer. It has to run across real nodes: a
# single-host run cannot tell a correct answer from one that calls everything
# local, and the producer/consumer mismatch this catches made every process
# report NO shared locality with its own node-mates.
TOPO_EXAMPLES="topology"
# The spawned-job output-forwarding exerciser, driven by run-spawn-iof.sh: a
# client-issued PMIx_Spawn that names no output directives, so the child job
# should be treated the way its parent is being treated. It has to run across
# real nodes because the question is which daemon holds the subscription and
# which one the output arrives at -- co-located, it passes against a library
# that routes nothing. See docs/how-things-work/iof_inheritance.rst.
IOF_EXAMPLES="spawn_iof"
BUILD_EXAMPLES="$GROUP_EXAMPLES group_die connect_die group_leave $EVENT_EXAMPLES $TOPO_EXAMPLES $IOF_EXAMPLES"

# The Python bindings are built with PMIx (--enable-python-bindings) and staged,
# together with the maintained test scripts from test/python and the swarm's own
# Python clients, into /opt/prte/tests-python.  Driven by run-python.sh.  This is
# the only place the bindings get exercised on Linux and across real nodes: the
# in-tree `make check` suite is single-host, and several cpuset/topology methods
# cannot run on macOS at all (no CPU-binding API behind hwloc_get_cpubind).
PYTHON_BINDINGS="${PYTHON_BINDINGS:-yes}"

# Optional Open MPI checkout, built against the PMIx and PRRTE installed here
# and driven by run-mpi-tests.sh.  Off by default: it is the longest build of
# the three.  The checkout must be autogen'd and NOT configured in-tree, since
# configure runs VPATH over a read-only bind mount of it.  Linux only.
OMPI_SRC="${OMPI_SRC:-}"

mode="${1:-linux}"

# --- make the source tree VPATH-ready (idempotent) --------------------------
prep_srcdir() {
    if [ -f "$root/config.status" ] || [ -f "$root/Makefile" ]; then
        echo ">>> make distclean (source tree had an in-tree build)"
        make -C "$root" distclean >/dev/null 2>&1 || true
    fi
    stale=""
    if [ ! -x "$root/configure" ] || [ "$root/configure.ac" -nt "$root/configure" ]; then
        stale="configure.ac"
    else
        # A Makefile.am that has outrun the Makefile.in generated from it
        # is just as stale, and is the case a branch adding a test hits.
        # An in-tree build regenerates it on the spot, which is why the
        # contributor guide says editing a Makefile.am needs no autogen -
        # but the swarm builds VPATH against a READ-ONLY mount of this
        # tree, so automake cannot run from inside the container. It
        # fails with "automake-X.Y is missing" and takes the whole build
        # down at whichever directory is out of date.
        #
        # A Makefile.am with no Makefile.in beside it is NOT stale: the
        # framework "base" directories are included into their parent's
        # Makefile rather than generating one of their own.
        while IFS= read -r am; do
            if [ -f "${am%.am}.in" ] && [ "$am" -nt "${am%.am}.in" ]; then
                stale="${am#"$root"/}"
                break
            fi
        done <<EOF
$(find "$root" -name Makefile.am -not -path "$root/.git/*")
EOF
    fi
    if [ -n "$stale" ]; then
        echo ">>> autogen.pl ($stale is newer than what it generates)"
        ( cd "$root" && ./autogen.pl )
    fi
}

# --- check a borrowed source tree, and make it buildable read-only ----------
# The Open MPI tree is lent to us, so an in-tree build there is not ours to
# distclean: say what is wrong and stop.
prep_ompi_src() {
    if [ ! -x "$OMPI_SRC/configure" ]; then
        echo "OMPI_SRC=$OMPI_SRC has no configure script -- run ./autogen.pl there" >&2
        exit 2
    fi
    if [ -f "$OMPI_SRC/config.status" ] || [ -f "$OMPI_SRC/Makefile" ]; then
        echo "OMPI_SRC=$OMPI_SRC holds an in-tree build, which a VPATH build" \
             "cannot use -- run 'make distclean' there" >&2
        exit 2
    fi
    # Automake writes a scanner's generated .c beside its .l, in the SOURCE
    # directory, which the builder mounts read-only.  Generate it here, the
    # way automake would.  The file is git-ignored in that tree.
    local lfile cfile prefix
    while IFS= read -r lfile; do
        [ -n "$lfile" ] || continue
        cfile="${lfile%.l}.c"
        [ -f "$cfile" ] && continue
        command -v flex >/dev/null 2>&1 || {
            echo "flex is needed to generate $cfile" >&2; exit 2; }
        prefix="$(sed -n 's/^AM_LFLAGS *= *-P//p' "$(dirname "$lfile")/Makefile.am" | head -1)"
        echo ">>> flex $lfile"
        flex ${prefix:+"-P$prefix"} -o "$cfile" "$lfile"
    done <<EOF
$(find "$OMPI_SRC/opal" "$OMPI_SRC/ompi" -name '*.l')
EOF
}

# --- (re)build the base image if needed -------------------------------------
build_image() {
    if [ "${1:-}" = force ] || ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
        echo ">>> docker build $IMAGE (baked PRRTE $PRRTE_REF)"
        docker build -t "$IMAGE" \
            --build-arg PRRTE_REPO="$PRRTE_REPO" \
            --build-arg PRRTE_REF="$PRRTE_REF" \
            "$here"
    else
        echo ">>> using existing image $IMAGE (./build.sh image to rebuild)"
    fi
}

# --- Linux build (in a builder container, into the shared volume) -----------
build_linux() {
    local ompi_mount=()
    if [ -n "$OMPI_SRC" ]; then
        [ -d "$OMPI_SRC" ] || { echo "OMPI_SRC=$OMPI_SRC is not a directory" >&2; exit 2; }
        OMPI_SRC="$(cd "$OMPI_SRC" && pwd)"
        prep_ompi_src
        ompi_mount=(-v "$OMPI_SRC":/ompi-src:ro)
    fi
    prep_srcdir
    build_image
    docker volume create "$VOLUME" >/dev/null

    echo ">>> building PMIx (your tree) + PRRTE ($PRRTE_REF) into volume $VOLUME"
    docker run --rm \
        -v "$root":/pmix-src:ro \
        -v "$VOLUME":/opt/prte \
        -e BUILD_EXAMPLES="$BUILD_EXAMPLES" \
        -e PYTHON_BINDINGS="$PYTHON_BINDINGS" \
        -e PRRTE_REPO="$PRRTE_REPO" \
        -e PRRTE_REF="$PRRTE_REF" \
        ${PRRTE_MOUNT[@]+"${PRRTE_MOUNT[@]}"} \
        ${ompi_mount[@]+"${ompi_mount[@]}"} \
        "$IMAGE" bash -euo pipefail -c '
            jobs=$(nproc)

            # legacy peers in both directions, so that the code for peers of
            # earlier releases is built and loaded in every suite
            opts="--enable-legacy-peers"
            [ "$PYTHON_BINDINGS" = yes ] && opts="$opts --enable-python-bindings"

            echo ">>>> PMIx from bind-mounted /pmix-src -> /opt/prte/pmix"
            mkdir -p /opt/prte/vpath-pmix && cd /opt/prte/vpath-pmix
            # Reconfigure when the build directory was configured with a
            # different set of options than we want now -- otherwise flipping
            # PYTHON_BINDINGS would be silently ignored, since the guard
            # below only asks whether *a* configure has ever run here. The
            # two options PMIx no longer has stay in the list, so a volume
            # configured with them is configured afresh.
            if [ -f config.status ]; then
                _have=" $(./config.status --config 2>/dev/null) "
                for _o in --enable-legacy-peers --enable-python-bindings --with-openssl --enable-remote-tools; do
                    case " $opts " in *" $_o "*) _want=1 ;; *) _want=0 ;; esac
                    case "$_have" in *"$_o"*) _got=1 ;; *) _got=0 ;; esac
                    if [ "$_want" != "$_got" ]; then
                        echo "   (configure options changed -- reconfiguring)"
                        rm -f config.status
                        break
                    fi
                done
            fi
            # Reconfigure when the *component set* has changed under us.
            # Automake records every configure.m4 it folded into aclocal.m4
            # as a prerequisite of aclocal.m4. Rename or delete a component
            # directory -- gds/shmem2 -> gds/shmem3, say -- and one of those
            # prerequisites no longer exists, so GNU make decides aclocal.m4
            # must be remade, shells out to aclocal-1.<n>, and dies: this
            # image ships no autotools. The build directory is then wedged
            # for good, and the message ("aclocal-1.18 is missing") points
            # nowhere near the cause. A stale prerequisite means the tree
            # has to be configured again from scratch.
            if [ -f config.status ] && [ -f Makefile ]; then
                _ts=$(sed -n "s/^top_srcdir *= *//p" Makefile | head -1)
                _stale=""
                for _m in $(sed -n "/^am__aclocal_m4_deps *=/,/[^\\\\]$/p" Makefile \
                            | tr " " "\n" | grep "\.m4$"); do
                    _m=${_m//\$(top_srcdir)/$_ts}
                    [ -e "$_m" ] || { _stale="$_m"; break; }
                done
                if [ -n "$_stale" ]; then
                    echo "   (component set changed -- $_stale is gone; reconfiguring)"
                    find . -name config.cache -delete 2>/dev/null || true
                    rm -f config.status
                fi
            fi
            [ -f config.status ] || /pmix-src/configure --prefix=/opt/prte/pmix --enable-debug $opts
            # NOTE: deliberately two statements, not "make && make install".
            # set -e does NOT fire for a failing command in a non-final
            # position of an && list, so the old form swallowed a build
            # failure and went on to report success with a stale install.
            make -j"$jobs"
            make install

            # ---- the launcher, at the HEAD of $PRRTE_REF --------------------
            # The image bakes a PRRTE clone, and that clone is exactly as old
            # as the image: "PRRTE master" stops being true the day after the
            # image is built, and rebuilding the image does NOT fix it -- the
            # `git clone` RUN layer is cached, so docker hands back the same
            # commit. A test that depends on a PRRTE-side behavior would then
            # be run against a launcher nobody can name.
            #
            # So the clone we actually build lives in the VOLUME, where it can
            # be fetched forward between runs, and the baked copy is only the
            # no-network fallback. autogen is re-run only when the commit
            # actually moved -- it is the expensive half.
            prte_src=/opt/prte/prrte-src
            if [ ! -d "$prte_src/.git" ]; then
                echo ">>>> cloning PRRTE $PRRTE_REF -> $prte_src"
                rm -rf "$prte_src"
                # Submodules after the clone, not with it: one named relative
                # to its repository (config/oac is ../../open-mpi/oac) has no
                # home beside a PRRTE clone on this host, so name such a one
                # relative to GitHub, where PRRTE itself lives.
                { git clone --quiet -b "$PRRTE_REF" "$PRRTE_REPO" "$prte_src" &&
                  git -C "$prte_src" config -f .gitmodules --get-regexp "\.url$" |
                  while read -r key url; do
                      case "$url" in
                          ../*) git -C "$prte_src" config "$key" "https://github.com/${url##*../}" ;;
                      esac
                  done &&
                  git -C "$prte_src" submodule --quiet update --init --recursive; } || {
                    echo "   (clone failed -- using the baked copy in the image)"
                    rm -rf "$prte_src"; cp -a /src/prrte "$prte_src"; }
            fi
            was=$(git -C "$prte_src" rev-parse HEAD 2>/dev/null || echo none)
            # fetch from the repository named this time: a clone made from
            # another - GitHub, say - would otherwise fetch from there, fail
            # to find a branch that lives only in a clone on this host, and
            # build whatever it had before
            git -C "$prte_src" remote set-url origin "$PRRTE_REPO" 2>/dev/null || true
            if git -C "$prte_src" fetch --quiet origin "$PRRTE_REF" 2>/dev/null; then
                git -C "$prte_src" checkout --quiet --detach FETCH_HEAD
                git -C "$prte_src" submodule --quiet update --init --recursive
            else
                echo "   (cannot reach $PRRTE_REPO -- building the PRRTE already here)"
            fi
            now=$(git -C "$prte_src" rev-parse HEAD 2>/dev/null || echo none)
            echo ">>>> PRRTE $PRRTE_REF at ${now:0:10}"
            if [ ! -x "$prte_src/configure" ] || [ "$was" != "$now" ]; then
                echo "   (source moved -- autogen)"
                ( cd "$prte_src" && ./autogen.pl > /tmp/prte-autogen.log 2>&1 ) \
                    || { tail -20 /tmp/prte-autogen.log; exit 1; }
            fi

            echo ">>>> PRRTE VPATH build -> /opt/prte/prte"
            mkdir -p /opt/prte/vpath-prte && cd /opt/prte/vpath-prte
            # A moved PRRTE source leaves this build directory stale: its
            # Makefiles carry the previous clone`s timestamps and maintainer
            # mode then tries to regenerate the build system with whatever
            # aclocal/automake version the image happens to have, which fails
            # on the unexpanded OAC macros. Start over whenever the source is
            # newer than this build directory.
            if [ -f config.status ] && [ "$prte_src/configure" -nt config.status ]; then
                echo "   (PRRTE source is newer -- reconfiguring from scratch)"
                cd / && rm -rf /opt/prte/vpath-prte && mkdir -p /opt/prte/vpath-prte
                cd /opt/prte/vpath-prte
            fi
            [ -f config.status ] || "$prte_src"/configure \
                --prefix=/opt/prte/prte --with-pmix=/opt/prte/pmix --enable-debug
            make -j"$jobs"
            make install

            echo ">>>> group example clients -> /opt/prte/tests"
            mkdir -p /opt/prte/tests
            for ex in $BUILD_EXAMPLES; do
                [ -f "/pmix-src/examples/$ex.c" ] || { echo "   (skip $ex: no source)"; continue; }
                # -rpath, not just -L: these binaries are launched by prted,
                # which does NOT give its children a login shell, so the
                # LD_LIBRARY_PATH that env.sh sets is not in scope for them.
                # With PMIx installed outside the default loader directories
                # the result is "libpmix.so.2: cannot open shared object file"
                # on every rank -- which surfaces as a whole suite of group
                # tests failing with exit code 127 and nothing pointing at the
                # link line.  (No apostrophes in here: this block is the body
                # of a single-quoted bash -c argument.)
                gcc -O0 -g -o "/opt/prte/tests/$ex" "/pmix-src/examples/$ex.c" \
                    -I/opt/prte/pmix/include -I/pmix-src/examples \
                    -L/opt/prte/pmix/lib -lpmix -Wl,-rpath,/opt/prte/pmix/lib \
                && echo "   built $ex" || echo "   FAILED to build $ex"
            done

            # Python bindings + their test scripts -> /opt/prte/tests-python
            #
            # The built extension is staged by copying rather than by pointing
            # PYTHONPATH at the VPATH build directory: the nodes mount the
            # volume read-only, and a single directory holding both pmix*.so and
            # the scripts keeps the run-time environment to one PYTHONPATH entry.
            # We do NOT use `make install` for this -- its install-exec-local
            # runs `setup.py install`, which newer setuptools have removed.
            if [ "$PYTHON_BINDINGS" = yes ]; then
                echo ">>>> Python bindings + test scripts -> /opt/prte/tests-python"
                rm -rf /opt/prte/tests-python
                mkdir -p /opt/prte/tests-python
                so=$(ls -d /opt/prte/vpath-pmix/bindings/python/build/lib.*/pmix*.so 2>/dev/null | head -1)
                if [ -n "$so" ]; then
                    cp "$so" /opt/prte/tests-python/
                    # the maintained scripts, plus the swarm-specific clients
                    cp /pmix-src/test/python/*.py /opt/prte/tests-python/ 2>/dev/null || true
                    cp /pmix-src/contrib/dockerswarm/python/*.py /opt/prte/tests-python/ 2>/dev/null || true
                    chmod +x /opt/prte/tests-python/*.py 2>/dev/null || true
                    echo "   staged $(basename "$so") + $(ls /opt/prte/tests-python/*.py | wc -l) scripts"
                    # The Python ports of the C examples get their own
                    # directory: examples/python and test/python both carry a
                    # client.py and a server.py, so they cannot share one.
                    rm -rf /opt/prte/tests-examples
                    mkdir -p /opt/prte/tests-examples
                    cp /pmix-src/examples/python/*.py /opt/prte/tests-examples/ 2>/dev/null || true
                    # the extension goes here too, so a script in this
                    # directory imports pmix by Python`s script-directory rule
                    # with no PYTHONPATH at all. That matters for the examples
                    # that PMIx_Spawn a child job: the child is a new job and
                    # does not inherit prterun`s -x forwarding.
                    cp "$so" /opt/prte/tests-examples/
                    chmod +x /opt/prte/tests-examples/*.py 2>/dev/null || true
                    echo "   staged $(ls /opt/prte/tests-examples/*.py | wc -l) example ports"
                else
                    echo "   FAILED: no pmix*.so was built -- check the configure summary above"
                fi
            fi

            # Open MPI, if a checkout was mounted.  --with-prrte names the
            # install above, so mpirun runs this PRRTE and this PMIx.  Fortran
            # and OpenSHMEM are off because nothing here uses them.
            if [ -d /ompi-src ]; then
                echo ">>>> Open MPI VPATH build -> /opt/prte/ompi"
                mkdir -p /opt/prte/vpath-ompi && cd /opt/prte/vpath-ompi
                ompi_args="--prefix=/opt/prte/ompi --with-pmix=/opt/prte/pmix --with-prrte=/opt/prte/prte --disable-mpi-fortran --disable-oshmem --disable-sphinx"
                if [ ! -f config.status ] || [ /ompi-src/configure -nt config.status ] ||
                   [ "$(cat .configure-args 2>/dev/null)" != "$ompi_args" ]; then
                    cd / && rm -rf /opt/prte/vpath-ompi && mkdir -p /opt/prte/vpath-ompi
                    cd /opt/prte/vpath-ompi
                    /ompi-src/configure $ompi_args
                    echo "$ompi_args" > .configure-args
                fi
                make -j"$jobs"
                make install

                echo ">>>> MPI test programs -> /opt/prte/ompi/bin"
                /opt/prte/ompi/bin/mpicc -O0 -g -o /opt/prte/ompi/bin/ring_c \
                    /ompi-src/examples/ring_c.c
                /opt/prte/ompi/bin/mpicc -O0 -g -Wall -o /opt/prte/ompi/bin/mpi_exchange \
                    /pmix-src/contrib/dockerswarm/mpi_exchange.c
            fi

            # runtime env for login shells (node-entrypoint handles ld.so)
            printf "export PATH=/opt/prte/prte/bin:/opt/prte/tests:\$PATH\nexport LD_LIBRARY_PATH=/opt/prte/prte/lib:/opt/prte/pmix/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}\nexport PYTHONPATH=/opt/prte/tests-python:/opt/prte/tests-examples\${PYTHONPATH:+:\$PYTHONPATH}\n" \
                > /opt/prte/env.sh
            if [ -d /ompi-src ]; then
                printf "export PATH=/opt/prte/ompi/bin:\$PATH\n" >> /opt/prte/env.sh
            fi
            echo ">>>> done: PMIx in /opt/prte/pmix, PRRTE in /opt/prte/prte, tests in /opt/prte/tests"
        '
    echo ">>> Linux build complete."
    if [ -z "$SWARM_ENV" ]; then
        echo ">>> next: docker compose up -d && ./run-tests.sh linux"
    else
        # Say it with the variable: compose reads PMIX_SWARM from the
        # environment of the compose command, and a plain `docker compose
        # up -d` brings up the DEFAULT swarm against the default volume,
        # leaving this build sitting in $VOLUME unused.
        echo ">>> next: ${SWARM_ENV}docker compose up -d && ${SWARM_ENV}./run-tests.sh linux"
        echo ">>>       (swarm '$PMIX_SWARM': containers ${NODE}1..10, volume $VOLUME)"
    fi
}

# --- macOS build (native, on this host; single-host smoke) ------------------
build_macos() {
    prep_srcdir
    local pfx="$root/vpath-macos-pmix/install"
    echo ">>> PMIx native VPATH build -> $pfx"
    mkdir -p "$root/vpath-macos-pmix" && cd "$root/vpath-macos-pmix"
    [ -f config.status ] || "$root/configure" --prefix="$pfx" --enable-debug ${EXTRA_CONFIGURE_ARGS:-}
    make -j"$(sysctl -n hw.ncpu)" && make install

    local psrc="$root/vpath-macos-prte/src"
    if [ ! -d "$psrc" ]; then
        echo ">>> cloning PRRTE $PRRTE_REF -> $psrc"
        git clone --recursive -b "$PRRTE_REF" "$PRRTE_REPO" "$psrc"
        ( cd "$psrc" && ./autogen.pl )
    fi
    echo ">>> PRRTE native build -> $root/vpath-macos-prte/install"
    mkdir -p "$root/vpath-macos-prte/build" && cd "$root/vpath-macos-prte/build"
    [ -f config.status ] || "$psrc/configure" \
        --prefix="$root/vpath-macos-prte/install" --with-pmix="$pfx" --enable-debug \
        ${EXTRA_CONFIGURE_ARGS:-}
    make -j"$(sysctl -n hw.ncpu)" && make install

    echo ">>> group example clients -> $root/vpath-macos-prte/install/bin"
    for ex in $BUILD_EXAMPLES; do
        [ -f "$root/examples/$ex.c" ] || continue
        # see the Linux build above for why this needs -rpath and not just -L
        gcc -O0 -g -o "$root/vpath-macos-prte/install/bin/$ex" "$root/examples/$ex.c" \
            -I"$pfx/include" -I"$root/examples" -L"$pfx/lib" -lpmix \
            -Wl,-rpath,"$pfx/lib" \
        && echo "   built $ex" || echo "   FAILED to build $ex"
    done
    echo ">>> macOS build complete."
    echo ">>> next: ./run-tests.sh macos"
}

case "$mode" in
    linux) build_linux ;;
    macos) build_macos ;;
    image) prep_srcdir; build_image force ;;
    *) echo "usage: $0 [linux|macos|image]" >&2; exit 2 ;;
esac
