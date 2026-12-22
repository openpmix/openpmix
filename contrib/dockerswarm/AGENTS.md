## `build.sh` distcleans your in-tree build — check it afterwards

`build.sh` requires an out-of-tree build, so the first time it runs
against a tree that has an in-tree one it does `make distclean` at the
repo root and then `./autogen.pl` (see the comment at the top of the
script). Your `config.status` and every `Makefile` are gone afterwards.

That is by design and is not the trap. The trap is how it presents: a
subsequent `make` at the root prints *"No targets specified and no
makefile found"*, which contains neither `error:` nor `warning:` — so a
check of the shape

```sh
make -j8 2>&1 | grep -E "error:|warning:"
```

prints nothing and reads exactly like a clean build. Several
"verified on both platforms" claims were made that way before anyone
noticed the native tree had not been compiled for three commits.

**Check the exit status, not the diagnostics**, and reconfigure after
running `build.sh` if you still want a native build:

```sh
make -j8 >/tmp/build.log 2>&1; echo "exit=$?"
```

The invocation this tree is normally configured with is recorded in the
`config.log` of a sibling build directory if you have one; on the
maintainer's Mac it is

```sh
./configure --prefix=... \
  --with-libevent=/Users/rhc/libevent/build/v2.1.12 \
  --with-hwloc=/Users/rhc/hwloc/build/v2.12.2 \
  --enable-devel-check \
  'CFLAGS=-isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk' \
  'CPPFLAGS=-isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk'
```

# AGENTS.md: The PMIx dockerswarm test harness

This directory holds the multi-node test harness: a ten-container Docker
swarm (plus a native macOS mode) that exercises PMIx in the
configurations a developer's own `make check` cannot produce. Read the
top-level [`AGENTS.md`](../../AGENTS.md) first for the project-wide
rules.

**[`README.md`](README.md) is the authoritative document for this
directory** — 500+ lines covering what each runner does, how the swarm is
brought up, cleanup hygiene, and a section per suite. This file is the
short orientation an agent needs before touching anything here; when the
two disagree, the README wins, and please fix this file.

## What is here

| Script | Subject |
|--------|---------|
| `build.sh` | Builds the image, PMIx, PRRTE (and optionally Open MPI) into the `pmix-build` volume |
| `run-tests.sh` | The group construct/invite/destruct cases across real servers — the core multi-node suite |
| `run-group-events.sh` | Group event delivery |
| `run-topology.sh` | Topology / hwloc behavior |
| `run-python.sh` | The Python bindings |
| `run-class-tests.sh` | The `src/class` unit suite, in the two configurations nobody develops in (README §11) |
| `run-client-tests.sh` | The `src/client` API suite with ranks behind different servers (README §12) |
| `run-common-tests.sh` | The `src/common` role-shared API suite — query/log/job-control/allocation/monitor/IOF across separate servers (README §13) |
| `run-mca-tests.sh` | The `src/mca/base` unit suite plus malformed MCA parameters, in the `--enable-mca-dso` configuration where the component repository is actually exercised (README §14) |
| `run-bfrops-tests.sh` | The `src/mca/bfrops` unit programs on Linux/optimized/`--enable-mca-dso`, **plus** `examples/datatypes` moving every data type between ranks on different nodes (README §15) |
| `run-gds-tests.sh` | The `src/mca/gds` datastore: compiles `shmem3` (which macOS does not build at all), the gds unit programs in two configurations, and the collective/direct/fallback modex paths across separate servers (README §16) |
| `run-ptl-tests.sh` | The `src/mca/ptl` transport over real sockets between real hosts: node-local rendezvous discovery, a tool refusing to dial a server on another node, the inbound message-size ceiling, an exhausted port range (README §17) |
| `run-runtime-tests.sh` | The `src/runtime` bring-up/tear-down suite in the optimized configuration and on Linux — where the progress thread's CPU-affinity path exists at all — plus that path driven through a real `PMIx_Init`, and node identity across real servers (README §18) |
| `run-server-tests.sh` | `src/server` — the server-role half of libpmix — across separate servers: direct modex, cross-namespace get, group blocks spanning nodes, IOF pull/dereg against a persistent DVM, and a valgrind pass on the daemon (README §19) |
| `run-tool-tests.sh` | `src/tool` — the tool-role half of libpmix — with the ranks a tool's server runs on other nodes: IOF relayed to a tool from other nodes, and a DVM on another node, given by its TCP address, refused with `PMIX_ERR_NOT_SUPPORTED`; the macos mode runs the switching bookkeeping against two local DVMs (README §20) |
| `run-spawn-iof.sh` | Output forwarding for a job spawned by an ordinary client, with the spawning rank on a daemon other than the tool's — the reproducer for `docs/how-things-work/iof_inheritance.rst` (README §21) |
| `run-mpi-tests.sh` | Open MPI jobs on the PMIx and PRRTE under test, across nodes; needs a build with `OMPI_SRC` set (README §22) |
| `swarm-common.sh` | **Sourced, never executed.** `$PMIX_SWARM` naming, and the one copy of how a node is reached and cleaned, the preflight, and the example builder |
| `cluster-common.sh` | **Sourced, never executed.** The same over `ssh`, for `./run-*.sh cluster` (README §23) |
| `cluster-setup.sh` | Prepares and checks a real cluster (README §23) |

