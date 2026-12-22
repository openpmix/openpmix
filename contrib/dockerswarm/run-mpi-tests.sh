#!/bin/bash
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# Run Open MPI jobs across the container swarm, on the PMIx and PRRTE that
# build.sh installed.
#
#   OMPI_SRC=/path/to/ompi ./build.sh && docker compose up -d
#   ./run-mpi-tests.sh
#   ./run-mpi-tests.sh cluster  # on a real cluster: README section 23
#
# Prints PASS/FAIL per test and a summary; exits non-zero if anything failed.
# See README section 22.

set -uo pipefail

mode="${1:-linux}"
pass=0 fail=0 skip=0
ok()   { pass=$((pass+1)); printf '  \033[32mPASS\033[0m %s\n' "$1"; }
bad()  { fail=$((fail+1)); printf '  \033[31mFAIL\033[0m %s\n' "$1"; }
skp()  { skip=$((skip+1)); printf '  \033[33mSKIP\033[0m %s\n' "$1"; }
banner() { printf '\n=== %s ===\n' "$1"; }

case "$mode" in
    linux|cluster) ;;
    *) echo "usage: $0 [linux|cluster]" >&2; exit 2 ;;
esac

. "$(dirname "$0")/swarm-common.sh"

BIN=/opt/prte/ompi/bin
FOUR="node1:2,node2:2,node3:2,node4:2"
EIGHT="node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1,node8:1"

# run mpirun on the head node: output in $OUT, exit status in $RC.  The
# timeout turns a hang into a failure; the outer one covers mpirun itself.
MPIRUN() {
    cleanup_swarm
    OUT="$(RUN "OMPI_ALLOW_RUN_AS_ROOT=1 OMPI_ALLOW_RUN_AS_ROOT_CONFIRM=1 \
                timeout -k 10 120 ${ENVARS:-} $BIN/mpirun --timeout 90 $* 2>&1")"
    RC=$?
}
show() { echo "$OUT" | tail -40 | sed 's/^/       | /'; }

finish() {
    printf '\n================  %d passed, %d failed, %d skipped  ================\n' \
           "$pass" "$fail" "$skip"
    [ "$fail" -eq 0 ]
    exit
}

suite_preflight 4 || finish
if [ "$HARNESS_MODE" = cluster ] && [ -z "${PMIX_CLUSTER_OMPI_PREFIX:-}" ]; then
    skp "no Open MPI named: set PMIX_CLUSTER_OMPI_PREFIX"
    finish
fi

banner "preflight: Open MPI uses the PMIx and PRRTE under test"
if ! RUN "test -x $BIN/mpirun && test -x $BIN/ring_c && test -x $BIN/mpi_exchange"; then
    bad "no Open MPI in the volume -- run: ${SWARM_ENV}OMPI_SRC=/path/to/ompi ./build.sh"
    exit 1
fi
# Open MPI carries its own copies of both and installs them when it does not
# use external ones, so check for those, and then what the programs load.
# LD_LIBRARY_PATH is cleared because prted does not set it for its children.
libs="$(RUN "ls $BIN/../lib | grep -E '^lib(pmix|prrte)\\.so'")"
if [ -z "$libs" ]; then
    ok "Open MPI did not install a PMIx or PRRTE of its own"
else
    bad "Open MPI installed its own: $(echo "$libs" | tr '\n' ' ')"
fi
# by its real path, since either may be reached through a link
want="$(RUN 'cd /opt/prte/pmix/lib && pwd -P')/"
lib="$(RUN "env -u LD_LIBRARY_PATH ldd $BIN/ring_c $BIN/../lib/libopen-pal.so" | awk '/libpmix\.so/ {print $3}' | sort -u)"
[ -z "$lib" ] || lib="$(RUN "readlink -f $lib" | sort -u)"
case "$lib" in
    "$want"libpmix.so*) ok "MPI programs load $lib" ;;
    *) bad "MPI programs load '$lib', not the PMIx under test" ;;
esac

banner "mpirun places processes on every node"
MPIRUN "--host $FOUR -np 8 --map-by node hostname"
want="$(printf 'node%s\n' 1 1 2 2 3 3 4 4)"
got="$(echo "$OUT" | grep -xE 'node[0-9]+' | sort)"
if [ "$RC" = 0 ] && [ "$got" = "$want" ]; then
    ok "8 processes, two on each of 4 nodes"
else
    bad "hostname (rc=$RC)"; show
fi

banner "ring across 4 nodes"
MPIRUN "--host $FOUR -np 8 --map-by node $BIN/ring_c"
n=$(echo "$OUT" | grep -cE 'Process [0-7] exiting')
if [ "$RC" = 0 ] && [ "$n" = 8 ]; then
    ok "ring_c completed on all 8 ranks"
else
    bad "ring_c (rc=$RC, $n of 8 ranks finished)"; show
fi

# Every rank talks to every other rank, one rank per node so that no answer
# comes from a node-mate's data.  When the fence in MPI_Init collects, each
# server already holds everything; when it does not, a server has to ask the
# peer's server (direct modex), once for each of the 7 remote ranks.  Count
# those requests: without that, the second case could pass while doing the
# same thing as the first.
#
# async_modex is off so that the peers are fetched with PMIx_Get.  With it on
# and the fence not collecting, Open MPI fetches them with PMIx_Get_nb and
# frees the key before the callback (ompi_modex_proc_fetch), so now and then
# the servers are asked for a key that does not exist and the job hangs.
exchange() {        # $1 = pmix_base_collect_data; sets DMODX
    ENVARS="env OMPI_MCA_pmix_base_async_modex=0 OMPI_MCA_pmix_base_collect_data=$1" \
        MPIRUN "--host $EIGHT -np 8 --map-by node --leave-session-attached" \
               "--prtemca pmix_server_verbose 2 $BIN/mpi_exchange"
    DMODX=$(echo "$OUT" | grep -ac 'DMODX REQ FOR')
    [ "$RC" = 0 ] && echo "$OUT" | grep -aq 'EXCHANGE OK ranks=8 nodes=8 errors=0'
}

banner "all-to-all exchange across 8 nodes"
if ! have_nodes 8; then
    skp "both exchanges need 8 nodes, and there are $NNODES"
elif ! exchange 1; then
    bad "exchange with a collecting fence (rc=$RC)"; show
else
    ok "fence collects the modex ($DMODX direct modex requests)"
fi
if ! have_nodes 8; then
    :
elif ! exchange 0; then
    bad "exchange with direct modex (rc=$RC)"; show
elif [ "$DMODX" -lt 56 ]; then
    bad "exchange passed with $DMODX direct modex requests, not the 56 it needs"
else
    ok "servers fetch the modex from each other ($DMODX direct modex requests)"
fi

banner "nothing left behind"
n=$(prted_count 1 2 3 4 5 6 7 8 9 10)
if [ "$n" = 0 ]; then
    ok "no prted still running"
else
    bad "prted still running on $n nodes"
fi
cleanup_swarm

finish
