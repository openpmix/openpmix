# PMIx group-test "swarm"

A small, self-contained harness for exercising **PMIx group construction**
across several container "nodes" — real, separate PMIx servers (one `prted` per
node) so the server-side local-completion and lost-connection accounting
actually run on more than one daemon. It is the quickest way to run the group
example programs the way they are meant to be run: distributed across nodes,
including the case where a participant dies mid-construct.

It is **not** a Docker Swarm in the orchestration sense — just ten plain
`ubuntu:24.04` containers on one bridge network, each acting as a node. "Swarm"
is only the nickname.

The suites also run on a real cluster, without containers: see §23.

> This harness is adapted from PRRTE's `contrib/dockerswarm`, inverted to be
> **PMIx-centric**: the code under test is *your live openpmix working tree*
> (bind-mounted, built out-of-tree, never stale, no commit required). PRRTE is
> just the launcher — its source lives in the shared volume, is fetched forward
> to the head of `$PRRTE_REF` (default `master`) on every `build.sh`, and is
> built **against your PMIx** at run time, so the launcher's PMIx *server*
> library is the one you are testing.
>
> The image bakes a PRRTE clone too, but only as a seed and as the no-network
> fallback. Do not rely on it for "this is master": it is exactly as old as the
> image, and *rebuilding the image does not refresh it* — docker caches the
> `git clone` layer and hands back the same commit. `build.sh` prints the
> commit it is actually building, and `prte_info --version` in a node reports
> what is installed.

---

## 1. What's here

