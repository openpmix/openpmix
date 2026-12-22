#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# Shared by build.sh, cluster-setup.sh and every run-*.sh.
# SOURCED, never executed:  . "$(dirname "$0")/swarm-common.sh"
#
# What lives here is what those scripts have to agree on.
#
# 1. WHICH SWARM.  Every global name this harness claims -- the compose
#    project, the ten container names, the build volume, and (by way of the
#    project name) the docker network -- is derived from $PMIX_SWARM, so a
#    second clone of openpmix on the same host can drive its own swarm instead
#    of fighting over this one.  Unset, it is "pmix" and every name is exactly
#    what it has always been.
#
# 2. HOW A NODE IS CLEANED.  The runners each used to carry their own
#    copy of cleanup_swarm, and the copies had already drifted.  One copy is
#    one place to fix, which is the whole point: an incomplete sweep does not
#    fail the case that caused it, it fails the next several with a message
#    about "multiple possible servers".
#
# 3. HOW A NODE IS REACHED, what is checked before a suite starts, and how it
#    compiles its programs.  With $mode set to "cluster" before this file is
#    sourced, all of that is done on real nodes: see cluster-common.sh.
#

HARNESS_MODE=swarm
[ "${mode:-}" != cluster ] || HARNESS_MODE=cluster

# --- the programs built ahead of the suites ---------------------------------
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
BUILD_EXAMPLES="group group_bootstrap group_dmodex group_lcl_cid asyncgroup
    multi_nspace_group group_die connect_die group_leave $EVENT_EXAMPLES $TOPO_EXAMPLES $IOF_EXAMPLES"

# --- which swarm ------------------------------------------------------------
PMIX_SWARM="${PMIX_SWARM:-pmix}"
# Reject what docker would reject, rather than leaving it to surface as a
# confusing compose error.  The filter runs through LC_ALL=C tr and not a
# shell [a-z] range because in a UTF-8 locale that range follows collation
# order and matches 'B' quite happily -- so the obvious form of this test
# accepts "Bad_Name".  The leading-character check uses a literal set for the
# same reason.
case "$PMIX_SWARM" in [_-]*) PMIX_SWARM="" ;; esac
if [ -z "$PMIX_SWARM" ] || \
   [ "$PMIX_SWARM" != "$(printf '%s' "$PMIX_SWARM" | LC_ALL=C tr -cd 'a-z0-9_-')" ]; then
    echo "PMIX_SWARM must be lowercase [a-z0-9_-] and start with a letter or digit" >&2
    exit 2
fi

NODE="$PMIX_SWARM-node"                 # container names: ${NODE}1 .. ${NODE}10
VOLUME="${VOLUME:-$PMIX_SWARM-build}"
# NOT per-swarm: the image is read-only to a running swarm and expensive to
# build (it clones and autogens PRRTE), so two swarms share one.  The cost is
# that rebuilding it moves it under the other swarm's feet, and that swarm's
# containers then fail the "running the current image" preflight until they
# are recreated.
IMAGE="${IMAGE:-pmix-swarm:latest}"
# Prefix for the compose commands the scripts suggest in diagnostics: empty
# for the default swarm, "PMIX_SWARM=<name> " otherwise, because compose reads
# the variable from the environment of the compose command itself.
SWARM_ENV=""
[ "$PMIX_SWARM" = pmix ] || SWARM_ENV="PMIX_SWARM=$PMIX_SWARM "

# --- driving a node ---------------------------------------------------------
# run a command on the head node (login env so PATH/LD_LIBRARY_PATH are set)
RUN() { docker exec -e PRTE_ALLOW_RUN_AS_ROOT=1 -e PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1 \
            "${NODE}1" bash -lc ". /opt/prte/env.sh; $*"; }
ON()  { docker exec "$NODE$1" bash -lc ". /opt/prte/env.sh 2>/dev/null; ${*:2}"; }
# Like ON, for a URI or a namespace that a later command will be given back.
# See cluster-common.sh, where the two differ.
RAW() { ON "$@"; }
NNODES=10
PSOPT=""                # narrows pkill and pgrep to one user, on a cluster
have_nodes() { [ "$1" -le "$NNODES" ]; }
# is every node<N> of this --host list there?
have_hosts() {
    local n
    for n in $(printf '%s' "$1" | grep -oE 'node[0-9]+' | tr -d a-z); do
        have_nodes "$n" || return 1
    done
}
prted_count() { local c=0 n; for n in "$@"; do ON "$n" "pgrep $PSOPT -x prted" >/dev/null 2>&1 && c=$((c+1)); done; echo "$c"; }

