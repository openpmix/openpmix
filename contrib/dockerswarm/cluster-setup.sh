#!/bin/bash
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# Prepare a real cluster to run these suites, as ./run-*.sh cluster.
#
# Install PMIx and PRRTE first, where every node sees them at the same path.
# This checks the nodes, compiles the programs that no suite compiles for
# itself, runs one small job, and prints the settings to export.
#
# See README section 23.

set -uo pipefail

usage() {
    cat <<'USAGE'
usage: cluster-setup.sh [options]
  --prefix DIR        the PMIx to test   (default: the one PRRTE uses)
  --prrte DIR         PRRTE, built with it          (default: from PATH)
  --ompi DIR          Open MPI, for run-mpi-tests.sh     (default: none)
  --pmix-build DIR    where PMIx was built, for run-python.sh: it holds the
                      Python bindings   (default: the top of this source)
  --nodes a,b,c       the nodes, head node first
  --hostfile FILE     ...or one per line    (default: from the allocation)
  --stage DIR         where the programs go, seen by every node
                                       (default: <prefix>/cluster-tests)
  --rsh CMD           how to reach a node   (default: ssh with no prompts)
  --check-only        check the nodes and compile nothing
Each has a PMIX_CLUSTER_* variable, which this prints when it is done.
USAGE
}

mode=cluster
build=1
pmix_build=""
while [ $# -gt 0 ]; do
    case "$1" in
        --check-only) build=0; shift; continue ;;
        -h|--help)    usage; exit 0 ;;
    esac
    [ $# -ge 2 ] || { usage >&2; exit 2; }
    case "$1" in
        --prefix)     export PMIX_CLUSTER_PREFIX="$2" ;;
        --prrte)      export PMIX_CLUSTER_PRRTE_PREFIX="$2" ;;
        --ompi)       export PMIX_CLUSTER_OMPI_PREFIX="$2" ;;
        --pmix-build) pmix_build="$2" ;;
        --nodes)      export PMIX_CLUSTER_NODES="$2" ;;
        --hostfile)   export PMIX_CLUSTER_HOSTFILE="$2" ;;
        --stage)      export PMIX_CLUSTER_STAGE="$2" ;;
        --rsh)        export PMIX_CLUSTER_RSH="$2" ;;
        *) usage >&2; exit 2 ;;
    esac
    shift 2
done

fail=0
ok()     { printf '  \033[32mPASS\033[0m %s\n' "$1"; }
bad()    { fail=$((fail+1)); printf '  \033[31mFAIL\033[0m %s\n' "$1"; }
skp()    { printf '  \033[33mSKIP\033[0m %s\n' "$1"; }
banner() { printf '\n=== %s ===\n' "$1"; }

. "$(dirname "$0")/swarm-common.sh"

suite_preflight 2 || exit 1

if [ "$build" = 1 ]; then
    banner "programs for run-tests.sh, run-group-events.sh and run-topology.sh"
    if build_examples /opt/prte/tests $BUILD_EXAMPLES; then
        ok "compiled into $CL_STAGE/tests"
    else
        bad "not everything compiled"
    fi

    banner "Python bindings, for run-python.sh"
    so=$(ls -d "${pmix_build:-$CL_SRC}"/bindings/python/build/lib.*/pmix*.so 2>/dev/null | head -1)
    if [ -z "$so" ]; then
        skp "none under ${pmix_build:-$CL_SRC}: configure with --enable-python-bindings"
    elif mkdir -p "$CL_STAGE/tests-python" "$CL_STAGE/tests-examples" &&
         cp "$so" "$CL_SRC"/test/python/*.py "$CL_SRC"/contrib/dockerswarm/python/*.py \
            "$CL_STAGE/tests-python/" &&
         cp "$so" "$CL_SRC"/examples/python/*.py "$CL_STAGE/tests-examples/"; then
        ok "copied to $CL_STAGE/tests-python"
    else
        bad "could not copy them to $CL_STAGE/tests-python"
    fi

    if [ -n "$CL_OMPI" ]; then
        banner "MPI programs, for run-mpi-tests.sh"
        # beside mpirun, where run-mpi-tests.sh and build.sh put them
        if [ ! -x "$CL_OMPI/bin/ring_c" ]; then
            bad "no $CL_OMPI/bin/ring_c: compile examples/ring_c.c of Open MPI there"
        fi
        if "$CL_OMPI/bin/mpicc" -O0 -g -o "$CL_OMPI/bin/mpi_exchange" \
                "$CL_SRC/contrib/dockerswarm/mpi_exchange.c"; then
            ok "compiled mpi_exchange into $CL_OMPI/bin"
        else
            bad "could not compile mpi_exchange into $CL_OMPI/bin"
        fi
    fi
fi

banner "one job across the first two nodes"
out="$(RUN 'prterun --host node1:1,node2:1 -np 2 --map-by node --timeout 60 hostname 2>&1')"
if [ "$(printf '%s\n' "$out" | grep -xE 'node[12](\..*)?' | sort -u | grep -c .)" = 2 ]; then
    ok "a process ran on each"
else
    bad "prterun: $(printf '%s' "$out" | tr '\n' ' ' | tail -c 300)"
fi
cleanup_swarm

echo
if [ "$fail" != 0 ]; then
    echo "Not ready: see the failures above."
    exit 1
fi
echo "Ready. Export these, and run the suites:"
echo
echo "    export PMIX_CLUSTER_PREFIX=$(_shq "$CL_PMIX")"
echo "    export PMIX_CLUSTER_PRRTE_PREFIX=$(_shq "$CL_PRRTE")"
[ -z "$CL_OMPI" ] || echo "    export PMIX_CLUSTER_OMPI_PREFIX=$(_shq "$CL_OMPI")"
echo "    export PMIX_CLUSTER_NODES=$(printf '%s,' "${NODEHOST[@]:1}" | sed 's/,$//')"
echo "    export PMIX_CLUSTER_STAGE=$(_shq "$CL_STAGE")"
[ -z "${PMIX_CLUSTER_RSH:-}" ] || echo "    export PMIX_CLUSTER_RSH=$(_shq "$PMIX_CLUSTER_RSH")"
echo "    ./run-tests.sh cluster"