| File | Purpose |
|------|---------|
| `build.sh` | Builds PMIx from your **live** tree (VPATH) plus PRRTE master against it: into a shared volume for the Linux swarm, or natively for macOS. Start here. |
| `run-tests.sh` | Runs the group **construction-method** example programs (plus the construct/connect loss and voluntary-leave cases) and reports PASS/FAIL: full multi-node suite on Linux, single-host subset on macOS. |
| `run-group-events.sh` | Runs the **dynamic, event-driven** group exercisers and their fault paths (invite/join, member lost during destruct, ...); kept separate from `run-tests.sh` so the event/fault matrix can grow independently. Same `linux`/`macos` modes. |
| `run-topology.sh` | Runs the **topology + locality** exerciser across real nodes: each rank loads the topology its *local* server published (hwloc shmem, with XML as the fallback) and compares `PMIX_LOCALITY_STRING` with every peer. The only place `src/hwloc` gets a multi-node answer -- on one host every peer is a node-mate, so a single-host run cannot tell a correct result from one that claims everything is local. Same `linux`/`macos` modes. |
| `run-python.sh` | Runs the **Python bindings**: the standalone unit suite, the connected client/server round-trip, and Python PMIx clients spread across nodes. Same `linux`/`macos` modes. See §10. |
| `run-client-tests.sh` | Runs the `src/client` API surface across the swarm, so the ranks sit behind **different** PMIx servers. This is the multi-node case for the client library: everything in `src/client` either answers locally or round-trips to a server, and a singleton exercises none of the second half. See §12. |
| `run-common-tests.sh` | Runs the `src/common` role-shared APIs (query, log, job control, allocation, monitoring, IOF) across the swarm. This is the multi-node case for the shared layer: like `src/client`, almost everything in `src/common` either answers locally or round-trips to a server or host, and the monitor's local/remote split cannot even be entered on one node. See §13. |
| `run-class-tests.sh` | Runs `test/unit/class` in the two configurations a developer's own `make check` does not cover: **Linux**, and **`--disable-debug`** with default symbol visibility. Deliberately *not* a multi-node test — see §11. |
| `run-mca-tests.sh` | Runs `test/unit/mca` plus the malformed MCA-parameter cases in the `--enable-mca-dso` configuration, where the component repository is actually exercised. See §14. |
| `run-bfrops-tests.sh` | Runs the `src/mca/bfrops` unit programs on Linux in an optimized `--enable-mca-dso` build, **and** moves one value of every PMIx data type between ranks on *different* nodes. The only place the peer-assigned bfrops module and the negotiated buffer type are observable at all. See §15. |
| `run-gds-tests.sh` | Runs the `src/mca/gds` datastore suite. See §16. |
| `run-ptl-tests.sh` | Runs `src/mca/ptl` -- the transport itself -- over real sockets between real hosts: node-local rendezvous discovery, a tool refusing to dial a server on another node, the inbound message-size ceiling, and an exhausted listener port range. See §17. |
| `run-runtime-tests.sh` | Runs the `src/runtime` unit programs in debug and `--disable-debug` builds, then CPU binding of the progress thread and node identity through real servers. See §18. |
| `run-server-tests.sh` | Runs the `src/server` request paths across separate servers, output forwarding against a persistent DVM, and the daemon under valgrind. See §19. |
| `run-tool-tests.sh` | Runs `src/tool` against two DVMs on different nodes: a server on another node is refused, and output reaches a tool from remote nodes. See §20. |
| `run-spawn-iof.sh` | Checks where the output of a job spawned by a client goes, with the tool, the spawner, and the child on different daemons. Linux only. See §21. |
| `run-mpi-tests.sh` | Runs **Open MPI** jobs across the swarm, on the PMIx and PRRTE under test. Needs a build with `OMPI_SRC` set. See §22. |
| `swarm-common.sh` | Sourced by all the scripts above: which swarm to drive (`PMIX_SWARM`), how to reach a node, how to clean one, what is checked before a suite starts, and how a suite compiles its programs. The runners each carried their own copy of that once, and the copies drifted. |
| `cluster-common.sh` | Sourced by `swarm-common.sh` in `cluster` mode: the same things, done over `ssh` on real nodes. See §23. |
| `cluster-setup.sh` | Prepares and checks a real cluster for `./run-*.sh cluster`. See §23. |
| `python/` | The swarm's own Python clients (`swarm_client.py`, `swarm_group.py`, `swarm_cpuset.py`, `swarm_datatypes.py`, `swarm_nonblocking.py`). |
| `Dockerfile` | Base image: toolchain, PRRTE master *source* (autogen'd), SSH wiring, node entrypoint. It contains **no** PMIx and **no** built PRRTE. |
| `docker-compose.yml` | The ten nodes `pmix-node1`..`pmix-node10`, each mounting the shared `pmix-build` volume. Every one of those names derives from `$PMIX_SWARM`, so two clones can each run a swarm — see §4. |

## 2. How it works

```
        your live openpmix tree   (bind-mounted read-only)
                   │
   ┌───────────────┴───────────────┐
   │ build.sh linux                │ build.sh macos
   ▼                               ▼
 builder container              native on host
 PMIx  VPATH -> /opt/prte/pmix   PMIx  -> vpath-macos-pmix/install
 PRRTE VPATH -> /opt/prte/prte   PRRTE -> vpath-macos-prte/install
 group clients -> /opt/prte/tests   (PRRTE built --with-pmix=<your PMIx>)
   │                               │
   ▼                               ▼
 10 nodes mount /opt/prte:ro     run-tests.sh macos
 run-tests.sh linux            (single-host smoke)
```

- **PMIx is the tree under test.** PRRTE is built `--with-pmix` your PMIx, so
  `prted` (the PMIx server) links the library you just changed.
- **Never stale, no commit.** Edit a file, rerun `build.sh`, and the swarm runs
  your change (the build is incremental).
- **PRRTE is baked as source.** The image clones PRRTE `master` and runs
  `autogen.pl`; `build.sh` only configures + builds it (against your PMIx) into
  the shared volume. Override the branch with `PRRTE_REF=... ./build.sh image`.
- **A PRRTE branch nobody has pushed.** `PRRTE_REPO` may name a PRRTE clone
  (or a worktree of one) on this host: `build.sh` mounts its git directory
  into the builder, read-only, and builds `$PRRTE_REF` from it - for a PMIx
  change that needs PRRTE changed with it.

## 3. Prerequisites

- Docker (with `docker compose`) and `git` for the Linux swarm.
- A working autotools toolchain (`autoconf`/`automake`/`libtool`/`perl`) on the
  host for `autogen.pl` and the macOS build.
- **Network access during the first image build** (clones PRRTE + submodules,
  installs apt packages).

## 4. Quick start

```sh
# from this directory (contrib/dockerswarm/)

# ---- Linux swarm ----
./build.sh                 # distclean+autogen your PMIx (once), build image,
                           #   build PMIx + PRRTE + group clients into the volume
docker compose up -d       # start pmix-node1 .. pmix-node10
./run-tests.sh linux       # multi-node group construction suite
./run-group-events.sh linux # dynamic invite/join + group fault paths
./run-topology.sh linux    # topology handoff + cross-node locality
./run-python.sh linux      # Python bindings: units, round-trip, multi-node
./run-client-tests.sh linux # src/client APIs across separate PMIx servers
./run-common-tests.sh linux # src/common role-shared APIs across separate servers

# ---- native macOS (single host) ----
./build.sh macos           # native PMIx + PRRTE build under vpath-macos-*
./run-tests.sh macos       # single-host group smoke
./run-group-events.sh macos # single-host dynamic-group smoke
./run-topology.sh macos    # single-host topology-handoff smoke
./run-python.sh macos      # single-host bindings smoke (most checks SKIP)
./run-client-tests.sh macos # single-host client smoke (one server, not the point)
./run-common-tests.sh macos # single-host common-API smoke (one server)
```

Rebuild after editing PMIx: rerun `./build.sh` (incremental). No image rebuild
and no `docker compose` restart needed — the nodes read the shared volume.

> **`./build.sh` distcleans your in-tree build every time it finds one — not
> just the first time.** The "(once)" above describes the *autogen*, not the
> distclean: the VPATH configure it runs cannot coexist with an in-tree
> build, so any tree you have configured for a native `make` / `make check`
> is torn down, Makefiles and all. The next plain `make` then fails with
> "No targets specified and no makefile found."
>
> This bites the ordinary review workflow, where you alternate between
> `make check` on the host and the swarm suites: every swarm rebuild costs
> you a `./configure && make` to get the host tree back. Nothing is lost —
> your source edits are untouched — but budget for it, and re-run configure
> with the *same* options (recover them with `./config.status --config`
> before you build, or from `config.log`, since config.status goes away
> too).

### Two clones on one host: `PMIX_SWARM`

Every global name this harness claims — the compose project, the ten container
names, the build volume, the docker network — is derived from `$PMIX_SWARM`, so
a second clone (or a second agent) can drive its own swarm:

```sh
export PMIX_SWARM=alt      # for the WHOLE shell; see the warning below
./build.sh                 # -> volume alt-build
docker compose up -d       # -> project altswarm, containers alt-node1..10
./run-tests.sh linux       #    on network altswarm_dvm
```

Unset, it is `pmix` and every name is exactly what it has always been: project
`pmixswarm`, containers `pmix-node1..10`, volume `pmix-build`.

Both swarms contain a container whose **hostname is `node1`**, and that is
fine: each user-defined bridge network runs its own embedded DNS serving only
the containers attached to it, so `node2` inside a swarm can only ever mean
that swarm's node2. No test needs changing — `--host node1:2,node2:2` means the
right machines in either.

> **Export it, don't prefix one command.** `docker compose` interpolates
> `docker-compose.yml` itself, so `PMIX_SWARM` has to be in *that* command's
> environment. A `docker compose up -d` without it quietly brings up the
> **default** swarm instead, against the default volume, and your build sits in
> `alt-build` unused. The runners say which swarm they looked for when they
> find nothing, and `build.sh` prints the exact next command including the
> variable.

The name is a host-wide namespace, and PRRTE's identical harness uses the same
mechanism (`PRTE_SWARM`) — so `PMIX_SWARM=alt` here and `PRTE_SWARM=alt` there
would both want a container called `alt-node1`. Pick something of your own
(your initials, the branch you are on) rather than a generic word.

**What is still shared, and what that costs.** The base image
(`pmix-swarm:latest`) is read-only to a running swarm and expensive to build —
it clones and autogens PRRTE — so both instances use the same one. Rebuilding
it moves it under the other swarm's feet, and that swarm's containers then fail
the "containers are running the current image" preflight until they are
recreated (§8). Nothing else crosses: separate containers, separate `/tmp`,
separate install, separate network.

**The macOS subsets need no such knob** — their build is already per-clone
(`vpath-macos-pmix`, `vpath-macos-prte`) — but they isolate the two things that
are not. They start `prterun` and every example by absolute path out of their
own install and match on that path when reaping strays (a bare `pkill -9
prterun` kills the other clone's launcher, and a bare `pgrep -x prte` is worse:
it reports the other clone's DVM as this one's and passes a case on it), and
they run PRRTE under a private `TMPDIR` they create and remove, so no session
directory they delete was ever anyone else's.

## 5. Driving it by hand

`run-tests.sh` automates this, but to poke at it yourself:

```sh
RUN='docker exec -e PRTE_ALLOW_RUN_AS_ROOT=1 -e PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1 pmix-node1 bash -lc'

# run a group example across two nodes (a group then spans two PMIx servers)
$RUN '. /opt/prte/env.sh; prterun --host node1:2,node2:2 -np 4 --map-by node group'

# the other construction methods
$RUN '. /opt/prte/env.sh; prterun --host node1:2,node2:2 -np 4 --map-by node group_bootstrap'
```

`. /opt/prte/env.sh` puts the shared-volume install on `PATH`/`LD_LIBRARY_PATH`
in a non-login `docker exec` shell (login shells get it automatically).

The group example programs (from the PMIx `examples/` directory) are built as
standalone clients into `/opt/prte/tests`:

| Program | Construction method exercised |
|---------|-------------------------------|
| `group` | basic `PMIx_Group_construct` over a proc subset, then destruct |
| `group_bootstrap` | bootstrap construction (members join a named group) |
| `group_dmodex` | group + direct modex data exchange |
| `group_lcl_cid` | local context-id assignment |
| `asyncgroup` | non-blocking `PMIx_Group_construct_nb` |
| `multi_nspace_group` | a group spanning more than one namespace |

## 6. What "success" looks like

Each group example prints `Group construct complete` on its constructing ranks
and exits cleanly, with no `prted` left behind on any node. The multi-node
launch spreads the ranks across daemons (`--map-by node`), so the group's
local phase is assembled and completed on more than one PMIx server.

**Participant death.** The `participant death during group construct` check
launches a variant in which one rank exits before calling the construct; the
group must still complete on the survivors rather than hang. A hang (the run
hitting `--timeout`) is the pre-fix failure mode — group collectives received
no lost-connection accounting at all, so the construct never reached its
expected count. This check is skipped until the `group_die` client is built
alongside the group loss-accounting fix.

## 7. Cleanup hygiene

`run-tests.sh` cleans up between tests; if you drive things by hand, clear
stale state on **every** node between DVM runs — the same sweep `cleanup_swarm`
does (`swarm-common.sh`):

```sh
for n in $(seq 1 10); do
  docker exec pmix-node$n sh -c '
    for t in prted prte prterun prun pterm; do pkill -9 -x $t; done
    rm -rf /tmp/prte.* /tmp/prted.* /tmp/prtrn.* /tmp/prun.* /tmp/ompi.* /tmp/pmix*
    find /tmp -maxdepth 2 -name "pmix*" -prune -exec rm -rf {} +
    true'
done
```

**Every tool has its own session-dir prefix, and one missed prefix is enough.**
`prte.<pid>` is the HNP, `prtrn.<pid>` is `prterun`, `prted.<pid>` is a daemon
standing on its own, `prun.<pid>` is `prun` itself, `ompi.<pid>` is anything run
under the ompi personality. Each holds a `pmix.*` server rendezvous file, a
system-level server drops one straight into `/tmp`, and any one left behind
makes the next tool report *"multiple possible servers … connection handles have
been read from files named pmix.\*"* and fail to find the DVM. That is why the
sweep ends with a `find`: it catches the rendezvous file of a session dir whose
prefix this list has not heard of. (PRRTE hit exactly this —
[prrte#2526](https://github.com/openpmix/prrte/issues/2526) — where a
hand-driven `prterun` before a suite run made later cases fail for reasons that
had nothing to do with the code.)

The tools are killed, not just the daemons: a live `prun` or `pterm` holds a
rendezvous file of its own, and reaping it is the point of a teardown.

If you are running a second swarm (`PMIX_SWARM`, §4), the loop above is
per-swarm — use that swarm's container names. Nothing in it can reach the other
swarm's `/tmp`, because the containers are different containers.

## 8. Rebuilding / resetting

| Want to… | Do |
|----------|----|
| pick up a PMIx source edit | `./build.sh` (incremental into the volume) |
| force a clean rebuild | `docker volume rm pmix-build && ./build.sh` |
| move the baked PRRTE forward | `docker build --no-cache --build-arg PRRTE_REF=master -t pmix-swarm:latest .`, then wipe the volume's VPATH dirs and recreate the containers - see below |
| rebuild the base image (different PRRTE branch) | `PRRTE_REF=v3.0.x ./build.sh image` |
| build against a local PRRTE branch | `PRRTE_REPO=~/prrte/wt-mine PRRTE_REF=topic/mine ./build.sh` - best in a swarm of its own (`PMIX_SWARM`), so the volume's PRRTE clone starts from that repository |
| tear down the swarm | `docker compose down` (the `pmix-build` volume persists) |
| run a second, independent swarm | `export PMIX_SWARM=alt` and repeat the quick start — see §4. Every command in this table then names that swarm's volume (`alt-build`) and containers (`alt-node*`), and **a `docker compose down` without the variable takes down the *default* swarm** |

### The image goes stale, and the containers go stale after it

Two traps, and they compound. Both were hit for real.

**`./build.sh image` does not necessarily move the baked PRRTE.** The
Dockerfile builds the launcher's source from

```dockerfile
RUN git clone --recursive -b "$PRRTE_REF" "$PRRTE_REPO" /src/prrte
```

and docker caches that layer by its *text*, not by what the remote now
contains - so a rebuild "succeeds" in seconds and bakes exactly the PRRTE
you were trying to leave behind. This matters here more than it would in
most images, because PRRTE master is what tracks new PMIx capability flags:
an old baked PRRTE fails to `configure` against your PMIx, or builds and
then cannot launch it.

**The ten nodes are long-lived containers, so a rebuilt image does not
reach them until they are recreated.** `build.sh` compiles PMIx and PRRTE
inside a *new* container and installs them into the volume the *old*
containers read, so the daemons load libraries built for a different
launcher. The symptom is an undefined symbol, or a launcher that does not
understand an option, in whichever case reaches it first - and nothing in
the output mentions containers. `run-tests.sh`'s preflight now compares
each container's image ID against `pmix-swarm:latest` and refuses to run
when they differ.

The full sequence when you want a current launcher:

```sh
docker build --no-cache --build-arg PRRTE_REF=master -t pmix-swarm:latest .
docker run --rm -v pmix-build:/opt/prte pmix-swarm:latest \
    rm -rf /opt/prte/vpath-pmix /opt/prte/vpath-prrte \
           /opt/prte/pmix /opt/prte/prte
./build.sh                                  # rebuild against the new image
docker compose up -d --force-recreate
```

The volume wipe is not optional: `build.sh` reconfigures when the configure
*arguments* change, and they do not change when only the image's PRRTE does.

**Where you run `docker compose` matters.** The project name defaults to the
directory name, `dockerswarm` - which is also the name of PRRTE's identical
harness directory. Run it against the wrong project and compose adopts the
other swarm: it stops those containers, renames these ones out from under
themselves, and then fails on the name collision, leaving this swarm on the
previous image. That is exactly how the state above was reached (from the
PRRTE side). `docker-compose.yml` now pins `name: pmixswarm`, so a plain
`docker compose` from this directory can only ever mean this swarm. Check by
hand with:

```sh
docker inspect pmix-node1 --format '{{.Image}}'
docker images --no-trunc --format '{{.ID}}' pmix-swarm:latest
```

## 9. Topology reference

| Container | hostname | role |
|-----------|----------|------|
| `pmix-node1` | node1 | head node — start the DVM here, run all tools here |
| `pmix-node2`..`pmix-node10` | node2..node10 | additional daemon nodes |

Network: bridge `pmixswarm_dvm`. All nodes mount the shared `pmix-build` volume read-only
at `/opt/prte`, where `build.sh` installs PMIx (`/opt/prte/pmix`), PRRTE
(`/opt/prte/prte`), the group clients (`/opt/prte/tests`), the Python bindings
and their scripts (`/opt/prte/tests-python`), and writes `/opt/prte/env.sh`. To
add or remove nodes, copy or delete a service block in `docker-compose.yml`
(and adjust the `seq 1 10` loops in `swarm-common.sh` and the runners).

The container, volume, and network names above are the `PMIX_SWARM=pmix`
default; under another name they all shift together (§4). The **hostnames**
never do — `node1`..`node10` is what the tests name, in every swarm.

---

## 10. Python bindings

`build.sh` configures PMIx with `--enable-python-bindings` and stages the built
extension, the maintained scripts from [`test/python/`](../../test/python/), and
the swarm's own clients from [`python/`](python/) into `/opt/prte/tests-python`.
`env.sh` puts that directory on `PYTHONPATH`, so any node can just
`import pmix`. Drive it with `./run-python.sh linux`.

**Why here and not only in `make check`.** Two gaps this closes:

- **Linux coverage.** The bindings are normally built only on a developer's
  machine and in CI. This gives them a real Linux build (Ubuntu 24.04, distro
  Cython) on every `./build.sh`.
- **Real multi-node clients.** The in-tree `server.py`/`client.py` round-trip
  runs a client and server in one process tree on one host, so every
  `PMIx_Get` is answered out of the local datastore. Under the swarm, a rank's
  peers sit behind a *different* `prted`, so a peer get is a genuine server
  round trip and travels through the bindings' unload path.

There is a third gap that only Linux can close: **several cpuset and topology
methods cannot run on macOS at all.** Darwin exposes no CPU-binding API, so
`hwloc_get_cpubind` fails and `get_cpuset` returns `PMIX_ERR_NOT_FOUND` while
`compute_distances` returns `PMIX_ERR_UNREACH` regardless of what the bindings
do. `swarm_client.py` exercises them for real here.

| Script | What it covers |
|--------|----------------|
| `test_bindings.py` (from `test/python/`) | the standalone unit suite — import, class hierarchy, constants, the stateless `*_string` and cpuset converters |
| `server.py` + `client.py` (from `test/python/`) | the connected round-trip; the only script driving the **server** bindings (`register_nspace`/`register_client`/`setup_fork`) and the upcall path |
| `python/swarm_client.py` | multi-node client: `put`/`commit`/`fence`/`get` of every peer's data across nodes, then the client-role topology calls — `load_topology`, `get_cpuset`, `compute_distances`, `parse_cpuset_string`, `get_relative_locality` |
| `python/swarm_cpuset.py` | the **server-role** cpuset calls against real hwloc — `generate_cpuset_string`, `generate_locality_string` — which a launched client rank cannot reach (they wrap `PMIx_server_generate_*`), plus their malformed-input guards. Runs standalone, no launcher |
| `python/swarm_group.py` | multi-node groups from Python, both `group_construct`/`_destruct` and the non-blocking `_nb` forms whose callbacks run on the progress thread |
| `python/swarm_datatypes.py` | every data type the conversion layer supports, written by one rank and read by a peer behind a different prted, plus a `data_pack`/`data_unpack` round trip of the same values. The in-tree unit suite runs the loader against the unloader, so a mistake *both* make — the element size of an array, the byte order of a coordinate — cancels out; the library's packer does not forgive it |
| `python/swarm_nonblocking.py` | the `_nb` family (fence, get, publish/lookup/unpublish, connect/disconnect, query, log, job_control) against a remote server. A request answered out of the local datastore completes before the method returns, so nothing the keepalive caddy holds has to survive — only a remote peer makes it outstanding |

Each swarm client prints one `PMIXPY <rank> <PASS|FAIL> <name>` line per check
and a final `PMIXPY <rank> DONE <nfail>`; a client exits non-zero if any check
on its rank failed.

**The `DONE` line is load-bearing.** A client that dies partway — an
exception, a segfault — simply stops printing, so a driver that counts only
PASS/FAIL lines reports a clean run for a client that never finished. That is
not hypothetical: it hid a `TypeError` in these very scripts. `run-python.sh`
requires one `DONE` per expected rank. Keep that contract if you add a client.

Build the bindings out with `PYTHON_BINDINGS=no ./build.sh` if you want a
faster PMIx build and do not care about them.

### A defect this harness found

`swarm_cpuset.py` is where a real library defect surfaced, and the checks
there are now its regression test:

- `PMIx_server_generate_locality_string` emits a bare string,
  `SK0:L20:L10:CR0:HT0:NM0` — with no `hwloc:` prefix. PRRTE stores exactly
  that as `PMIX_LOCALITY_STRING`.
- `PMIx_Get_relative_locality` *required* a `hwloc:` prefix and otherwise
  returned `PMIX_ERR_TAKE_NEXT_OPTION`.
- But [`include/pmix.h`](../../include/pmix.h) documents that function's
  arguments as *"String returned by the `PMIx_server_generate_locality_string`
  API"*.

So a caller following the documented contract got `-1366` and no locality
bits at all — every consumer of `PMIX_LOCALITY_STRING` saw unrelated
processes. Fixed by teaching the consumer to accept either spelling
(`pmix_hwloc_locality_payload`); see `src/hwloc/AGENTS.md` item 8.

The in-tree unit test had missed this for years because it used hand-written
`"hwloc:NM0:SK0:CR0:HT0"` literals rather than the generator's output. That
is the lesson worth keeping: **when testing a consumer, feed it the
producer's real output.** The multi-node harness caught it because the
Python clients do exactly that.

> **Note:** adding Python to the image changed the `Dockerfile`, so the first
> run after picking this up needs `./build.sh image` (or any `./build.sh` on a
> machine with no `pmix-swarm` image yet). That re-clones PRRTE and takes a
> while; subsequent builds are incremental as before.

---

## 11. The `src/class` unit suite (`run-class-tests.sh`)

```
./run-class-tests.sh linux    # both configurations, in the container
./run-class-tests.sh macos    # both configurations, natively
```

**This is not a multi-node test, and it is not trying to be.** Everything
in [`src/class`](../../src/class) — the object model, list, hash table,
pointer array, hotel, ring buffer, value array, bitmap — is a
single-process, in-memory data structure. Spreading a linked list over ten
containers tells you nothing that running it once does not. The distributed
dimension of these classes is *cross-process on one node*:
`pmix_hash_table_t` and `pmix_pointer_array_t` are TMA-aware precisely so
`gds/shmem3` can build them inside an mmap'd segment a server shares with
its local clients.

That cross-process dimension is covered directly by
`test/unit/class/class_tma_shared`, which this script picks up
automatically (the program list is read out of `Makefile.am`). It builds
those containers, and an object several processes retain and release at
once, inside a real `MAP_SHARED` segment, and verifies from a second
process that the storage and the reference count are genuinely shared —
the two claims `src/class/AGENTS.md` makes about the TMA path. It is also
the one member of the suite for which the ten-node contention pass below
is more than a load test. What it does *not* model is segment negotiation
and attach between **unrelated** processes: its second process comes from
`fork()`, so the segment lands at the same address and the embedded
`pmix_tma_t`'s function pointers stay valid. Real `gds/shmem3` peers do
neither, which is why `pmix_hash_table.c` skips its key-type assert for
TMA tables. That half stays with `run-tests.sh`, whose group cases drive a
real datastore on each node.

What this script is for is the two configurations `make check` on a
developer's machine does not produce:

1. **Linux.** The primary development host is macOS. This code has
   platform-sensitive corners: the width of `unsigned long` under a shift,
   C11 atomic codegen, what `calloc(0, n)` and `realloc(p, 0)` return,
   pthread scheduling.

2. **`--disable-debug`, default symbol visibility.** This is the bigger
   one. Several guards in `src/class` used to be compiled out unless
   `--enable-debug`, so the bugs they catch were only reachable in a build
   nobody tested — an un-init'd hash table divided by zero;
   `pmix_value_array_remove_item()` `memmove`'d a wrapped `size_t` length.
   And *every* tree in this workflow (yours, and `build.sh`'s) configures
   `--enable-debug`; the maintainer's also uses `--disable-visibility`.

### A defect this half found

The first run of the `--disable-debug`, default-visibility build failed to
link:

```
Undefined symbols for architecture arm64:
  "_pmix_ring_buffer_t_class", referenced from: _main in class_ring_buffer.o
```

`pmix_ring_buffer_t` was the one class in the directory whose descriptor
carried no `PMIX_EXPORT` — not on the declaration, not on the
`PMIX_CLASS_INSTANCE`. So `PMIX_NEW(pmix_ring_buffer_t)` cannot link
outside `libpmix` in any normal build.

That is not a theoretical break: this class's consumers are **downstream
projects building against PMIx's installed internal headers**, which is
exactly the population the missing export locks out. What kept it hidden
is that no code *inside* this repository uses the class, so the only
in-tree consumer able to catch it is `test/unit/class` — normally built
against a `--disable-visibility` tree, where nothing is hidden and it
links fine.

Two lessons, both worth carrying. The one from §10, a level down: **a
test that only ever runs in the maintainer's configuration only ever
tests the maintainer's configuration.** And: **an in-tree grep is not
evidence that an interface is unused** — `libpmix`'s internal headers
are installed, and things build against them.

### Two defects in the harness itself

Worth knowing about, because both hid behind a green-looking run.

**The ten-node contention pass had never run anything.** It staged the
programs with `cp test/unit/class/$p`, but in an uninstalled libtool build
that path is a `/bin/sh` **wrapper**; the executable is under `.libs/`.
The copied wrapper looked for `.libs/$p` relative to its new home, did not
find it, and exited 1 — on all ten nodes, every time, with a message the
runner discarded. It stages `.libs/$p` now (falling back to the plain
path). If you write a runner that ships `check_PROGRAMS` anywhere else,
remember this.

**A component rename wedges every pre-existing build directory.**
Automake records each component's `configure.m4` as a prerequisite of
`aclocal.m4`. Rename or delete a component directory — `gds/shmem2` →
`gds/shmem3` — and one of those prerequisites no longer exists, so GNU
make decides `aclocal.m4` must be remade, shells out to `aclocal-1.<n>`,
and dies: this image ships no autotools. The build directory is then
unusable for good, and the error ("`aclocal-1.18` is missing") points
nowhere near the cause. `build.sh` now checks the recorded prerequisites
and reconfigures from scratch when one has gone missing. If you hit this
in a tree `build.sh` does not manage, the fix is the same: delete
`config.status` and re-run `configure`.

> **Note on the `macos` half.** Autoconf refuses an out-of-tree build while
> the source directory itself holds a `config.status`. `build.sh` resolves
> that by running `make distclean` on your tree; a test script has no
> business doing that to a working build, so the optimized half *skips*
> with an explanation instead. Run `./build.sh macos` first (which
> distcleans), or use the `linux` half, which has no such restriction — the
> container builds both configurations against a read-only bind mount.

---

## 12. The `src/client` API suite (`run-client-tests.sh`)

```
./run-client-tests.sh linux    # across the swarm: several PMIx servers
./run-client-tests.sh macos    # natively: one server, a smoke pass
```

**This one *is* a multi-node test, and that is the whole point** — the
opposite of §11. Almost every function in [`src/client`](../../src/client)
is an instance of "the request could not be answered locally, so pack a
command and round-trip to the server". A singleton reaches none of it:
`PMIx_Fence` and `PMIx_Commit` short-circuit to success, `PMIx_Get` never
leaves the local datastore, and publish/lookup/spawn/connect all stop at
the "am I connected?" check. The in-tree
[`test/unit/client_api.c`](../../test/unit/client_api.c) covers what a
client can decide by itself; this covers what it cannot.

Spreading the ranks over several nodes matters because **each node runs its
own `prted`, hence its own PMIx server**. That is what makes these paths
real rather than loopback:

| Case | What it actually exercises |
|------|---------------------------|
| `client` | put/commit/fence/get where the answer lives behind another server |
| `dmodex` | direct modex: rank 0 delays its commit, so the other ranks' gets sit in the client's pending-request list — the coalescing path, where only the first requester sends and the rest are satisfied from the one reply |
| `nodeinfo` | the node/app/session realm directives, whose answers differ per node — the densest parser in the directory |
| `pub` | publish/lookup/unpublish resolving up through the daemons |
| `resolve` | `PMIx_Resolve_peers` / `PMIx_Resolve_nodes` with something to resolve that is not just "this node" |
| `dynamic` | `PMIx_Spawn` plus `PMIx_Connect`/`PMIx_Disconnect`, i.e. the multi-nspace job-info exchange in `PMIx_Connect_nb` |
| `spawn_reuse` | `PMIx_Spawn` carrying `PMIX_SETUP_APP_ENVARS`, which used to fail outright from a client with `PMIX_ERR_INIT` (the `pmdl` framework that does the harvest is opened only by the server and tool roles, and its "not open here" answer was treated as fatal). Also guards the caller's `const pmix_app_t` array against being edited in place, and a mistyped `PMIX_PARENT_ID` against being dereferenced |

`spawn_reuse` is here for a different reason from its neighbours. The others
need a server because the *data* they want lives behind one; this one needs a
real **launcher**. A singleton stops at the "am I connected?" check before it
reaches the directives under test, and `test/simple/simptest` cannot host it
either — its `spawn_fn` calls `PMIx_server_setup_application()` and then blocks
on the result while running *on* the server's progress thread, so the fake
launch deadlocks. No `make check` test spawns, which is why that has gone
unnoticed. See the third-sweep notes in
[`src/client/AGENTS.md`](../../src/client/AGENTS.md).

A final wide `dmodex` run (10 ranks over 5 nodes) drives the pending-request
list deep enough for the coalescing to matter.

**The group side of `src/client` is covered by `run-group-events.sh`, not
here.** That suite drives the invite/join negotiation, which is realized
entirely through cross-server event notification. Its
`group_invite_others` case belongs to this review: the leader tries to
invite the other ranks without joining, and must be refused. A process may
not form a group it does not belong to — a leader outside its own group
would be waiting on a completion event addressed to a group it is not in.
The case previously asserted that such a group formed on the invitees
alone; that was written from a mistaken reading of the API and has been
corrected.

Two more of its cases belong to the same review. `group_invite_suppress`
has the leader register an ordinary handler for
`PMIX_GROUP_INVITE_ACCEPTED` that ends the event chain — the documented
way for an application to say it handled an event — which used to
suppress the library's own answer counter and hang the invite forever
([openpmix#4059][i4059]); across servers each acceptance arrives as a
separate event chain, which is the case that matters.
`group_invite_nb` drives `PMIx_Group_invite_nb` and a real
`PMIx_Group_join_nb` callback: the non-blocking invite used to announce
nothing at all, so no group formed, and join used to complete before the
construct resolved and so returned no group data. Each invitee checks
that its callback carries the group id and the full membership, which on
this suite had to travel from the leader's daemon.

[i4059]: https://github.com/openpmix/openpmix/issues/4059

**What this suite still does not reach.** `PMIx_Fabric_*` needs a fabric
provider the swarm does not have, so the fabric register/update paths are
covered only by the parameter-validation cases in `client_api.c`.
`PMIx_Compute_distances`'s relay-to-the-server fallback only runs when the
client's own hwloc computation fails, which no test environment here can
arrange. Both gaps are recorded in
[`src/client/AGENTS.md`](../../src/client/AGENTS.md).

### Prerequisite: the clients must link *your* PMIx

The examples are **compiled in a throwaway builder container** and **run in
the long-lived node containers**. Only the shared volume is guaranteed to be
the same in both, so the script insists on `/opt/prte/pmix` — what
`./build.sh` installs — and refuses to fall back to a PMIx baked into the
image. It also repeats `run-tests.sh`'s "containers are running the current
image" preflight. Both failures are otherwise invisible: you get a missing
`pmix_common.h`, or an undefined symbol, and nothing in either message
mentions containers.

So the full sequence from a cold start is:

```sh
./build.sh                              # installs your PMIx into the volume
docker compose up -d --force-recreate   # if the nodes predate the image
./run-client-tests.sh linux
```

### macOS mode

`./run-client-tests.sh macos` compiles the same clients against the in-tree
library and runs them under a single local `prterun`. That still drives the
connected paths a singleton cannot reach — a real server, real
`PMIX_PTL_SEND_RECV` round-trips — but with one server it is a regression
smoke pass, not the multi-server case above. Use it when you have changed
`src/client` and want a quick answer before spending a swarm run.


## 13. The `src/common` API suite (`run-common-tests.sh`)

```
./run-common-tests.sh linux    # across the swarm: several PMIx servers
./run-common-tests.sh macos    # natively: one server, a smoke pass
```

`src/common` holds the public entry points shared by the client, server
and tool roles — query, log, job control, allocation, session control,
monitoring, credentials, IOF. Almost every one has the same shape: decide
whether the request can be answered here, and otherwise pack it and
round-trip it to a server or hand it up to the host.

[`test/unit/common_api.c`](../../test/unit/common_api.c) covers the first
half, because a singleton reaches nothing else — with no server,
`PMIx_Query_info` answers only the two ABI-version keys, `PMIx_Log` falls
back to the local `plog`, `PMIx_Job_control` and `PMIx_Allocation_request`
stop at the "am I connected?" check, and `PMIx_Process_monitor` never gets
as far as its local/remote split. This runner is the second half.

### What spreading the ranks buys

* **Query** — keys the local library does not hold take the full
  pack → `PMIX_PTL_SEND_RECV` → `query_cbfunc` → results-list path,
  including the "some of this resolved locally, ask for the rest" split
  in `pmix_parse_localquery`.
* **Log** — routes through the *server's* `plog` rather than the client's,
  which is the only way the `PMIX_ERR_NOT_AVAILABLE` fallback in
  `log_cbfunc` is ever taken.
* **Job control and allocation** — reach a host that actually implements
  them (prte does; `test/simple`'s `simptest` does not, which is why these
  cannot be `run_*.pl` cases), so the completion path runs against a real
  answer.
* **Monitoring** — this is the reason to spread out at all.
  `pmix_monitor_processing` sorts the requested targets into "local",
  "remote" or both, and merges `pstat` results with the host's. On one
  node every target is local, and the remote and mixed branches — where
  the host upcall and the result merge live — are never entered.
  `monitor_remote` and `monitor_multi` exist for exactly that.
* **IOF** — the forwarding path only exists once a server holds the read
  end of somebody else's stdout. The final case drives a job with
  `--output "file=DIR/%h/rank%R:pattern"`, which makes `pmix_iof_setup`
  expand the conversions and open per-rank sinks.

### Two things about the IOF case that will waste your time

**`PATTERN` is a qualifier on the `file` directive, not a directive.**
It attaches with a colon (`file=NAME:pattern`); comma-separating it is
rejected outright with "The specified output directive is not
recognized". And **without** it, a name containing `%` is not an error
and is not expanded — it is simply a stem with odd characters, and the
files come out as `%h-rank%R.<nspace>.<rank>.err`. That is correct
behavior, so a version of this case that omits the qualifier passes
against any library and proves nothing.

**`%h` names the host that WRITES the file, not the host the rank ran
on.** For a forwarded stream that is the daemon which received it, so a
four-rank job spread over two nodes can legitimately put every file under
one hostname directory. `src/common/pmix_iof.h` documents it that way;
PRRTE's `--help output` text says "the node the process ran on", which is
the looser reading. The test therefore asserts only that the conversions
were expanded at all — no `%` survives in any name — not which host they
named.

### macOS mode

`./run-common-tests.sh macos` compiles the same clients against the
in-tree library and runs them under a single local `prterun`. The
connected query/log/job-control paths are real, but with one server the
monitor's local/remote split collapses to "all local", so this is a
regression smoke pass rather than the multi-server case above.

## 14. The `src/mca/base` unit suite (`run-mca-tests.sh`)

```
./run-mca-tests.sh linux    # in the containers: static and --enable-mca-dso
./run-mca-tests.sh macos    # natively: in-tree, plus an --enable-mca-dso build
```

[`src/mca/base`](../../src/mca/base) is the MCA implementation itself —
the MCA variable registry, the component repository, and the framework
register/open/select/close lifecycle. Its unit suite lives in
[`test/unit/mca`](../../test/unit/mca) and runs under an ordinary
`make check`.

### This is not a multi-node test, and does not pretend to be

Everything in `src/mca/base` is process-local: it reads the environment
and parameter files, registers variables, loads plugins, and opens
frameworks. Nothing in it crosses a node boundary. The ten-node stage at
the end of the Linux run is a contention and load pass — ten independent
copies against one kernel and one CPU set — and confirms the staged
binaries work under the same runtime as the rest of the harness. It is
not a distributed test.

### What the swarm actually buys

**`--enable-mca-dso`, which is the whole reason this runner exists.**
Roughly half of `src/mca/base` is compiled but never executed in an
ordinary build:
[`pmix_mca_base_component_repository.c`](../../src/mca/base/pmix_mca_base_component_repository.c)
is entirely `#if PMIX_HAVE_PDL_SUPPORT`, and `find_dyn_components()` in
[`pmix_mca_base_component_find.c`](../../src/mca/base/pmix_mca_base_component_find.c)
does nothing at all when there are no DSOs to find. A static build walks
`framework_static_components` and stops — so the `project@path` parser,
the repository hash, the `dlopen`/`dlsym`/version-check sequence, the
per-file refcount, and the `show_load_errors` reporting wrapped around
them get **zero** coverage from `make check` on a normal tree. Two of the
memory errors the August 2026 review of that directory found were in
exactly that code.

Secondarily: Linux (the primary development host here is macOS, and this
directory reaches `getcwd`, `geteuid`, the home directory, `syslog` and
`dlopen`), and an optimized `--disable-debug` build, since
`register_variable()` and its neighbours guard developer errors behind
`assert()` and `#if PMIX_ENABLE_DEBUG`.

### The stages

1. **Static build, unit suite.** Against the tree `build.sh` already
   configured, as a baseline.
2. **`--enable-mca-dso` build, unit suite.** A separate prefix and VPATH
   directory, so this library never displaces the one the rest of the
   harness runs against.
3. **"The repository actually loaded components."** With DSOs, the only
   way `pmix_info --all` can name a component is by having `dlopen`ed
   it, so a count near zero means the dynamic path silently found
   nothing — precisely the failure a static build hides. The stage fails
   below ten.
4. **Malformed MCA parameters must not be memory errors.** Each case
   runs `pmix_info --all` with one malformed value and asserts the process
   **survives** — an exit status above 128 is a signal and fails. What it
   prints is deliberately not checked: a malformed MCA parameter is an
   ordinary user mistake, and the only contract is that it may not take
   the library down. The cases include an
   `mca_base_component_path` entry with no `@` delimiter and one with an
   over-long project name (both were a stack buffer overflow),
   `mca_base_verbose=syslogid:<str>` (a use-after-free), every accepted
   shape of `mca_base_component_show_load_errors` including the bare
   framework and `^` forms (a `NULL` dereference), and a deprecated
   synonym.
5. **Ten-node contention pass**, as described above.

The unit suite the first two stages run includes `mca_base_framework`,
whose subject is the register/open/close reference count. That one is
worth having in the DSO configuration specifically: a framework whose
open fails there has real components to tear down, where in the static
build the lists are empty.

### Things to know

**The build volume outlives your branch.** `test/unit/mca` is newer than
some trees sitting in `pmix-build`, and a `config.status` that predates a
directory has never heard of its `Makefile` — `make` then dies with
`test/unit/mca: No such file or directory`. The runner detects the
missing Makefile and re-runs `config.status --recheck` rather than
failing with a message that points nowhere. The same shape of problem,
from the other direction, is the `aclocal.m4` trap described in §8.

**`pmix_info` is used on purpose** for stages 3 and 4: it is the one
installed program that opens every framework, so a single run exercises
the repository across all of them rather than only the ones some client
happens to need.

### macOS mode

`./run-mca-tests.sh macos` runs the in-tree suite and then builds a
second, `--enable-mca-dso` tree out of tree and repeats stages 2–4
against it. It skips the second half if the source directory is
configured in place, because autoconf refuses a VPATH build alongside a
`config.status` in the srcdir — and a test script has no business running
`make distclean` on a working tree to get around that.

## 15. The `src/mca/bfrops` suite (`run-bfrops-tests.sh`)

```sh
./run-bfrops-tests.sh linux    # unit programs in two builds, then across nodes
./run-bfrops-tests.sh macos    # the single-process half only
```

`bfrops` is the serialization engine: everything that leaves a PMIx
process passes through it. The suite has two halves, and they are worth
separating because only one of them needs the swarm.

**The single-process half.** `test/unit/bfrops_darray` and
`test/unit/bfrops_malformed` (plus `bfrops_regex2`,
`bfrops_alloc_inherit` and `nested_darray`) pack and unpack inside one
process. Stages 1 and 2 build and run them twice: once in the tree
`build.sh` configured, and once in a separate `--enable-mca-dso`,
`--disable-debug` tree. That is not a multi-node claim — it is Linux, an
optimized build, and every component a real `dlopen`'d plugin, none of
which a developer on macOS gets.

**The cross-server half, which genuinely needs separate nodes.** Two
things about any pack are decided by the *peer*, not by the process
doing the packing:

- **which module encodes.** `PMIX_BFROPS_PACK` dereferences
  `peer->nptr->compat.bfrops` — the module
  `pmix_bfrops_base_assign_module()` picked from the version string the
  `ptl` handshake exchanged. Inside one process that is always this
  build's newest component, so the assignment never really happens.
- **whether the buffer is described.** Described vs. non-described is
  negotiated at connection time, and the pack and unpack drivers branch
  on it to decide whether each item carries a type tag.

A round trip inside one process is self-consistent under either choice
and therefore cannot fail on either. `examples/datatypes.c` publishes
one value of every interesting type — including nested data arrays and
the typeless array descriptor whose marker pack and unpack must spell
identically — and every rank verifies every *other* rank's copy. Run at
2, 4 and 8 nodes.

**One rank per node, deliberately.** The launches use
`--host node1:1,node2:1,... --map-by node`, not the `node1:2,node2:2`
the other runners use. A rank asking for a peer that shares its node is
answered out of the local datastore and never packs anything, so with
two ranks per node those pairs pass no matter what state the encoders
are in — the run can be green with the cross-node half broken.

### What a failure looks like

Every rank prints `datatypes: rank N: PASS` or names the type that came
back wrong. The runner counts the PASS lines and requires one per rank,
so a run in which some ranks never got that far fails rather than
reading as a pass. A stream desynchronization — the failure mode when
pack and unpack disagree about a marker — shows up as several
consecutive `MISMATCH` lines starting at the value after the one that
disagreed, not at the one that caused it.

### macOS mode

`./run-bfrops-tests.sh macos` runs the unit programs in the local tree
and then drives `examples/datatypes` through a single `simptest` server.
That is not a substitute for the swarm stage — one server means one peer
module and one negotiated buffer type — but it catches an outright break
before you spend ten containers on it.

---

## 16. The `src/mca/gds` suite (`run-gds-tests.sh`)

```sh
./run-gds-tests.sh linux    # ten-container swarm
./run-gds-tests.sh macos    # the single-host subset
```

`gds` is the datastore: everything a process `PMIx_Put`s, every
job-level value a launcher hands a server, and every remote value that
arrives through a fence lives in, and comes back out of, a `gds` module.
Two things about it are invisible to `make check`, and they are not the
same thing.

### Why this suite exists

**`gds/shmem3` is not built on macOS at all.** Its `configure.m4` gates
on a 64-bit, non-Apple host, and unlike the other environment-specific
components it carries no `|| test "$pmix_testbuild" = "1"` escape — so
`--enable-test-build` does not reach it either. A developer working on a
Mac gets *no* compiler coverage of that component: not a weaker test,
none. Since `shmem3` outbids `hash` wherever it runs, that is the module
serving most real Linux jobs. The first stage here simply compiles it,
in two configurations, with `--enable-devel-check` so a warning is an
error; everything downstream of that is a bonus.

**The datastore's job is to answer for processes that are not here.** A
rank asking for a value its own node already holds is served out of the
local tables and never touches the modex machinery. So a single-node run
is self-consistent under a datastore that drops every remote proc — and a
datastore that mishandles the modex is not hypothetical. `shmem3`'s
`store_modex` callback returns the unpack "ran off the end" code where
the base envelope walker expects `PMIX_SUCCESS`; the walker reads any
other status as a failure of the contribution it is walking, so it would
store the **first** proc of each server's contribution, discard the rest,
and report success. That particular one is dormant — `shmem3` is
excluded from storing modex data by design for now, because
`PMIX_GDS_STORE_MODEX` always resolves the local module and a server
assigns itself `hash` — but nothing in `test/unit` could see it either
way, and `hash` serves this path for real.

That is why every launch below uses one slot per host
(`--host node1:1,node2:1,… --map-by node`). With two ranks on a node,
half the gets are answered locally and the run can be green with the
remote half broken — the same reasoning as `run-bfrops-tests.sh` (§15).

### Stages

| Stage | What it covers |
|-------|----------------|
| build | The source is copied into a container, `autogen.pl`'d once, and configured twice — default and `--enable-mca-dso`. Each build must produce `shmem3` objects, list `shmem3` in `static-components.h`, and pass `gds_datastore`, `gds_fallback` and `proc_array_id`. |
| collective | `examples/datatypes` over 2, 4 and 8 separate PMIx servers: put, commit, fence with `PMIX_COLLECT_DATA`, then verify every peer's values. This is the modex path. |
| scopes | `examples/client` over the same geometry. `datatypes` puts everything at `PMIX_GLOBAL`; this puts at `PMIX_LOCAL` and `PMIX_REMOTE` separately and reads each peer back, so the scope routing in `store` and the scope filtering in `fetch` have to agree *across a server boundary*, not merely within one process. |
| hash | The same geometry with `PMIX_MCA_gds=hash`, so both shipped components are covered and a divergence between them shows up as one passing and the other failing. |
| direct | `examples/dmodex`: commit with no collective fence, so each get is answered by the owning proc's server on demand. That is the `assemb_kvs_req` / `accept_kvs_resp` path — the module slots `shmem3` leaves `NULL` and routes to the local module. |
| fallback | The collective run again with `PMIX_MCA_gds_shmem3_force_client_attach_failure=1`, so every client's fixed-address attach fails and it has to switch to the next module and re-request its job data. A regression here is a failed `PMIx_Init`, not a wrong answer. |

The build stage copies the tree into the container rather than
configuring a VPATH build against the read-only mount, which is what
`run-bfrops-tests.sh` does. That costs one `autogen.pl` per run and buys
not caring whether the developer's srcdir has been configured in place —
which most have, and which blocks a VPATH build two different ways (§15).
Skipping the headline stage on the ordinary developer configuration would
defeat the runner.

### The environment goes to two places, and they are different

An MCA parameter read by the *client* library has to reach the app
process, which is `prterun -x`. One that has to reach the PMIx server
inside each `prted` has to be in the environment `prterun` itself was
started with, because that is what PRRTE forwards to the daemons it
launches. `run_across_nodes()` sets both; dropping either gives a run
that looks configured and is not.

### What it deliberately does not cover, and one overlap

`examples/datatypes` is also driven cross-node by `run-bfrops-tests.sh`.
That is the same program with a different subject: there it is asked
whether every data type survives the *encoders*, here whether the
*datastore* keeps and returns what it was given — which is why this
runner repeats the geometry under three `gds` configurations and that one
does not. If you change `datatypes.c`, both suites are downstream.

`examples/client` runs only in the swarm stages, never against
`simptest`. It asks for `PMIX_LOCAL_PROCS`, which the **host** supplies
at `register_nspace` time and PMIx then stores and returns — PRRTE
provides it, `simptest` does not. Against a host that does not, the
client treats the `PMIX_ERR_NOT_FOUND` as fatal, jumps over the entire
put/fence/get section it exists for, and returns 0: success, having
tested nothing. That is why the runner grades it by counting its per-key
`returned correct` lines rather than trusting its exit status, and why
the macOS mode drives `datatypes` instead.

Nothing here covers the *cross-version* half of `shmem3`: a server and a
client built from different releases mapping the same segment. The
layout stamp (`PMIX_GDS_SHMEM3_LAYOUT_ID`) and the component rename
discipline that guard it are described in
[`src/mca/gds/shmem3/AGENTS.md`](../../src/mca/gds/shmem3/AGENTS.md); a
test for them needs two PMIx installs, which this harness does not build.

### macOS mode

`./run-gds-tests.sh macos` runs the three unit programs in the local tree
and drives `examples/datatypes` through a single `simptest` server. It
says up front that `shmem3` does not exist on the platform. One server
means every get is answered out of the local datastore, which is exactly
the case the multi-node stages exist to get past — so treat it as a
cheap "did I break it outright" pass, not as coverage.

---

## 17. The `src/mca/ptl` suite (`run-ptl-tests.sh`)

```sh
./run-ptl-tests.sh linux     # the swarm
./run-ptl-tests.sh macos     # single-host subset
```

`ptl` is the socket layer under every other suite here, which is exactly
why it needs one of its own: when the transport is wrong, what the other
runners report is a group that would not form or a datastore that
answered nothing, and the cause is several layers down.

### Why the swarm buys something here

A developer's own `make check` drives the PTL hard, but always over
loopback, on one host, between processes one server started. Four things
it therefore cannot reach:

* **No peer on another host.** A server listens on its local socket,
  and on TCP only for clients and tools of earlier releases, on a
  loopback device. A tool given the TCP address of a server on another
  node must refuse it, and say why, rather than hang on it.

* **Discovery is node-local, and nothing proves it.** The rendezvous
  files a server drops (`<host>/session/<id>`, `<host>/pid/<pid>`,
  `<host>/ns/<nspace>`, in the user's `pmix-user` directory) live in that
  node's tmpdir and name that node's host. On one host "search the tmpdir" always succeeds, so the
  failure path is never entered — and that path used to dereference a
  URI it had not obtained whenever the caller passed
  `PMIX_TOOL_CONNECT_OPTIONAL`.

* **Partial writes.** `send_msg` carries a cursor across `writev()`
  because a socket buffer can fill mid-message, and `read_bytes` resumes
  a payload across `EAGAIN` for the same reason. A loopback socket
  between two processes on an idle machine rarely makes either happen; a
  real TCP connection carrying a modex between containers does.

* **The message-size ceiling.** `pmix_ptl_base.max_msg_size` is checked
  against every inbound header before the payload is allocated. Nothing
  in the tree sets that parameter, so the case where somebody does was
  never run — and "0 means no limit" used to leave the ceiling at zero,
  which refuses every message carrying a payload. The parameter is
  deprecated in favor of `bfrops_base_max_unpack_size`, but still
  applied when set, which is what these cases exercise.

### The cases

| Case | What it pins |
|------|--------------|
| cross-node client | the baseline: put/get/fence between ranks behind two servers. Read this one first when several fail together. |
| direct modex | a real `PMIX_PTL_SEND_RECV` round trip to a peer behind another server — dynamic tag, header, payload |
| `max_msg_size=0` | zero is a "no practical limit" sentinel, not a zero-byte cap |
| `max_msg_size=32` | an explicit ceiling still passes traffic under it |
| tool by nspace | rendezvous-file discovery on the tool's own node |
| tool discovery is node-local | the same namespace from another node fails **promptly and cleanly** — not a hang, not a crash, and not a false success |
| a server on another node is not dialled | a tool on `node2` given `node1`'s first IPv4 address (and the DVM's port, when it has a TCP one) refuses before it dials: `PMIX_ERR_NOT_SUPPORTED`, since a TCP address alone does not say what release the server is |
| tool loses its server | the client half of `lost_connection`: the tool must notice the drop and unwind rather than block forever on a reply that will never come |
| exhausted port range | told to use one port and finding it taken, the listener must fail. It used to run off the end of its port loop, and `listen()` on an unbound socket happily gets a port of the kernel's choosing — so the server came up advertising an address that had nothing to do with what it was told to use |

### Things to know

**The DVM URI is parsed the way PMIx parses it.** The cases that use it
split `<nspace>.<rank>;tcp4://<addr>:<port>` from the *back*, because a
namespace may itself contain dots (PRRTE names one after the host).
Splitting from the front finds the wrong separator on exactly the
namespaces this harness produces.

**The port-range case needs the port actually occupied.** It parks a
Python listener on node1 and *verifies* the port is taken before
launching; if it could not take the port, the case skips rather than
passing on a range that was never exhausted.

### macOS mode

`./run-ptl-tests.sh macos` is not a multi-node test and does not pretend
to be — it runs the baseline client and the two message-size-ceiling
cases against a single local server. The ceiling cases lose nothing by
being local: the parameter is read once, at framework registration, and
the defect it guards against made every payload-bearing message fail.
Everything else in the suite needs a second host by construction.

## 18. The `src/runtime` suite (`run-runtime-tests.sh`)

```sh
./run-runtime-tests.sh linux     # the swarm
./run-runtime-tests.sh macos     # single-host, both configurations
```

`src/runtime` is the layer every PMIx process passes through exactly once
on the way in and once on the way out: `pmix_rte_init` /
`pmix_rte_finalize`, the `pmix_globals` object they build and tear down,
the MCA parameter registry, the progress-thread engine, and the
`pmix_info` support library. Most of it is single-process, and
`test/unit`'s `runtime_init`, `progress_threads`, `info_support`,
`client_cycle` and `tool_cycle` cover it on the developer's own machine.
Three things they do not.

The suite also carries `threads_primitives`, which belongs to
`src/threads` rather than to this directory. It is here because
`src/threads` has no runner of its own and the progress-thread engine is
its only in-tree caller, and because both of the things this runner adds
happen to be exactly what that test needs — see "why `threads_primitives`
rides along" below.

### Why the swarm buys something here

* **Linux-only code that never compiles at home.** The progress thread's
  CPU-affinity path — `start_progress_engine`'s `parse_cpu_range` and the
  `pthread_setaffinity_np` call it feeds — is inside
  `#ifdef HAVE_PTHREAD_SETAFFINITY_NP`. macOS has no such function, so on
  the primary development host that code is not merely untested, it is
  not compiled: `progress_threads` reports its whole `cpulist:` group as
  `SKIP` there. It takes user input straight from the
  `pmix_progress_thread_cpus` MCA parameter or the
  `PMIX_BIND_PROGRESS_THREAD` attribute, and used to hand it to `strtoul`
  and `CPU_SET` unchecked — `strtoul` reports 0 for a token with no
  digits, so `cpu0` quietly became "bind to cpu 0", and a number past the
  end of the mask is dropped by glibc but written past the end of it by
  BSD.

* **An optimized build.** Every tree in this workflow configures
  `--enable-debug`. `start_progress_engine` opens with
  `assert(!trk->ev_active)` and `pmix_info_close_components` with an
  assert on its refcount; both vanish under `NDEBUG`, which is the build
  users get.

* **Re-entrancy under a real runtime.** This directory's standing
  requirement is that a second `PMIx_Init` starts from a clean slate, and
  nearly all of its recent history is about that. `client_cycle` and
  `tool_cycle` cycle init/finalize 1200 times each; running them on Linux
  *and* optimized is where a leak or a stale latch that macOS/debug hides
  shows up.

### Why `threads_primitives` rides along

Both of the reasons above apply to it directly, which is what earns it a
place in a suite named for another directory.

`pmix_thread_join` used to hand its own `(pthread_t) -1` "no thread here"
sentinel straight to `pthread_join`, which POSIX leaves undefined. The
platform difference is the whole point: on macOS `pthread_join` returns
an error for it, so the regression case merely *fails*; on glibc
`pthread_t` is a pointer into the thread descriptor and the identical
call dereferences the sentinel, so the program dies of SIGSEGV with its
buffered output lost. A developer running `make check` at home sees the
weaker of the two signals. Verified in this image against glibc 2.39: with
the guard removed the program exits 139, and a five-line C file calling
`pthread_join((pthread_t) -1, &ret)` does the same on its own.

And `pmix_thread_start`'s parameter validation sits inside
`if (PMIX_ENABLE_DEBUG)`, so stage 2 is the only place the release shape
of that function is ever run. The test compiles that one case out under
`NDEBUG`, which is why it reports 31 cases in stage 1 and 30 in stage 2 —
that difference is expected, not a skip.

### The four stages

1. **`--enable-debug`** — build from a copy of your tree in the
   container and run all six programs.
2. **`--disable-debug`** — the same, in the configuration users get.
3. **CPU binding through `PMIx_Init`.** The unit test drives *named*
   progress threads, because those are the ones it can create and destroy
   at will. The list is also read for the **shared** thread, straight out
   of `pmix_rte_init`, and that is the path a user actually takes — so
   this stage drives it with the MCA parameter against a program that
   stands up a real server. Both directions are asserted, and the second
   matters more: with binding declared *required*, a list from which
   nothing usable can be extracted must make init fail rather than leave
   the thread silently bound to cpu 0. It also checks that the diagnostic
   is the one about the list, since a missing `show_help` topic turns any
   of these into "I couldn't find that help reference".
4. **Node identity across real servers.** `pmix_rte_init` settles each
   process's own node identity and `pmix_set_aliases` records the form of
   the name the FQDN policy did not keep, so `pmix_check_local` matches
   this node under either. That call used to be skipped whenever the host
   supplied the name — which every resource manager does — leaving the
   alias list empty. This stage runs `simple_resolve` across four nodes
   and asserts every rank resolved its own node's peers and that all four
   nodes appear in the node list.

### What stage 4 is not

It cannot exercise the FQDN half. The swarm's containers are named
`node1`..`node10` with no domain part, so `pmix_set_aliases` has no second
form to record and the interesting branch is never taken. Engineering
dotted hostnames into `docker-compose.yml` would ripple through every
other runner here for one branch that `test/unit/runtime_init` already
pins down directly — it hands `PMIx_server_init` an FQDN and checks that
both forms resolve. So the FQDN case is deliberately left to the unit
test, and this stage guards the ordinary short-name path across nodes
against the same change.

### Two things about how it builds

Unlike the older runners here, stages 1 and 2 build from a **copy** of
the source rather than a VPATH tree against the read-only mount. Autoconf
refuses a VPATH configure outright while the source directory holds a
`config.status` ("source directory already configured; run make distclean
there first"), and a developer's own tree is configured in place. An
already-configured VPATH tree does not escape it either: touch any
`Makefile.am` on the host and maintainer mode re-runs `config.status` in
the container, which re-runs `configure`, which hits the same wall. The
VPATH form therefore works right up until the moment you edit something,
which is the moment you want to run it. Copying costs a full build per
stage and is immune to whatever state the host tree is in.

Stage 4 is the exception: it runs against the PMIx that `./build.sh`
installed into the volume, because that is the library `prted` — the
actual PMIx *server* in this picture — is linked against. Run
`./build.sh` against your tree first or that stage reports on whatever
was there before. Every runner here that drives `prterun` has the same
contract. Note also that the nodes mount the build volume **read-only**,
so anything that has to be compiled into it must be built from a
`docker run`, not with `docker exec` on a node.

## 19. The `src/server` suite (`run-server-tests.sh`)

```sh
./run-server-tests.sh linux     # the swarm
./run-server-tests.sh macos     # single-host subset
```

`src/server` is the server-role half of `libpmix` — the code a launcher
daemon (here `prted`) runs. Its central decision, taken in
`pmix_server_get()`, is whether a request can be answered out of what
this server already holds or has to be deferred and fetched from whoever
hosts the target process. **On one node that decision has one arm.**
Every rank is local, every key is already in the local datastore, and the
entire remote half of the file — the direct-modex engine: `local_reqs`,
`remote_pnd`, `dmdx_cbfunc` → `_process_dmdx_reply` →
`pmix_pending_resolve` — never executes. That half is not a corner case;
it is where the deferred-request lifetime bugs live, and it is why this
runner exists.

**Every stage puts one rank per node.** That is not load spreading. With
two ranks on a node, a rank asking for its neighbour's data is answered
out of local storage and the request never leaves the server, so a run
can be green with the whole remote path broken. If you change the
geometry of a stage here, keep one rank per node.

What each stage reaches:

| Stage | What it drives |
|-------|----------------|
| `dmodex`, `modex_twice`, `group_dmodex` | A rank fetches a peer's data from a server that is not its own — the only thing that exercises the local-vs-remote classification, the deferral onto `local_reqs`, the host `direct_modex` up-call and the reply ingest. `modex_twice` repeats the fetch so the second request joins an existing tracker instead of creating one. |
| `dynamic` | Spawn plus connect, so a rank gets a key from a process in a *different* namespace: the `diffnspace` arm of `_satisfy_request()`, which packs job-level data ahead of the per-rank data. |
| `multi_nspace_group` | A group spanning namespaces and nodes, driving the two-level block/tracker engine through a real host rather than through `simptest`. |
| `resolve`, `simple_resolve` | `pmix_server_resolve_peers()` / `pmix_server_resolve_node()`. |
| `pub` | Publish/lookup/unpublish — the setup-caddy family, whose whole job is to survive a host up-call and answer exactly once. |
| `iof-dvm` | Two jobs in a row against one **persistent** DVM. `prterun` attaches as a *tool* and calls `PMIx_IOF_pull`, which is the only thing that drives `pmix_server_iofreg()`/`iofdereg()` on the daemon; a transient DVM never gets there because it is torn down with the job. The second registration happening after the first deregistered is the sequence that fails if a registration caddy is released while the host still owns it. |
| `valgrind-server` | The daemon itself under valgrind. |

### What this deliberately does not cover

`resolve` and `simple_resolve` take the **host** arm: `prte` implements
the query interface, so the server's own local-datastore fallback
(`pmix_server_locally_resolve_peers`/`_node`) is never reached. That
fallback is what runs under a host *without* query support, and it has no
coverage here. Saying so is more useful than implying otherwise.

The valgrind stage runs the DVM on a single node, so it is about the
request handlers, the caddy accounting and the collective trackers — not
about direct modex. Do not let it stand in for the multi-node stages.

### The valgrind stage

This is the only leak check anywhere in the harness that runs against the
**server** library. Every other suite valgrinds a client, and a client
never executes `src/server` at all.

Two mechanics are load-bearing:

- The stage passes `--fullpath-after=` (empty argument) so valgrind
  prints full source paths rather than basenames. PRRTE has its own
  `pmix_server.c`, `pmix_server_fence.c` and `pmix_server_gen.c`, so a
  basename match would attribute PRRTE's leaks to PMIx and a path match
  would find nothing. With full paths, ours read
  `/pmix-src/src/server/...` and PRRTE's read
  `/src/prrte/src/prted/pmix/...`.
- Only *definitely lost* blocks whose allocation stack passes through
  `src/server` are failed on. `prte` leaks at exit in ways that are not
  this suite's business — a current run shows one definite leak of ~8 KB
  in `prte_iof_base_write_output`, which is PRRTE's — and holding the
  stage to a whole-process clean bill would make it permanently red and
  therefore ignored.

The image carries valgrind. On nodes started from an image built before it
did, the stage installs it into the one node it needs at run time, and
skips cleanly if there is no network to do that with.

---

## 20. The `src/tool` suite (`run-tool-tests.sh`)

```sh
./run-tool-tests.sh linux     # the swarm
./run-tool-tests.sh macos     # single-host subset
```

`src/tool` is the tool-role half of `libpmix`. A tool is the only PMIx
role that holds connections to **several servers at once** and picks
which of them is *primary* — the one that services queries, spawns and
notifications that are not directed anywhere in particular. That choice
is the whole subject of the directory: `pmix_tool_retry_attach`,
`pmix_tool_retry_set`, `disc` and `getsrvrs` each repoint
`pmix_client_globals.myserver` while the peer objects are simultaneously
held in `pmix_server_globals.clients`, and their reference accounting has
to balance exactly against `PMIx_tool_finalize`.

`test/simple/tool_server_switch` (run by `make check` through
`test/unit/run_toolswitch.pl`) already drives that API in a loop, with
both servers on one host - which is the only place a tool's servers can
be: a tool reaches only a server on its own node. What one host cannot
show is what crosses nodes behind those servers:

- the IOF a tool receives is generated on its own node, so
  `tool_iof_handler` never sees a payload that was relayed daemon to
  daemon before it arrived;
- a server on another machine, which the tool must refuse to dial.

### Two DVMs, not one

The suite brings up two *independent* DVMs — one headed on `node1`, one
headed on `node2` — rather than one DVM spanning both. Within a single
DVM the tool would have to be handed some non-head daemon's URI, and
nothing publishes those; two heads each report their own through
`--report-uri`.

### A server on another node is refused

A PMIx server takes no connection from another node: it listens on its
local socket, and on TCP only for clients of earlier releases, on
loopback. A tool given a TCP address alone refuses it.
The first stage hands a tool on `node1` a TCP URI at `node2`'s first
IPv4 address (DVM B's port when it has a TCP one): it must fail with
`PMIX_ERR_NOT_SUPPORTED` and say why. DVM B's own
URI names its local socket by default, whose path on `node1` leads
nowhere - a tool handed that would fail for the wrong reason.

| Stage | What it drives |
|-------|----------------|
| a server on another node | a tool on `node1` given a `tcp4://` URI at `node2`'s address fails with `PMIX_ERR_NOT_SUPPORTED`, saying it was given a TCP address alone - not a hang, not a crash, not some other server |
| tool IOF across nodes | `prun` attached to the persistent DVM **is** a tool, so every byte it prints arrived through `tool_iof_handler`. The job is placed on `node3`/`node4`, which the tool is not on, so each payload was relayed by a daemon other than the tool's own. The assertion is that output arrives from *two* distinct nodes: one would mean the tool only ever received its own node's output. |

`prun`, not `prterun`, for the IOF stage: `prterun` brings up a DVM of
its own, while `prun --dvm-uri` attaches to the persistent one as a tool,
which is the shape we want. (`prterun` also has no `--dvm-uri` option and
fails the command line outright.)

### macOS mode

One host means the IOF relayed from other nodes is not reproducible.
What the native mode does is bring up two independent DVMs on this
machine, which gives the tool two *distinct* servers — so the
attach/switch/disconnect reference accounting runs for real. It runs
`toolswitch -q` (queries skipped: a second DVM on the same host answers
out of the same state as the first). Do not let it stand in for the
linux mode.

---

## 21. Output forwarding for a spawned job (`run-spawn-iof.sh`)

```sh
./run-spawn-iof.sh linux      # the swarm; there is no macOS mode
```

A job spawned through `PMIx_Spawn` should be treated the way its parent
is being treated: whoever receives the parent job's output should receive
the child's. [`docs/how-things-work/iof_inheritance.rst`](../../docs/how-things-work/iof_inheritance.rst)
is the design document; this runner is its reproducer.

### Why one host cannot answer this

Responsibility is split between the two projects, and the split is what
makes the geometry matter:

* **PMIx** decides who gets a copy, by walking the subscriptions
  (`pmix_iof_req_t`) held by **one** PMIx server — the server inside the
  daemon that the requesting tool attached to.
* **PRRTE** decides which daemon a job's output is relayed to.

So two daemons appear in the story and they need not be the same one:
the daemon **the tool attached to**, which holds the subscription
covering the parent job, and the daemon hosting **the rank that calls
`PMIx_Spawn`**, which is where the spawn command lands and therefore
where PMIx performs the inheritance.

Put the spawning rank on the tool's own daemon and the two coincide. That
is a real configuration — a single-node DVM, or `prterun` on one node —
and it is also the configuration in which the test proves nearly nothing:
a library that routes nothing at all still passes it.

### The cases

| # | Launch | Tool's daemon | Spawning rank | Child | What it is for |
|---|--------|---------------|---------------|-------|----------------|
| 1 | persistent DVM, `prun --host node1:1` | node1 (HNP) | node1 | node2 | **Control.** Says the example, the launcher and the capture all work. |
| 2 | persistent DVM, `prun --host node2:1` | node1 (HNP) | node2 | node1 | Only the placement of one rank differs from case 1. This is the case that failed before the delivery-time fallback landed. |
| 3 | persistent DVM, `prun --host node2:1,node1:1 -np 2` | node1 (HNP) | node2 | node3 | **The strong one.** Three different daemons, so nothing about the answer can be read out of local state. |
| 4 | `prterun`, node1 left out of `--host` | node1 (`prterun` itself) | node2 | node3 | What a user sees under `prterun`. Weaker evidence — see below. |
| 5 | persistent DVM; `iof_watcher` started on **node3** | node3 (**not** the HNP) | node2 | elsewhere | A tool that pulls a job **already running**, from a daemon that hosts none of it. |
| 6 | as case 3, with `prun --output tag` | node1 (HNP) | node2 | node3 | **Formatting.** The child's lines must come back tagged like the parent's, though `prun` never saw the child's spawn request. |

Case 3 is worth understanding before changing the geometry. Case 2 leaves
the child's placement to the mapper, which fills from the first free slot
— node1, the tool's own node. The child's output therefore reaches the
tool's server from a process that server hosts, and a delivery-time
decision taken there could be reading local state rather than routed
output. Listing node2 **first** puts rank 0 (the spawner) there and rank
1 on node1, which consumes the slot the child would have taken and pushes
it out to node3. The runner checks that three distinct nodes really
appear and reports SKIP rather than PASS if the mapper placed things
some other way.

The DVM spans six nodes and the parent job is one rank, because `--host`
**is** the allocation: a parent that fills it leaves the spawn nowhere to
land, and the job then blocks until the launch timeout — which reads
exactly like a library hang and is not one.

Case 4 is reported separately because `prterun` also writes output
*locally*, which can carry a child's bytes to the terminal by a route
that has nothing to do with the subscription being inherited. A pass
there is not a substitute for a pass in cases 2 and 3.

Case 6 asks the other half of "treated the way its parent is treated".
The spawn names no formatting directive and PRRTE copies none by default,
so the only way the child's lines can come back tagged is the server at
the HNP telling `prun`, with the first of them, whose formatting the
child inherits (`PMIX_IOF_JOB_DIRECTIVES`; see "Formatting" in the design
document). Before that, case 6 passed its routing check and failed this
one.

### Reading a failure

If the child's lines never come back, that alone does not say whether the
forwarding dropped them or the child never ran — and those want opposite
repairs. So the example is run as `spawn_iof --markers /tmp`, which makes
every process also drop a file of the same content **on the node it ran
on**, by a channel that has nothing to do with IOF. The runner gathers
those from all ten nodes and prints them under every case, so each result
comes with the layout that produced it. `judge` uses them: "the child job
never ran" and "the child ran on node4 but none of its output reached the
tool" are different verdicts.

The parent's own output is checked first and separately. If the tool is
not receiving *that*, the premise of the case is gone and the child's
absence says nothing about inheritance; the runner says so rather than
returning a confident wrong answer.

Markers go to each node's own `/tmp` because the shared volume is mounted
**read-only** in the node containers. The name deliberately does not
match `pmix*` — that is the glob `cleanup_swarm` sweeps between cases,
and these files have to survive until they are collected.

### Case 5, and why the tool's own daemon is a third variable

Cases 1–4 all attach their tool to the HNP, which is what `prun` and
`prterun` do — and the HNP is special: every `prted` forwards to it, and
it hands everything it receives to its *own* PMIx server. So none of them
asks whether output can reach a tool whose subscription is held
somewhere else.

Case 5 does. `examples/iof_watcher.c` calls `PMIx_tool_init` with no
directives, so it attaches to whatever server is local to the node it is
started on; started on node3 it is a tool on a **non-HNP** daemon that
hosts none of the job's processes. It then pulls a job that is **already
running** — the only case here that depends on the runtime recording an
interest after the fact rather than at launch.

**Ordering is the point, not a detail.** The watcher has to be
subscribed *before* the child exists, or a pass would only show cached
output being replayed. `spawn_iof --delay` holds the spawn open long
enough for that, and both lines the case asserts on — the parent's
`spawned` line and the child's own output — are written *after* the
watcher subscribes. Nothing in it depends on the cache.

### What it deliberately does not cover

Output forwarding to a tool watching a job through something other than
`PMIx_IOF_pull` or a spawn it issued — no such path exists today — and
the `stdin` direction, which is not what any of this is about.

### No macOS mode

The subject is which daemon holds a subscription. One host has one
daemon, so only the control case can be built there. The script says that
and exits rather than running something that would look like coverage.

## 22. Open MPI jobs (`run-mpi-tests.sh`)

```sh
git clone --recursive https://github.com/open-mpi/ompi.git /path/to/ompi
(cd /path/to/ompi && ./autogen.pl)     # but do not configure it there
OMPI_SRC=/path/to/ompi ./build.sh
docker compose up -d
./run-mpi-tests.sh
```

With `OMPI_SRC` set, `build.sh` also builds that Open MPI checkout into
`/opt/prte/ompi`, against the PMIx and PRRTE it just installed. The checkout
is mounted read-only and built out of tree, so it must hold a `configure`
script and no in-tree build. The host needs `flex`, to generate a source file
that Open MPI's build would otherwise write into the checkout.

The other runners' clients put and get what a test tells them to. An MPI job
publishes what its transports need and retrieves the peers it talks to.

### The cases

| Case | What passes |
|------|-------------|
| preflight | Open MPI installed no PMIx or PRRTE of its own, and an MPI program loads the PMIx under test |
| `hostname` | 8 processes, exactly two on each of 4 nodes |
| `ring_c` | Open MPI's own example completes on all 8 ranks across 4 nodes |
| `mpi_exchange`, fence collects | 8 ranks on 8 nodes each exchange a message with every other rank, and the contents are right |
| `mpi_exchange`, fence does not collect | The same, with `pmix_base_collect_data=0`, so each server has to ask the others for their ranks' data (direct modex). The case fails unless there was a request for each of the 56 pairs of ranks |

Both exchanges set `pmix_base_async_modex=0`. With it on and the fence not
collecting, Open MPI calls `PMIx_Get_nb` and frees the key before the
callback, so the servers are sometimes asked for a key that does not exist
and the job hangs (5 of 25 runs on 2026-12-21, none once the key was kept).

### What it does not cover

Real networks and scale: the nodes are containers on one host, sharing a
kernel and its CPUs. Nor is it a test of MPI itself; the `mpi4py` workflow
runs a full MPI suite, on one node. There is no macOS mode.

### In CI

`.github/workflows/multinode.yaml` runs `run-tests.sh linux` and this script
on pull requests to `master`, with PRRTE `master` and Open MPI `main`. On a
failure it keeps the logs of the builds and the tests as an artifact named
`multinode-logs`.

## 23. On a real cluster (`./run-*.sh cluster`)

The same suites run on real nodes, reached with `ssh`. Nothing here needs
Docker, root, or a copy of the harness on the other nodes.

```sh
# PMIx, and PRRTE built with it, installed where every node sees them
./cluster-setup.sh --prefix /shared/pmix --prrte /shared/prrte \
                   --nodes cn01,cn02,cn03,cn04
# export the settings that it prints, then
./run-tests.sh cluster
./run-gds-tests.sh cluster
```

### What it needs

- **At least two nodes.** Eight run everything. A case that names more nodes
  than there are is skipped, and says so.
- **`ssh` that asks for nothing** from the first node to the rest, and from
  the machine you run it on to every node, unless that is the first node.
- **The same paths on every node** for PMIx, PRRTE, and the directory that
  the test programs are compiled into. Build PRRTE with
  `--enable-prte-prefix-by-default`, so its daemons are found on nodes where
  it is not on your `PATH`.
- **A `/tmp` of its own on each node.** The preflight checks this.
- **The nodes to yourself.** Between cases, every `prted`, `prte`, `prterun`,
  `prun` and `pterm` of yours on those nodes is killed, and the session
  directories they left in `/tmp` are removed. Other users' are not touched.

The source has to be visible on the machine you run it on, and nowhere else.

### Settings

`cluster-setup.sh` takes an option for the ones it can, and prints what to
export.

| Variable | Meaning | Default |
|----------|---------|---------|
| `PMIX_CLUSTER_NODES` | The nodes, separated by commas, with the one that runs the tools first | See below |
| `PMIX_CLUSTER_HOSTFILE` | The same, one per line | |
| `PMIX_CLUSTER_PREFIX` | The PMIx under test | The one that `prted` loads |
| `PMIX_CLUSTER_PRRTE_PREFIX` | PRRTE | From `prte` on `PATH` |
| `PMIX_CLUSTER_OMPI_PREFIX` | Open MPI, for `run-mpi-tests.sh` | None, and that suite is skipped |
| `PMIX_CLUSTER_STAGE` | Where the test programs go: shared, and writable by you | `<PMIx prefix>/cluster-tests` |
| `PMIX_CLUSTER_RSH` | How to reach a node | `ssh`, with no prompts |
| `PMIX_CLUSTER_LOCAL_HEAD` | 1 if the first node is this machine, 0 if not | By comparing names |
| `PMIX_CLUSTER_ENV_FILE` | A file every command sources first, say to load a module | |
| `PMIX_CLUSTER_KEEP_RM_ENV` | 1 to keep the scheduler's environment | 0 |

With no nodes named, they come from the Slurm, PBS or LSF allocation you are
in. The scheduler's variables are then hidden from PRRTE, which would
otherwise use the allocation in place of the hosts that a case names, so
PRRTE launches with `ssh` there too.

The nodes also do not see any `PMIX_*`, `PRTE_*` or `OMPI_*` variable you
have set, because the containers start without them. To set one for a run, put
it in `PMIX_CLUSTER_ENV_FILE`.

### What does not run

| Suite | On a cluster |
|-------|--------------|
| `run-class-tests.sh`, `run-mca-tests.sh` | Nothing: they build PMIx in other configurations and run its unit tests, on one node |
| `run-bfrops-tests.sh`, `run-gds-tests.sh`, `run-runtime-tests.sh` | All but the stages that do the same |
| `run-python.sh` | Needs the bindings: configure PMIx with `--enable-python-bindings`, and give its build directory to `cluster-setup.sh --pmix-build` |
| `run-mpi-tests.sh` | Needs `PMIX_CLUSTER_OMPI_PREFIX`, with Open MPI's `ring_c` example compiled into its `bin` |
| `run-server-tests.sh` | The valgrind stage needs `valgrind` on the first node; it is not installed for you |

### How it works

A case is written once, for the swarm. Its commands go through `RUN`, `ON`
and `RAW`, and in `cluster` mode those replace `node<N>`, `/opt/prte/...` and
`/pmix-src` with the real names and paths, and turn real host names in the
output back into `node<N>`. The comment at the top of `cluster-common.sh`
has the rules that a new case has to follow for that to work.
