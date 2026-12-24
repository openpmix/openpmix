.. _label-developers-testing:

Testing PMIx
============

PMIx has two bodies of tests. They answer different questions, and most
changes need both.

.. list-table::
   :header-rows: 1
   :widths: 22 39 39

   * -
     - In-tree tests (``test/``)
     - Container harness (``contrib/dockerswarm/``)
   * - Question
     - Does each piece of the library do what it should?
     - Does the library work under a real launcher, with processes on
       different nodes?
   * - PMIx servers
     - None, or one started by the test
     - One per node, up to ten, inside PRRTE's daemons
   * - Needs
     - A configured build tree. No installation and no launcher
     - Docker, and network access the first time
   * - Run with
     - ``make check``
     - ``build.sh``, then a ``run-*.sh`` script

The split matters because of how PMIx works. A process that asks for data
its own server holds is answered on the spot. Only when the data belongs to
a process on *another* node does the request pass from server to host to
server. No single-node test can reach that path, and a library that has it
wrong can pass every one of them.


Before you start
----------------

Run functional tests only against an ordinary build. A tree configured
with ``--enable-test-build`` replaces missing third-party libraries with
stand-ins that do nothing. It shows only that the code compiles, and tests
that use those components fail in it. To check a tree:

.. code-block:: sh

   shell$ grep PMIX_TESTBUILD src/include/pmix_config.h

How a tree is configured also decides what its tests can cover:

.. list-table::
   :header-rows: 1
   :widths: 36 64

   * - Configure option
     - What it adds to the tests
   * - ``--enable-legacy-peers``
     - The TCP transport, connections of earlier releases, and their wire
       formats. Without it, tests of these skip or check that they are
       refused
   * - ``--enable-python-bindings``
     - ``test/python``
   * - ``--with-munge``
     - The ``munge`` cases of ``psec_credentials``, if the MUNGE daemon is
       running
   * - ``--enable-mca-dso``
     - Every component is loaded as a plugin, which exercises the
       component search and loading code
   * - ``CFLAGS="-fsanitize=address -g -O1"
       LDFLAGS="-fsanitize=address"``
     - Memory errors are detected as the tests run


The in-tree tests
-----------------

Running them
^^^^^^^^^^^^

.. code-block:: sh

   shell$ make -j 8
   shell$ cd test
   shell$ make check

They run against the build tree, so nothing need be installed. Each test
gets the build tree's components from ``test/pmix_test_env.sh``.

To run one group, or one test:

.. code-block:: sh

   # one directory, without its subdirectories
   shell$ make -C test/unit check-am

   # one subdirectory
   shell$ make -C test/unit/class check

   # named tests
   shell$ make -C test/unit check-am TESTS="ptl_uri server_access"

Automake prints ``PASS``, ``FAIL``, or ``SKIP`` for each test. What a test
printed is in ``<test>.log`` beside it, and ``test-suite.log`` collects
the output of those that did not pass.

* **Read the skips.** A test skips a case, or itself, where the platform,
  the build, or the user's privileges do not allow it. Some cases of
  access between users need root, and shared-memory data needs Linux. A
  run on macOS as an ordinary user is therefore green without having
  tested them.
* **If all the tests that start a server fail together,** the cause is
  usually left in ``$TMPDIR`` by earlier runs. Try again with an empty
  one:

  .. code-block:: sh

     shell$ TMPDIR=$(mktemp -d) make check

  Keep the path short: a Unix socket path is limited to about 100
  characters.
* **Tests in** ``test/unit`` **run one at a time,** even with ``make -j``.
  Many start a server in the scheduler role, and a node can have only one.

