#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# Reach real nodes with ssh instead of containers with docker.
# SOURCED by swarm-common.sh in `cluster` mode, never executed. README.md
# section 23 says how to run it and lists the PMIX_CLUSTER_* settings.
#
# The cases keep the names they use in the swarm: node1 is the head node,
# node2..node<N> the rest, the install is under /opt/prte and the source is
# /pmix-src. A command on its way out has those replaced by the real ones,
# and output on its way back has the real host names replaced by node<N>, so
# that `grep -c node2` still means "ran on the second node".
#
# THREE RULES FOR A NEW CASE:
#
#  - Something left running must have its output redirected, inside the
#    command. `docker exec` returns when the process it started exits; a pipe
#    stays open for as long as anything holds it.
#  - Read a URI or a namespace that a later command is given back with RAW,
#    not RUN or ON: it holds the host's own name, and has to be returned as
#    it was.
#  - Delete only what the case made. /tmp here is a real machine's.

# sed closes the pipe with its own status, so the command's has to win
set -o pipefail

NNODES=0
NODEHOST=("")
REV_SED=""                      # real host names -> node<N>
PSOPT="-u $(id -u)"             # pkill and pgrep: this user's only
CL_RSH="${PMIX_CLUSTER_RSH:-ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new}"
CL_LOCAL_HEAD=1                 # is node1 this machine?
CL_PMIX=""
CL_PRRTE=""
CL_OMPI="${PMIX_CLUSTER_OMPI_PREFIX:-}"
CL_STAGE=""
CL_PRO=""                       # what every command runs under
CL_SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