## Things that will bite you

- **`swarm-common.sh` is sourced on the host, but most work happens
  inside a `docker run ... bash -c '...'` string.** A helper function
  defined there is *not* available in that string. Duplicated logic
  inside those strings has to be kept in step by hand — which is why
  `cleanup_swarm` lives in exactly one place and the runners call it
  from the host side.

- **An uninstalled libtool `check_PROGRAM` is a `/bin/sh` wrapper, not
  an executable.** The binary is under `.libs/`. Copying the wrapper
  anywhere else produces a script that reports `.libs/<prog> does not
  exist` and exits 1. `run-class-tests.sh` staged the wrapper for a
  while, so its ten-node pass silently ran nothing at all.

- **A renamed or deleted MCA component directory wedges every existing
  build directory in the volume.** Automake records each component's
  `configure.m4` as a prerequisite of `aclocal.m4`; when one disappears
  (`gds/shmem2` → `gds/shmem3`), make decides `aclocal.m4` is stale,
  shells out to `aclocal-1.<n>`, and dies — the image carries no
  autotools. `build.sh` now detects a missing recorded prerequisite and
  reconfigures; anywhere else, delete `config.status` and re-run
  `configure`. The error message names `aclocal`, never the component.

- **`set -e` does not fire for a failing command in a non-final position
  of an `&&` list.** `make && make install` therefore swallows a build
  failure and reports success over a stale install. Write the two as
  separate statements. Several runners carry a comment saying so.

- **Ten containers on one host share a kernel and a CPU set.** A
  "ten-node" pass is a contention and load pass, not a distributed one,
  unless the thing under test genuinely crosses a server boundary. Say
  which you mean; `run-class-tests.sh` is explicit that its ten-node
  stage is only meaningful for the one multi-process program in that
  suite.

- **Ranks sharing a node hide the very thing a wire test is for.**
  `run-bfrops-tests.sh` launches with one slot per host
  (`--host node1:1,node2:1,... --map-by node`) rather than the
  `node1:2,node2:2` the other runners use, because a rank asking for a
  peer's data on its *own* node is answered out of the local datastore
  and never packs anything. With two ranks per node those pairs pass
  regardless of the state of the encoders, so the run can be green with
  the cross-node half broken. If you change the geometry of a test whose
  subject is serialization, keep one rank per node.

- **A PRRTE `--output` qualifier attaches with a colon, not a comma.**
  `file=NAME:pattern` selects PMIx's `PMIX_IOF_FILE_PATTERN` handling;
  `file=NAME,pattern` is parsed as a second *directive* and rejected. Worse,
  omitting the qualifier entirely is not an error — a name containing `%` is
  then just a stem, and PMIx annotates it the default way. A pattern test
  that forgets the qualifier passes against any library and proves nothing.
  See README §13.

- **A srcdir that has been built in place breaks the VPATH stages in
  two different ways, and only one of them says so.** autoconf refuses
  to configure alongside a `config.status` and names the problem. But
  even a stage that only *reuses* an already-configured tree in the
  volume will fail, because make resolves a missing prerequisite through
  VPATH, finds `foo.o` in the **source** directory, and then runs the
  link recipe with the bare name in the build directory. The error is
  `cannot find foo.o`, which mentions neither VPATH nor the srcdir, and
  it strikes exactly the objects that are new — so it looks like a bug
  in whatever you just added. `run-bfrops-tests.sh` gates both stages on
  one check for this reason; do not loosen it to let the reuse stage
  through.

- **Run a fuzz harness in ONE process, not one process per input.**
  Heap corruption planted by input N is usually noticed by the allocator
  at input N+k, so a harness that forks per input discards the evidence
  with the child. The bfrops fuzz stage found a heap overflow in the
  unpacker only after it was folded into `test/unit/bfrops_malformed.c`
  and run in-process; the scratch version that forked had been running against
  the same defect and reporting clean.

- **The shared volume is mounted READ-ONLY in the node containers.**
  Only the throwaway builder container gets it read-write, which is how
  the runners stage binaries into it. Anything a test needs a *node* to
  write has to go to that node's own filesystem instead. This fails
  quietly where it matters most: `prte --report-uri /opt/prte/...` does
  not complain, it simply never produces the file, and the case that
  needed the URI skips itself with a message about the DVM rather than
  about the path. `run-ptl-tests.sh` writes its URI to `/tmp` for this
  reason — and deliberately not to a name matching `pmix*`, which is the
  glob `cleanup_swarm` sweeps out of `/tmp` between cases.