What is in ``test/``
^^^^^^^^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 22 18 60

   * - Directory
     - In ``make check``
     - Contents
   * - ``test``
     - Yes
     - ``run_tests00.pl`` to ``run_tests21.pl`` each run one case of
       ``pmix_test``, a server that starts copies of ``pmix_client``:
       fences over various sets of processes with and without data, several
       fences in a row, several namespaces, publish and lookup, spawn,
       connect, resolve, key replacement, and simulated servers.
       ``pmix_environ`` checks the environment functions
   * - ``test/unit``
     - Yes
     - The unit tests, described below
   * - ``test/unit/class``
     - Yes
     - The object system and container classes
   * - ``test/unit/util``
     - Yes
     - The utility functions
   * - ``test/unit/mca``
     - Yes
     - The component architecture itself
   * - ``test/python``
     - If the bindings are built
     - The Python bindings
   * - ``test/simple``
     - Some, through ``test/unit``
     - A small server, ``simptest``, and many clients and tools for it
   * - ``test/topologies``
     - As data
     - Hardware descriptions, most taken from real machines, that let the
       GPU, network, and topology tests run on any host
   * - ``test/multiuser``
     - No
     - ``output-files.sh``: a DVM and a tool run by different users. Run
       as root, with an installed PMIx and PRRTE. CI runs it
   * - ``test/group``
     - No
     - ``run.sh``: two group examples under ``prterun``

What the unit tests are for
^^^^^^^^^^^^^^^^^^^^^^^^^^^

Each unit test is an ordinary C program with its own ``main()``. There is
no test framework to learn. A test prints what it checked and exits with a
non-zero status if anything was wrong. There are three kinds:

* **White-box tests** link with the library and call its internal
  functions. The server tests, for example, build a request by hand, give
  it to the server's handler as though a client had sent it, and read the
  reply. They reach cases a well-behaved client never produces.
* **Process tests** start real servers, clients, or tools in child
  processes and connect them. Most of the transport tests are of this kind.
* **Driver scripts** (``run_*.pl``) start ``simptest`` with a client from
  ``test/simple`` or ``examples`` and judge the result.

Use them in three ways:

* **While you work,** run the group for the code you are changing. Most
  tests take well under a second.
* **Before you push,** run all of ``make check``, as part of the checklist
  in `Before you commit and before you push`_.
* **When you fix a bug,** add a case that fails without the fix. Many of
  these tests began that way, and the comment at the top of each says what
  it protects.

The unit test groups
^^^^^^^^^^^^^^^^^^^^

``test/unit`` holds roughly 200 tests. They are named for the part of the
library they cover. The list in ``test/unit/Makefile.am`` is the complete
one.