# Refuse to run against a swarm that is not up, and say which one we looked
# for: forgetting PMIX_SWARM on the compose command (compose interpolates
# docker-compose.yml, so it has to be in THAT command's environment) brings up
# the default swarm instead, and a bare "swarm not up" sends you looking for a
# docker problem you do not have.
swarm_up_or_die() {
    docker ps --format '{{.Names}}' | grep -qx "${NODE}1" && return 0
    echo "swarm '$PMIX_SWARM' not up -- no container named ${NODE}1" >&2
    echo "run: ${SWARM_ENV}docker compose up -d" >&2
    [ -z "$SWARM_ENV" ] || \
        echo "     (and ${SWARM_ENV}./build.sh first, so volume $VOLUME exists)" >&2
    exit 2
}

# --- cleaning a node --------------------------------------------------------
# What must not survive into the next test, on one node.  Each tool has its
# OWN session-dir prefix -- prte.XXXXXX for the HNP, prtrn.XXXXXX for prterun,
# prted.XXXXXX for a daemon standing on its own, prun.XXXXXX for prun itself,
# and ompi.XXXXXX for anything run under the ompi personality -- and every one
# of them holds a pmix.* server rendezvous file.  A system-level server drops
# one straight into the tmpdir as well.  Leaving any behind is what makes the
# next tool report "multiple possible servers ... connection handles have been
# read from files named pmix.*" and fail to find the DVM, so clear them all:
# the prefixes we know by name, and then whatever pmix* is still standing in
# the tmpdir or one level below it, which catches the session dir of a tool
# this list has not heard of.  The nodes leave TMPDIR unset, so that tmpdir is
# /tmp -- as every other path in this harness assumes.
#
# The tools are killed too, not just the daemons: a live prun or pterm is
# holding a rendezvous file of its own, and reaping it is the point of a
# teardown.
SWARM_CLEAN='
    for t in prted prte prterun prun pterm; do pkill -9 -x $t 2>/dev/null; done
    rm -rf /tmp/prte.* /tmp/prted.* /tmp/prtrn.* /tmp/prun.* /tmp/ompi.* \
           /tmp/pmix* 2>/dev/null
    find /tmp -maxdepth 2 -name "pmix*" -prune -exec rm -rf {} + 2>/dev/null
    true'
cleanup_swarm() {
    for n in $(seq 1 10); do
        docker exec "$NODE$n" sh -c "$SWARM_CLEAN"
    done
}

[ "$HARNESS_MODE" = swarm ] || . "$(dirname "${BASH_SOURCE[0]}")/cluster-common.sh"

# --- before a suite starts --------------------------------------------------
# $1 = the most nodes that any case in the suite cannot do without.
# Returns non-zero, having said why, when the suite cannot run.
suite_preflight() {
    local need="$1" imgid cimg n stale=""

    if [ "$HARNESS_MODE" = cluster ]; then
        cluster_preflight || return 1
        if ! have_nodes "$need"; then
            skp "this suite needs $need nodes, and there are $NNODES"
            return 1
        fi
    else
        swarm_up_or_die
        banner "preflight: containers are running the current image"
        # The nodes are long-lived containers while the install they read is
        # replaced under them.  One that predates the current image runs
        # against libraries the builder did not have, and what you see is a
        # missing header or an undefined symbol in whichever case gets there
        # first, with nothing in the message about containers.
        imgid=$(docker images --no-trunc --format '{{.ID}}' "$IMAGE" 2>/dev/null | head -1)
        for n in $(seq 1 10); do
            cimg=$(docker inspect "$NODE$n" --format '{{.Image}}' 2>/dev/null)
            [ "$cimg" = "$imgid" ] || stale="$stale node$n"
        done
        if [ -n "$stale" ]; then
            bad "containers predate $IMAGE:$stale"
            echo "     Recreate them: ${SWARM_ENV}docker compose up -d --force-recreate" >&2
            echo "     (from contrib/dockerswarm, so the pinned project name applies)" >&2
            return 1
        fi
        ok "all 10 containers are on the current $IMAGE"
    fi

    # The programs must link the PMIx under test, which is the installed one
    # and never one baked into the image.
    banner "preflight: PMIx and PRRTE installed"
    if ! RUN 'command -v prterun prte prun pterm >/dev/null'; then
        bad "PRRTE's tools are missing -- did ./build.sh run?"
        return 1
    fi
    if ! ON 1 'test -f /opt/prte/pmix/include/pmix_common.h'; then
        bad "no PMIx headers under $(real_path /opt/prte/pmix) -- did ./build.sh run?"
        return 1
    fi
    ok "prterun/prte/prun/pterm on PATH, and PMIx under $(real_path /opt/prte/pmix)"
}

# what a path the cases use is really called
real_path() { if [ "$HARNESS_MODE" = cluster ]; then to_real "$1"; else printf '%s' "$1"; fi; }