- **`--host` IS the allocation, so an example that spawns needs slots
  nobody is using.** Three of the `run-server-tests.sh` examples
  (`dynamic`, `multi_nspace_group`, `resolve`) call `PMIx_Spawn`. Size the
  parent job to half the listed nodes or the spawn has nowhere to land and
  the job blocks until the launch timeout — which is indistinguishable
  from a library hang in the log, and it is not one. Leaving room is also
  what makes the child job land on *other* servers, which is the whole
  point of the cross-namespace cases.

- **`examples/resolve.c` spawns its child as the relative path
  `./resolve`.** Launch it from the staging directory or the spawned job
  dies with "could not access an executable" and the surviving parent rank
  hangs at its fence. Nothing in the message mentions the working
  directory.

- **Do not count completion markers per rank without checking who
  prints them.** `examples/dmodex.c` announces its finalize from rank 0
  only, so "one per rank" is the wrong expectation and a correct run looks
  like a partial one. Check the example before writing the assertion.

- **`ON` does not set the run-as-root variables; `RUN` does.** A stage
  that reaches for `ON <n>` to launch `prterun` gets the run-as-root
  advisory and a non-zero exit that looks like whatever the stage was
  actually testing. `run-server-tests.sh`'s valgrind stage uses `RUN` for
  the launch and `ON 1` only to read the log back.

- **valgrind prints bare basenames unless you pass `--fullpath-after=`.**
  That matters here because PRRTE has its own `pmix_server.c`,
  `pmix_server_fence.c` and `pmix_server_gen.c`: a basename match
  attributes PRRTE's leaks to PMIx, and a path match finds nothing at all.
  With the full path, PMIx frames read `/pmix-src/src/server/...` and
  PRRTE's read `/src/prrte/src/prted/pmix/...`, which separates them
  cleanly. The image carries valgrind; on nodes from an image built before
  it did, the stage installs it at run time, and skips if there is no
  network.

- **A PMIx server takes no connection from another node, ever.** It
  listens on its local socket (`usock://`), and on TCP only for peers of
  earlier releases, on loopback. A tool does not dial an address that is
  not its own node's (`PMIX_ERR_UNREACH`). So no stage can attach a tool
  to a DVM on another node: the suites that put a tool on one node and
  its server on another assert that refusal instead, and the work that
  crosses nodes is the DVM's own (IOF relayed from ranks elsewhere,
  direct modex).

- **`prterun` has no `--dvm-uri`; `prun` does.** A stage that wants a
  tool attached to a *persistent* DVM has to use `prun`. `prterun` brings
  up a DVM of its own, and handing it `--dvm-uri` fails the command line
  with an unrelated-looking usage error.

- **A tool on one node cannot reach a server on another.** Every node
  is its own network namespace on one kernel, so another node's address
  is not this host's: a tool given another node's server refuses it
  before dialling (`PMIX_ERR_UNREACH`), and a server refuses a peer from
  another node. Anything across nodes goes through PRRTE's daemons.

- **The build volume outlives your branch.** `pmix-build` persists
  across runs and across checkouts, so a tree in it can be older than
  the source you are testing. When results make no sense, check what is
  actually in `/opt/prte` before doubting the code.

- **The PRRTE clone baked into the image is not "PRRTE master" — it is
  PRRTE master as of the day the image was built, and rebuilding the
  image does not refresh it.** Docker caches the `git clone` RUN layer,
  so `./build.sh image` hands back the identical commit. `build.sh` now
  keeps the clone it actually builds in the volume
  (`/opt/prte/prrte-src`), fetches it forward to the head of
  `$PRRTE_REF` on every build, and prints the commit; the baked copy is
  only the seed and the no-network fallback. This matters whenever the
  behavior under test has a PRRTE half — you cannot conclude anything
  about a launcher whose commit you cannot name.

## What CI runs

`.github/workflows/multinode.yaml` runs `build.sh` with `OMPI_SRC` set,
then `run-tests.sh linux` and `run-mpi-tests.sh`, on every pull request to
`master` that changes more than documentation. The other runners are not in
CI. A change to `build.sh`, `swarm-common.sh`, the `Dockerfile` or the
compose file is therefore a change to CI too.

## Adding a runner

Follow the shape of the existing ones: set `mode`, source `swarm-common.sh`,
call `suite_preflight` with the fewest nodes the suite can do anything on,
compile with `build_examples`, print `PASS`/`FAIL`/`SKIP` per case through
the local `ok`/`bad`/`skp` helpers, and exit non-zero if anything failed.

Reach a node only through `RUN`, `ON` and `RAW`, never with `docker exec`,
and the suite runs on a real cluster too. Four things have to be right for
that, and the swarm notices none of them: a command that leaves something
running redirects its output *inside* the command; a URI or namespace that a
later command is given comes from `RAW`; a case that needs more nodes than
the suite does asks `have_nodes` or `have_hosts` first; and `pkill` and
`pgrep` are given `$PSOPT`. Derive
the list of things to run from the relevant `Makefile.am` rather than
repeating it, so a new test is picked up without editing the script.
Then add a numbered section to [`README.md`](README.md) describing what
it covers and — just as important — what it deliberately does not.