.. list-table::
   :header-rows: 1
   :widths: 26 26 48

   * - Area
     - Tests
     - What they cover
   * - Data types and serialization
     - ``bfrops_*``, ``nested_darray``, ``construct_init``,
       ``data_pack_peer``, ``tma_segment_copy``
     - Packing, unpacking, copying, and printing each data type; malformed
       and truncated input; number conversion; what each wire format
       registers
   * - Client API
     - ``client_*``, ``get_api``, ``get_perf``, ``common_api``,
       ``spawn_api``, ``resolve_api``, ``pmix_log``, ``query_*``,
       ``run_get*.pl``, ``run_simpcycle.pl``
     - Arguments and errors of the client functions, repeated init and
       finalize, commit, and get performance
   * - Data storage
     - ``gds_*``, ``run_gds_fallback.pl``, ``shmem*``, ``session_*``,
       ``job_data_*``, ``proc_array_id``, ``update_attach_fail``
     - Storing and finding job, session, and process data; the
       shared-memory segments, their size, contents, and permissions;
       updating a running job
   * - Transport and connections
     - ``ptl_*``, ``rndz_*``, ``idenv``, ``fork_modes``,
       ``connect_inputs``, ``init_paths``, ``finalize_paths``,
       ``host_answers``
     - The handshake, listeners, tokens, peer and server identity, legacy
       peers, user namespaces, timeouts, lost connections, and rendezvous
       files
   * - Authentication and access
     - ``psec_credentials``, ``server_access``, ``server_access_checks``,
       ``server_dmodex_access``, ``server_requester_id``,
       ``nspace_membership``, ``runas_bound``
     - Credentials, the access rule and each place it is applied, the
       identity given to the host, and work done as another user
   * - Server requests
     - other ``server_*``, ``collect_job_info``, ``nspace_grow``,
       ``singleton_register``, ``delete_notice``
     - Each request handler, registration, setup, and the calls a host
       makes into the library
   * - Collectives
     - ``collective_*``, ``tracker_match``, ``trk_*``, ``rank_*``
     - Matching the participants of a collective, deciding when it is
       complete, and what happens when one is lost
   * - Groups
     - ``run_grp*.pl``, ``group_event_source``, ``invite_refused``, ``server_group*``,
       ``server_invite``
     - Construct and destruct, invite and join, decline, timeout, abort,
       and loss of a member or leader
   * - Tools
     - ``tool_*``, ``run_tool*.pl``
     - Init and finalize, attaching to several servers, finding a server,
       relaying requests, and the command-line tools
   * - Events
     - ``event_*``
     - Handler order and chaining, and which events are forwarded
   * - Output forwarding
     - ``iof_*``, ``server_finalize_log``
     - Delivery, flow control, output files and their owner, formatting,
       and inheritance by spawned jobs
   * - Process launch
     - ``pfexec_*``
     - Jobs that PMIx starts itself
   * - Topology
     - ``hwloc_*``
     - Loading, sharing, and adopting a topology, and finding devices
   * - Networks and GPUs
     - ``pnet_*``, ``pgpu_*``, ``pif_discovery``
     - The variables written for each vendor's devices, against stored
       topologies
   * - Monitoring
     - ``pstat_*``, ``psensor_scope``, ``run_monitor.pl``
     - What is measured, for whom, and the limits on it
   * - Other frameworks
     - ``plog_*``, ``pmdl_*``, ``preg``, ``compress*``,
       ``pinstalldirs_expand``
     - Logging, programming-model settings, regular expressions,
       compression, and installation paths
   * - Runtime and threads
     - ``runtime_init``, ``bad_setting``, ``progress_threads``,
       ``threads_primitives``, ``info_support``, ``server_extprogress``
     - Startup decisions, progress threads, and locks
   * - Compatibility
     - ``abi_v4_symbols``, ``deprecated_stats``, ``attr_dictionary``,
       ``server_module_size``
     - Functions and attribute numbers that programs built against earlier
       releases rely on
   * - Source checks
     - ``check_static_init.pl``, ``check_ctor_coverage.py``,
       ``check_convert_help.py``
     - Scans of the source for mistakes the compiler accepts, and a check
       of the help-text converter

The subdirectories:

.. list-table::
   :header-rows: 1
   :widths: 26 74

   * - Directory
     - What it covers
   * - ``test/unit/class``
     - Object construction and inheritance, and the reference count under
       many threads; lists, hash tables, pointer and value arrays, bitmaps,
       ring buffers, and hotels; and these classes shared between processes
   * - ``test/unit/util``
     - Strings, arguments, environment, paths, directories, files,
       networks, users and groups, terminals, shared memory, command-line
       and parameter-file parsing, help messages, output, and the key hash
   * - ``test/unit/mca``
     - Parameters and where their values come from, parameter files,
       component selection and loading, and framework open and close

``test/python`` has a suite for the parts of the bindings that need no
server, one for the generator of its constants, and scripts that run a
Python server with a client, and a Python scheduler.

What the unit tests do not cover
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

* Anything that passes **between** servers. Tests of these paths play both
  sides, or stop at the up-call.
* A real host. ``simptest`` and ``pmix_test`` accept what they are given,
  and implement only part of what a resource manager does.
* Components that were not built. Look at the summary ``configure`` prints
  to see which were.
* Real hardware. The network and GPU tests read stored descriptions.

The project does not measure line coverage, so there is no percentage to
quote. The table above describes the areas covered, not how completely.

The simple programs
^^^^^^^^^^^^^^^^^^^

``simptest`` is the quickest way to run a client against a server, and to
debug either one:

.. code-block:: sh

   shell$ cd test/simple
   shell$ ./run_simptest.sh -n 4                    # four copies of simpclient
   shell$ ./run_simptest.sh -n 2 -e ./simpdmodex    # another client

The build makes a ``run_<program>.sh`` wrapper beside most programs. It
sets the component path, which a tree that has never been installed needs.
Among the clients are ``simppub`` (publish and lookup), ``simpdyn``
(spawn), ``simpdmodex`` (direct modex), ``simpft`` (events and failure),
``simpjctrl`` (job control), ``simpio`` (output), and the ``simpgrp*``
group clients.