# Compile programs from examples/ against the PMIx under test.
# $1 = directory under /opt/prte, the rest = their names.
#
# In the swarm that takes a container of its own, because the nodes mount the
# volume read-only.  -rpath, not just -L: prted does not give its children a
# login shell, so the LD_LIBRARY_PATH that env.sh sets does not reach them.
# -I examples is for examples.h, which is not installed.
build_examples() {
    local dir="$1" pfx ex rc=0; shift
    if [ "$HARNESS_MODE" = cluster ]; then
        dir="$(real_path "$dir")"; pfx="$(real_path /opt/prte/pmix)"
        mkdir -p "$dir" || return 1
        for ex in "$@"; do
            ${CC:-cc} -O0 -g -o "$dir/$ex" "$CL_SRC/examples/$ex.c" \
                -I"$pfx/include" -I"$CL_SRC/examples" \
                -L"$pfx/lib" -lpmix -Wl,-rpath,"$pfx/lib" || rc=1
        done
        return $rc
    fi
    docker run --rm \
        -v "$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)":/pmix-src:ro \
        -v "$VOLUME":/opt/prte \
        "$IMAGE" bash -euo pipefail -c '
            dir="$1"; shift
            mkdir -p "$dir"
            for ex in "$@"; do
                gcc -O0 -g -o "$dir/$ex" "/pmix-src/examples/$ex.c" \
                    -I/opt/prte/pmix/include -I/pmix-src/examples \
                    -L/opt/prte/pmix/lib -lpmix -Wl,-rpath,/opt/prte/pmix/lib
            done
        ' build "$dir" "$@"
}

# For a suite with nothing to run on a cluster.
container_only() {
    banner "$(basename "$0")"
    skp "container only: $1"
}

# --- macOS: keep this run inside its own clone ------------------------------
# The native subsets run on the developer's own machine, where another clone
# of openpmix may be running this very same script.  Nothing may reach a
# process or a file that clone owns, which takes both of:
#
#  - every tool and example is started by ABSOLUTE path out of THIS clone's
#    install ($MAC_BIN, never PATH), so "is this process mine" is a question
#    about the argv -- which is what mypgrep/mypkill ask.  A bare
#    `pkill -9 prterun` kills the other clone's launcher; a bare
#    `pgrep -x prte` is worse still, because it reports the other clone's DVM
#    as ours and the case then passes on a process this run never started.
#  - PRRTE gets a PRIVATE TMPDIR, so the session dirs -- and the pmix.*
#    rendezvous files inside them, which a -9'd tool never removes -- land
#    somewhere only this run will ever delete.  It is made under /tmp rather
#    than beside the build because the rendezvous socket path has to fit in
#    sun_path (104 bytes on Darwin) and the per-user $TMPDIR a Mac hands out
#    is already half of that.
#
# MAC_BIN/MAC_BRE/MAC_TMP are globals on purpose: the traps fire after the
# calling function has returned, and a local would be out of scope by then --
# which would silently leave the private directory behind on every run.
MAC_BIN=""
MAC_BRE=""
MAC_TMP=""
mac_isolate() {                 # $1 = install prefix whose bin/ we will drive
    MAC_BIN="$1/bin"
    MAC_BRE="$(printf '%s' "$MAC_BIN" | sed 's/[].[^$*+?(){}|\\]/\\&/g')"
    MAC_TMP="$(mktemp -d /tmp/pmixsuite.XXXXXX)" || {
        echo "cannot create a private TMPDIR under /tmp" >&2; exit 2; }
    export TMPDIR="$MAC_TMP"
    trap mac_done EXIT
    trap 'mac_done; exit 130' INT TERM
}
mypgrep() { pgrep -f "^$MAC_BRE/$1( |\$)" >/dev/null 2>&1; }
mypkill() { pkill -9 -f "^$MAC_BRE/$1( |\$)" 2>/dev/null; true; }
# Reap every process this run started -- the launcher and the example clients
# alike, since both were exec'd out of $MAC_BIN -- and the session dirs they
# left.  Session dirs only, not the whole private directory: a caller may keep
# a capture file there (mktemp honors TMPDIR) and read it after calling this.
# Everything named is unambiguously ours, pmix* included, because the
# directory it sits in is.
macpk() {
    pkill -9 -f "^$MAC_BRE/" 2>/dev/null
    rm -rf "${TMPDIR:?}"/prte.* "${TMPDIR:?}"/prted.* "${TMPDIR:?}"/prtrn.* \
           "${TMPDIR:?}"/prun.* "${TMPDIR:?}"/ompi.* "${TMPDIR:?}"/pmix* 2>/dev/null
    true
}
# However we leave, ^C included: the private dir holds only this run's session
# dirs, so there is nothing in it worth keeping.
mac_done() {
    [ -z "$MAC_BRE" ] || pkill -9 -f "^$MAC_BRE/" 2>/dev/null
    [ -z "$MAC_TMP" ] || rm -rf "$MAC_TMP"
    true
}