_shq() { local s=${1//\'/\'\\\'\'}; printf "'%s'" "$s"; }

# Two passes over the names, so that node1 does not match in node10 and a
# host that is really called node<M> is not renamed twice. \003 marks a name
# that RAW read, which is not ours to change.
to_real() {
    local s=$1 i
    for ((i=NNODES; i>=1; i--)); do s=${s//node$i/$'\001'$i$'\002'}; done
    for ((i=NNODES; i>=1; i--)); do s=${s//$'\001'$i$'\002'/${NODEHOST[i]}}; done
    s=${s//$'\003'/}
    # by way of markers again: a real path may hold /opt/prte/pmix itself
    s=${s//\/opt\/prte\/env.sh/$'\004'e}
    s=${s//\/opt\/prte\/tests/$'\004't}
    s=${s//\/opt\/prte\/pmix/$'\004'm}
    s=${s//\/opt\/prte\/prte/$'\004'r}
    [ -z "$CL_OMPI" ] || s=${s//\/opt\/prte\/ompi/$'\004'o}
    s=${s//\/pmix-src/$'\004's}
    s=${s//$'\004'e//dev/null}                  # CL_PRO has set it all
    s=${s//$'\004't/$CL_STAGE/tests}
    s=${s//$'\004'm/$CL_PMIX}
    s=${s//$'\004'r/$CL_PRRTE}
    s=${s//$'\004'o/$CL_OMPI}
    s=${s//$'\004's/$CL_SRC}
    printf '%s' "$s"
}

# Run "$@" with real host names turned back into node<N> on both streams,
# keeping the two apart. The 3>&- matters: a daemon left behind would
# otherwise hold the filter's pipe open and the case would never return.
_relabel() {
    if [ -z "$REV_SED" ]; then "$@"; return; fi
    { "$@" 2>&1 1>&3 3>&- | sed -e "$REV_SED" >&2; } 3>&1 | sed -e "$REV_SED"
}

# The script travels on stdin, so nothing re-parses it on the way. It is one
# brace group reading /dev/null: the shell takes in all of it before running
# any, and a launcher forwarding its stdin does not swallow the rest.
_exec() {
    local n=$1; shift
    [ "$n" -le "$NNODES" ] || return 1      # no such node, so nothing on it
    printf '%s\n{\n%s\n} </dev/null\n' "$CL_PRO" "$(to_real "$*")" |
        if [ "$n" = 1 ] && [ "$CL_LOCAL_HEAD" = 1 ]; then
            bash -s
        else
            $CL_RSH "${NODEHOST[$n]}" bash -s
        fi
}

RUN() { _relabel _exec 1 "$@"; }
ON()  { _relabel _exec "$@"; }
RAW() { _exec "$@" | sed -e "s/node/no$(printf '\003')de/g"; }

# This user's launchers, and the session directories and rendezvous files
# they left. Narrower than the swarm's sweep, which may take every /tmp/pmix*:
# here one of those may be somebody's work.
SWARM_CLEAN='
    for t in prted prte prterun prun pterm; do
        pkill -9 -u "$(id -u)" -x $t 2>/dev/null
    done
    # mkdtemp made these, which is what the mode says
    find /tmp -maxdepth 1 -user "$(id -u)" -type d -perm 700 \( \
        -name "prte.??????" -o -name "prted.??????" -o -name "prtrn.??????" \
        -o -name "prun.??????" -o -name "ompi.??????" \) \
        -exec rm -rf {} + 2>/dev/null
    find /tmp -maxdepth 1 -user "$(id -u)" \( \
        -name "pmix.sys.*" -o -name "pmix.sysctrlr.*" \
        -o -name "pmix.sched.*" -o -name "pmix.*.tool*" \
        -o -name "pmix-user.$(id -u)" \) -exec rm -rf {} + 2>/dev/null
    true'
cleanup_swarm() {
    local n
    for n in $(seq 1 "$NNODES"); do _exec "$n" "$SWARM_CLEAN" >/dev/null 2>&1 & done
    wait
}

# One host per line, the head node first. PBS lists a host once per slot.
cluster_nodes() {
    {
        if [ -n "${PMIX_CLUSTER_NODES:-}" ]; then
            printf '%s\n' "$PMIX_CLUSTER_NODES" | tr ', ' '\n\n'
        elif [ -n "${PMIX_CLUSTER_HOSTFILE:-}" ]; then
            sed -e 's/#.*//' -e 's/[[:space:]].*//' "$PMIX_CLUSTER_HOSTFILE"
        elif [ -n "${SLURM_JOB_NODELIST:-}" ] && command -v scontrol >/dev/null 2>&1; then
            scontrol show hostnames "$SLURM_JOB_NODELIST"
        elif [ -r "${PBS_NODEFILE:-}" ]; then
            cat "$PBS_NODEFILE"
        elif [ -r "${LSB_DJOB_HOSTFILE:-}" ]; then
            cat "$LSB_DJOB_HOSTFILE"
        elif [ -n "${LSB_HOSTS:-}" ]; then
            printf '%s\n' $LSB_HOSTS
        fi
    } | awk 'NF && !seen[$1]++ {print $1}'
}

# Work out the nodes, the installs and the names, and check them. Returns
# non-zero, having said why, when the suite cannot run.
cluster_preflight() {
    local h i me scrub missing noroot probe keys real

    banner "cluster preflight"

    i=0
    for h in $(cluster_nodes); do
        [ "$i" -lt 10 ] || break            # no case names an eleventh
        i=$((i+1)); NODEHOST[$i]=$h
    done
    NNODES=$i
    if [ "$NNODES" -lt 2 ]; then
        bad "found $NNODES node(s), and the suites need at least 2"
        echo "     Set PMIX_CLUSTER_NODES or PMIX_CLUSTER_HOSTFILE, or run inside" >&2
        echo "     a Slurm, PBS or LSF allocation." >&2
        return 1
    fi

    me=$(hostname)
    if [ -n "${PMIX_CLUSTER_LOCAL_HEAD:-}" ]; then
        CL_LOCAL_HEAD=$PMIX_CLUSTER_LOCAL_HEAD
    elif [ "${NODEHOST[1]%%.*}" = "${me%%.*}" ]; then
        CL_LOCAL_HEAD=1
    else
        CL_LOCAL_HEAD=0
    fi

    CL_PRRTE="${PMIX_CLUSTER_PRRTE_PREFIX:-}"
    if [ -z "$CL_PRRTE" ]; then
        CL_PRRTE=$(command -v prte 2>/dev/null); CL_PRRTE=${CL_PRRTE%/bin/prte}
    fi
    if [ -z "$CL_PRRTE" ]; then
        bad "no PRRTE: set PMIX_CLUSTER_PRRTE_PREFIX, or put prte on PATH"
        return 1
    fi
    # Ask the daemon what it loads. A packaged PMIx can have the same soname,
    # and the servers under test are whichever one the loader picks.
    CL_PMIX="${PMIX_CLUSTER_PREFIX:-}"
    [ -n "$CL_PMIX" ] || CL_PMIX=$(ldd "$CL_PRRTE/bin/prted" 2>/dev/null |
        sed -n 's|.*=> *\(.*\)/lib[^/]*/libpmix\.so.*|\1|p' | head -1)
    if [ -z "$CL_PMIX" ]; then
        bad "cannot tell which PMIx $CL_PRRTE uses: set PMIX_CLUSTER_PREFIX"
        return 1
    fi
    CL_STAGE="${PMIX_CLUSTER_STAGE:-$CL_PMIX/cluster-tests}"

    # The swarm's nodes start with a clean environment, so start with one
    # here. The scheduler's goes too: PRRTE would take its allocation in
    # place of the hosts a case names.
    scrub='PMIX_|PMI_|PRTE_|OMPI_|TMPDIR'
    [ "${PMIX_CLUSTER_KEEP_RM_ENV:-0}" = 1 ] || scrub="$scrub|SLURM_|PBS_|LSB_|LSF_|FLUX_"
    CL_PRO="for _v in \$(env | sed -nE 's/^(($scrub)[A-Za-z0-9_]*)=.*/\\1/p'); do unset \$_v; done
cd /tmp
export PATH=$(_shq "$CL_PRRTE/bin"):$(_shq "$CL_PMIX/bin"):$(_shq "$CL_STAGE/tests"):\$PATH
export LD_LIBRARY_PATH=$(_shq "$CL_PRRTE/lib"):$(_shq "$CL_PMIX/lib"):\${LD_LIBRARY_PATH:-}
export PYTHONPATH=$(_shq "$CL_STAGE/tests-python"):$(_shq "$CL_STAGE/tests-examples"):\${PYTHONPATH:-}
export PRTE_ALLOW_RUN_AS_ROOT=1 PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1"
    [ -z "$CL_OMPI" ] || CL_PRO="$CL_PRO
export PATH=$(_shq "$CL_OMPI/bin"):\$PATH"
    [ -z "${PMIX_CLUSTER_ENV_FILE:-}" ] || CL_PRO="$CL_PRO
. $(_shq "$PMIX_CLUSTER_ENV_FILE")"

    if ! mkdir -p "$CL_STAGE" 2>/dev/null || [ ! -w "$CL_STAGE" ]; then
        bad "cannot write to $CL_STAGE: set PMIX_CLUSTER_STAGE to a shared directory you own"
        return 1
    fi

    # What each node must have, and what it calls itself. Every name is
    # collected, longest first, so that cn01 does not match in cn010.
    probe=".probe.$$"
    : > "$CL_STAGE/$probe"
    missing=""; noroot=""; keys=""
    for i in $(seq 1 "$NNODES"); do
        h=${NODEHOST[$i]}
        real=$(_exec "$i" "hostname; hostname -f 2>/dev/null
            command -v prted >/dev/null || echo '!prted'
            test -r /opt/prte/pmix/lib/libpmix.so || echo '!libpmix'
            test -e '$CL_STAGE/$probe' || echo '!stage'
            test -e '/tmp/pmix$probe' && echo '!tmp'
            : > '/tmp/pmix$probe'; true" 2>&1) || { missing="$missing $h(unreachable)"; continue; }
        case "$real" in *'!prted'*)   missing="$missing $h($CL_PRRTE)" ;; esac
        case "$real" in *'!libpmix'*) missing="$missing $h($CL_PMIX)" ;; esac
        case "$real" in *'!stage'*)   missing="$missing $h($CL_STAGE)" ;; esac
        case "$real" in *'!tmp'*)     noroot="$noroot $h" ;; esac
        for h in "$h" $(printf '%s\n' "$real" | grep -xE '[A-Za-z0-9][A-Za-z0-9.-]*'); do
            keys="$keys${#h} $h $i
"
            h=${h%%.*}
            keys="$keys${#h} $h $i
"
        done
    done
    for i in $(seq 1 "$NNODES"); do _exec "$i" "rm -f '/tmp/pmix$probe'" >/dev/null 2>&1; done
    rm -f "$CL_STAGE/$probe"
    if [ -n "$missing" ]; then
        bad "not reachable, or something missing, on:$missing"
        return 1
    fi
    if [ -n "$noroot" ]; then
        bad "/tmp is shared with another node on:$noroot -- each node needs its own"
        return 1
    fi

    # by way of a marker, for a cluster whose own names are node<M>
    REV_SED=$(printf '%s' "$keys" | sort -rn -k1,1 | awk -v S="$(printf '\001')" -v T="$(printf '\002')" '
        !seen[$2]++ {
            k = $2; gsub(/\./, "\\.", k)
            a = a "s/" k "/" S $3 T "/g;"
            if (!done[$3]++) { b = b "s/" S $3 T "/node" $3 "/g;" }
        }
        END { print a b }')

    ok "$NNODES nodes, with node1 $([ "$CL_LOCAL_HEAD" = 1 ] && echo this machine || echo "reached by ssh"): ${NODEHOST[*]:1}"
    ok "PMIx $CL_PMIX, PRRTE $CL_PRRTE, programs in $CL_STAGE"
    cleanup_swarm
}