The container harness
---------------------

``contrib/dockerswarm`` runs ten containers on a private network, as
though each were a node. Each runs its own PRRTE daemon, and so its own
PMIx server. The PMIx under test is your working tree, committed or not.
PRRTE is there to launch the tests.

This section is an introduction. ``contrib/dockerswarm/README.md`` has the
reasoning behind each suite, and what to know when one fails.

What is there
^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 28 72

   * - File
     - Purpose
   * - ``build.sh``
     - Builds the image, then PMIx, PRRTE, and the test programs
   * - ``Dockerfile``
     - The node image: Ubuntu 24.04 with compilers, libraries, ``ssh``,
       ``valgrind``, and a copy of the PRRTE source. PMIx is not in it
   * - ``docker-compose.yml``
     - The ten nodes. Containers are ``pmix-node1`` to ``pmix-node10``, with
       host names ``node1`` to ``node10``
   * - ``swarm-common.sh``
     - Functions the ``run-*.sh`` scripts share. Not run by itself
   * - ``run-*.sh``
     - The test suites
   * - ``python/``
     - Python clients for ``run-python.sh``
   * - ``mpi_exchange.c``
     - The MPI program for ``run-mpi-tests.sh``

The programs are installed in a Docker volume that every node mounts
read-only at ``/opt/prte``. That is why a rebuild takes effect without
restarting the nodes.

Quick start
^^^^^^^^^^^

You need Docker with ``docker compose``, ``git``, the Autotools, and
network access for the first build.

.. code-block:: sh

   shell$ cd contrib/dockerswarm
   shell$ ./build.sh                # image, PMIx, PRRTE, test programs
   shell$ docker compose up -d      # start the ten nodes
   shell$ ./run-tests.sh linux      # run a suite
   shell$ docker compose down       # stop the nodes; the build is kept

After changing PMIx, run ``./build.sh`` again and then the suite. The build
is incremental.

.. warning:: ``build.sh`` runs ``make distclean`` in your source tree if
             the tree has been configured in place, because PMIx is then
             built outside it. Your changes are not touched, but you must
             run ``configure`` again before the next ``make check`` there.
             Save the options first with ``./config.status --config``, or
             use a separate ``git worktree`` for the harness.

Building
^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 32 68

   * - Command
     - What it does
   * - ``./build.sh`` or ``./build.sh linux``
     - Builds the image if there is none, then builds everything in a
       container and installs it in the volume
   * - ``./build.sh image``
     - Rebuilds only the image. Recreate the nodes afterwards with
       ``docker compose up -d --force-recreate``
   * - ``./build.sh macos``
     - Builds PMIx and PRRTE on a Mac, without Docker, under
       ``vpath-macos-*`` in the source tree

Set these in the environment to change what is built:

.. list-table::
   :header-rows: 1
   :widths: 24 76

   * - Variable
     - Meaning
   * - ``PRRTE_REF``
     - The PRRTE branch to build. The default is ``master``. The latest
       commit is fetched on each build
   * - ``PRRTE_REPO``
     - Where to get PRRTE: a URL, or the path of a clone on this host, to
       test with a branch that has not been pushed
   * - ``OMPI_SRC``
     - The path of an Open MPI source tree to build as well.
       ``run-mpi-tests.sh`` needs it. Run ``autogen.pl`` there first, but
       do not configure it in place
   * - ``PYTHON_BINDINGS``
     - ``no`` leaves out the Python bindings
   * - ``PMIX_SWARM``
     - A name for a second, separate swarm. The containers, volume, and
       network are named after it. Export it, so that ``build.sh``,
       ``docker compose``, and the suites all see it

Running a suite
^^^^^^^^^^^^^^^

Each script takes a mode:

* ``linux`` runs the suite in the containers. Build and start them first.
* ``macos`` runs what it can on a Mac, on one node, after ``./build.sh
  macos`` where the suite needs a launcher. It is a quick check, and does
  not replace the ``linux`` run.

``run-spawn-iof.sh`` has only the ``linux`` mode, and ``run-mpi-tests.sh``
runs only in the containers and takes no mode.

Each prints ``PASS``, ``FAIL``, or ``SKIP`` for each case and a summary,
and exits with a non-zero status if a case failed. Read the skips here too.
Run one suite at a time in a swarm: they clean the nodes between cases.
Several of them check first that the nodes were started from the current
image, and stop if they were not.

Which suite runs what
^^^^^^^^^^^^^^^^^^^^^

**Suites that need several nodes.** Their subject is what passes between
servers.

.. list-table::
   :header-rows: 1
   :widths: 27 73

   * - Script
     - Tests it runs
   * - ``run-tests.sh``
     - Group construction, by each method: ``group``,
       ``group_bootstrap``, ``group_dmodex``, ``group_lcl_cid``,
       ``asyncgroup``, ``multi_nspace_group``. A process lost during
       construct (``group_die``) and during connect (``connect_die``), and
       one that leaves a group (``group_leave``). The one to run first
   * - ``run-group-events.sh``
     - Groups formed by invitation: normal, non-blocking, with a handler
       that ends the event chain, with a leader that leaves itself out,
       with a member that does not answer, declines, or causes an abort.
       A member lost during destruct and construct, and a daemon lost during
       construct
   * - ``run-client-tests.sh``
     - The client API: ``client``, ``dmodex``, ``nodeinfo``, ``pub``,
       ``resolve``, ``dynamic``, ``spawn_reuse``, and direct modex with ten
       ranks on five nodes
   * - ``run-common-tests.sh``
     - Logging, job control, allocation, and monitoring of local, remote,
       and several nodes: ``log``, ``jctrl``, ``alloc``, ``monitor``,
       ``monitor_remote``, ``monitor_multi``. Output to files named by a
       pattern
   * - ``run-server-tests.sh``
     - The server's side of requests: ``dmodex``, ``dmdx_departed``,
       ``modex_twice``, ``group_dmodex``, ``dynamic``, ``xnspace_modex``,
       ``multi_nspace_group``, ``resolve``, ``simple_resolve``, ``pub``.
       Two jobs in a row on one DVM. The daemon under ``valgrind``
   * - ``run-tool-tests.sh``
     - A tool given a server on another node, which must be refused, and
       output sent to a tool from two other nodes. In ``macos`` mode,
       switching between two servers instead
   * - ``run-ptl-tests.sh``
     - The transport: messages between servers, message size limits,
       finding a server by namespace, refusing one on another node, losing
       a server, and a port range with none free
   * - ``run-topology.sh``
     - Whether each rank gets its server's topology and agrees with the
       others on locality, on two and four nodes, through shared memory and
       XML. That the shared file is removed
   * - ``run-spawn-iof.sh``
     - Where the output of a job spawned by a client goes. Six
       arrangements of the tool, the spawning process, and the new job on
       the nodes
   * - ``run-python.sh``
     - The Python unit suite and server test on Linux, then Python clients
       on two and four nodes: data exchange, topology, groups, data types,
       and non-blocking calls
   * - ``run-mpi-tests.sh``
     - Open MPI: that it uses the PMIx and PRRTE under test, ``hostname``,
       ``ring_c`` on four nodes, and an all-to-all exchange on eight, with
       the data collected by the fence and fetched on demand

**Suites that mix unit tests with a job.** They build PMIx again in
configurations that a developer's own tree seldom has, run the unit tests
for one area in each, and then run a job across nodes.

.. list-table::
   :header-rows: 1
   :widths: 27 73

   * - Script
     - Tests it runs
   * - ``run-bfrops-tests.sh``
     - The serialization unit tests, with components built in and as
       plugins. ``datatypes`` on 2, 4, and 8 nodes: a value of every type,
       checked by every rank
   * - ``run-gds-tests.sh``
     - A build of ``gds/shmem3``, which macOS cannot build, in two
       configurations, with the storage unit tests. Then data exchange on
       up to 8 nodes: collected and direct, with each datastore, with each
       scope, with keys changed and deleted, with two jobs at once, and
       with shared memory that cannot be mapped
   * - ``run-runtime-tests.sh``
     - The startup and thread unit tests in debug and optimized builds. CPU
       binding of the progress thread. Whether each rank on four nodes
       knows its own node

**Suites that do not need several nodes.** The containers give them Linux
and other configurations. The ten-node step only adds load.

.. list-table::
   :header-rows: 1
   :widths: 27 73

   * - Script
     - Tests it runs
   * - ``run-class-tests.sh``
     - ``test/unit/class`` in debug and optimized builds, and on all ten
       nodes at once
   * - ``run-mca-tests.sh``
     - ``test/unit/mca`` with components built in and as plugins. That the
       plugins load, and that malformed parameters are survived

To choose what to run, start with the suite for the code you changed and
add ``run-tests.sh``. Run ``run-client-tests.sh`` and
``run-gds-tests.sh`` too for anything that changes how data is stored or
sent.

Running something by hand
^^^^^^^^^^^^^^^^^^^^^^^^^

``node1`` is the head node. This runs an example on two nodes:

.. code-block:: sh

   shell$ docker exec -e PRTE_ALLOW_RUN_AS_ROOT=1 \
              -e PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1 pmix-node1 \
              bash -lc '. /opt/prte/env.sh;
                        prterun --host node1:2,node2:2 -np 4 \
                                --map-by node group'

To test data that crosses servers, put one rank on each node
(``--host node1:1,node2:1``). With two on a node, half of the requests are
answered locally, which can hide a failure in the rest.

When the build looks wrong
^^^^^^^^^^^^^^^^^^^^^^^^^^

* **An undefined symbol, or an option the launcher does not know**: the
  nodes may be older than the image. Recreate them with ``docker compose
  up -d --force-recreate``.
* **To build again from nothing**: ``docker compose down``, then ``docker
  volume rm pmix-build``, then ``./build.sh``.
* **The wrong swarm**: with ``PMIX_SWARM`` set for ``build.sh`` but not for
  ``docker compose``, the default swarm starts instead, without your
  build.


Running on a real cluster
-------------------------

Containers on one machine share a kernel, a file system, and a network that
never fails. A real cluster tests what they cannot: your interconnect, your
resource manager, your hardware, and more nodes.

The harness runs there too, reaching the nodes with ``ssh`` in place of
Docker. It is the same suites, and the same cases.

#. Build PMIx, then PRRTE with it, and install both where every node sees
   them at the same path:

   .. code-block:: sh

      shell$ ./configure --prefix=/shared/pmix ... && make -j 8 install
      shell$ cd /path/to/prrte
      shell$ ./configure --prefix=/shared/prrte --with-pmix=/shared/pmix \
                 --enable-prte-prefix-by-default ... && make -j 8 install

#. In the PMIx source tree, prepare and check the nodes:

   .. code-block:: sh

      shell$ cd contrib/dockerswarm
      shell$ ./cluster-setup.sh --prefix /shared/pmix --prrte /shared/prrte \
                 --nodes cn01,cn02,cn03,cn04

   Inside a Slurm, PBS, or LSF allocation, leave out ``--nodes``, and the
   nodes come from the allocation.

#. Export the settings that it prints, and run any suite in ``cluster``
   mode:

   .. code-block:: sh

      shell$ ./run-tests.sh cluster
      shell$ ./run-gds-tests.sh cluster

You need at least two nodes, with ``ssh`` between them that asks for no
password, and the nodes to yourself while a suite runs: between cases it
kills every PRRTE process of yours there. Eight nodes run everything. With
fewer, the cases that need more are skipped, and say so. The stages that
build PMIx in other configurations run only in containers.

**PRRTE's own multi-node suite runs on a cluster as well**, and is worth
running with the PMIx you are testing, since every daemon it starts is a PMIx
server. It has a ``cluster-setup.sh`` and a ``cluster`` mode of its own, in
``contrib/dockerswarm`` of the PRRTE source, with variables that start with
``PRTE_CLUSTER_`` in place of ``PMIX_CLUSTER_``.

To find out more:

* Section 23 of ``contrib/dockerswarm/README.md`` has every setting, what the
  nodes must have, and what does not run on a cluster.
* ``cluster-setup.sh --check-only`` checks the nodes and compiles nothing.
* The comment at the top of each ``run-*.sh`` script lists the modes it
  takes.
* ``docs/testing/cluster.rst`` in the PRRTE source is the full account of
  PRRTE's.


Before you commit and before you push
-------------------------------------

CI runs on shared machines, takes a long time, and runs only part of the
container harness. Find problems here first.

**Before each commit:**

* The library and tests build with no warnings. A git clone turns them into
  errors by default.
* The unit tests for the code you changed pass. See `The unit test
  groups`_.
* A bug fix has a test that fails without it.
* ``git status`` shows no generated file. Add new ones to ``.gitignore``.
* If you added an attribute, ``make update-dictionary`` has been run, and
  its result is in the commit.
* The commit message says why, and has a ``Signed-off-by:`` line (``git
  commit -s``). See :doc:`/contributing`.

**Before you push,** with everything committed:

#. The branch is up to date with the branch it is to be merged into.
#. ``make check`` passes in ``test``, in full. If the change touches
   connections, wire formats, or data types, it passes both with and
   without ``--enable-legacy-peers``.
#. **The full container sweep passes**: every suite, not only the one for
   the code you changed. A change in one part of the library often shows up
   in another, and only across nodes. See `The full sweep`_.
#. The documentation builds without warnings, if you changed it:
   ``make -C docs``, in a tree configured with Sphinx.
#. You have read the skips in all of these, and expected each one.

A change to documentation alone needs only the documentation build.

The full sweep
^^^^^^^^^^^^^^

This builds everything, Open MPI included, and runs each suite in turn:

.. code-block:: sh

   shell$ cd contrib/dockerswarm
   shell$ export OMPI_SRC=/path/to/ompi
   shell$ ./build.sh && docker compose up -d --force-recreate
   shell$ mkdir -p /tmp/sweep
   shell$ for t in run-*.sh; do
              ./$t linux > /tmp/sweep/$t.log 2>&1 && r=PASS || r=FAIL
              echo "$r $t"
          done
   shell$ grep -h SKIP /tmp/sweep/*.log

Run them one after another. To go faster, use a second swarm, with its own
``PMIX_SWARM``, for half of the suites.


What CI runs
------------

Each pull request runs these on GitHub:

.. list-table::
   :header-rows: 1
   :widths: 30 70

   * - Workflow
     - What it does
   * - ``builds.yaml``
     - ``make check`` on Ubuntu and macOS, in and out of the source tree,
       with and without legacy support and symbol visibility. Also with all
       components as plugins, with MUNGE, and under AddressSanitizer.
       ``make distcheck``
   * - ``multinode.yaml``
     - The container harness, with PRRTE ``master`` and Open MPI ``main``:
       ``run-tests.sh linux`` and ``run-mpi-tests.sh``. Pull requests to
       ``master`` that change more than documentation
   * - ``run-xversion.yml``
     - Clients and tools of releases from v2.1 on with this server, and
       this client with servers from v3.2 on. Also programs compiled
       against earlier releases, run with this library
   * - ``compat.yaml``
     - Compares the public headers with those of the base branch
       (``contrib/check_compat.py``)
   * - ``prrte.yaml``, ``group.yaml``, ``debugger.yaml``
     - Jobs, tools, groups, and debuggers on one node under PRRTE, and
       output files between two users
   * - ``python-bindings.yaml``
     - The Python tests, on each supported Python version
   * - ``pmix_mpi4py.yaml``
     - The ``mpi4py`` test suite with Open MPI, on one node
   * - ``main.yml``
     - A build, source package, and tests in NVIDIA's (Mellanox) container

**CI runs only two of the harness's suites.** The others run only when you
run them, which is why the full sweep is on the checklist above.


Adding a test
-------------

* Prefer a test that ``make check`` runs. If the behavior needs more than
  one server, add a case to the harness suite for that area.
* Add to an existing test if one covers the subject. For a new C program,
  add it to ``check_PROGRAMS`` and ``TESTS`` in the directory's
  ``Makefile.am``, and add the program to ``.gitignore``.
* Say at the top what the test protects.
* Exit with 0 for a pass, 77 for a skip, and anything else for a failure.
  Say why when a case is skipped.
* Check that the test fails without your change.
* Do not change a test to accept wrong behavior. When one fails, assume
  the library is wrong until you have shown otherwise.
