Applications and Libraries on PMIx v7
=====================================

For developers of applications, libraries, and programming models -
MPI implementations, for example - that call ``PMIx_Init``.


Binary and source compatibility
-------------------------------

**A program built against any PMIx v4 or v5 release runs against v7
without being rebuilt**, and builds against v7 unchanged. Point the program's
library path at the v7 installation, or install v7 in place of the
earlier library. The program then uses the v7 library and is a v7
client to the server: PMIx does not need ``--enable-legacy-peers``
for it. See :ref:`label-transition-v7-no-rebuild` and
:ref:`label-version-numbers`.

That includes programs built against v4.0 through v4.1.2. Those
releases' macros - ``PMIX_INFO_LOAD``, ``PMIX_VALUE_LOAD``,
``PMIX_ARGV_SPLIT``, and others - call library functions
(``pmix_value_load``, ``pmix_argv_split``, ...) that v4.1.3 stopped
exporting, so such a program could not start with v4.1.3, v4.2, or
v5.0. v7 exports them again.

There are three exceptions.

**The provisional resource-usage structures do nothing.** In v5.0,
``pmix_proc_stats_t``, ``pmix_node_stats_t``, ``pmix_disk_stats_t``,
``pmix_net_stats_t``, their ``PMIx_*_stats_*`` functions, and their
macros were provisional, in the PMIx Standard's sense: open to change
until the Standard's committee decided. The committee chose arrays of
attributes instead, and v7 implements that final definition. The v5.0
definitions remain, in ``pmix_deprecated.h``, so a program that uses
them still runs, and still builds unless it reaches them through the
``pstats``, ``ndstats``, ``dkstats``, or ``netstats`` member of a
``pmix_value_t`` - the union no longer has those. Each
``PMIx_*_stats_create`` returns ``NULL`` and the other functions do
nothing.
No earlier API returned them, so only a program that built them itself
is affected. For resource usage, call ``PMIx_Process_monitor`` with
``PMIX_MONITOR_PROC_RESOURCE_USAGE`` (or the ``NODE``, ``DISK``, or
``NET`` form); the results are arrays of attributes, such as
``PMIX_PROC_RSS``.

**Three attribute strings changed, to fix a bug.** In v4 and v5.0,
three attributes had the same string as another attribute, so the two could
not be told apart. Each now has its own string:

* ``PMIX_FABRIC_COORDINATES`` (shared with
  ``PMIX_FABRIC_DEVICE_COORDINATES``; v7 uses the Standard's string);
* ``PMIX_JOB_CTRL_CHECKPOINT_TIMEOUT`` (shared with
  ``PMIX_JOB_CTRL_CHECKPOINT_SIGNAL``);
* ``PMIX_QUERY_SUPPORTED_QUALIFIERS`` (shared with
  ``PMIX_QUERY_QUALIFIERS``).

A program built against v4 or v5.0 that uses one of the three still
sends the old string, which v7 reads as the other attribute of the
pair. Rebuild it to use the new one.

**v4.0.0's debugger-release event.** In v4.0.0 alone,
``PMIX_DEBUGGER_RELEASE`` had a value it shared with
``PMIX_FABRIC_UPDATE_ENDPOINTS``. A program built against v4.0.0 that
waits for a debugger to release it does not see the event v7 raises.
Rebuild it.

* **Newly deprecated**, still present: ``PMIX_CRYPTO_KEY``,
  ``PMIX_COMPRESSED_STRING``, ``PMIX_REGEX``,
  ``PMIX_QUERY_PARTIAL_SUCCESS``, ``PMIX_GROUP_CONTEXT_ID_ASSIGNED``,
  ``PMIx_generate_regex``, and ``PMIx_generate_ppn``.
* **Capability flags** (``PMIX_CAP_*`` in ``pmix_version.h``) say at
  build time which features the library has. Test for a flag rather
  than a version number.


Initialization
--------------

**Failures are more precise.**

* ``PMIX_ERR_UNREACH`` now means only that no server was described to the
  process, and none was found. PMIx is initialized, and can be used
  without a server; whether to go on as a singleton is the caller's
  choice.
* A server that was described but cannot be reached gives
  ``PMIX_ERR_COMM_FAILURE``, and PMIx is not initialized. PMIx v5.0
  returned ``PMIX_ERR_UNREACH`` for this too.
* New codes: ``PMIX_ERR_EXISTS`` (the rank is already connected),
  ``PMIX_ERR_OUTDATED`` (the server is older than v3.2),
  ``PMIX_ERR_LOCAL_URI_REQUIRED`` (the process was given a TCP address
  for a v7 server), and ``PMIX_ERR_INVALID_CRED`` (the namespace, rank,
  or connection token does not match what the host registered).

**The identity variables leave the environment at init.**
``PMIX_NAMESPACE``, ``PMIX_RANK``, the server's address, the connection
token, and the others that describe the process to PMIx are removed
from the environment by ``PMIx_Init``.

* For the namespace and rank, use the ones ``PMIx_Init`` returns in its
  first argument. Later, ``PMIx_Get`` of ``PMIX_PROCID`` with a ``NULL``
  ``proc`` returns both. (Asking for ``PMIX_RANK`` of your own namespace
  and rank does not work: see :ref:`PMIx_Get(3) <man3-PMIx_Get>`.)
* If you need any of the others, read them before ``PMIx_Init``.
* Copies a language runtime made earlier - Python's ``os.environ``,
  say - are not changed, except by PMIx's own bindings.

**One connection per rank.**

* A process started after ``PMIx_Init`` does not inherit the identity,
  so if it calls ``PMIx_Init`` it is a singleton.
* A process started before ``PMIx_Init`` that also calls it, as the
  same rank, is refused.
* A process that ``exec``\ s loses its connection. The new program is a
  new process to the server.

A library that forks helper processes and expects them to share the
parent's PMIx identity needs to change: have the parent do the PMIx
work, or have the host start the helpers.


Running under a server of a different release
---------------------------------------------

* **A v7 library connects to servers from v3.2 on only when it was
  configured** ``--enable-legacy-servers``. That is what lets a newer
  container run on an older system. Without it - the default - the
  library refuses an earlier server and ``PMIx_Init`` fails.
* **A PMIx library older than the server** - the PMIx inside a
  container image built with PMIx v5, say - needs a server that takes
  legacy clients. This is about the library the process loads, not the
  one it was built against: a program built against v5 that loads the
  v7 library needs nothing.
  Otherwise ``PMIx_Init`` returns an error in every process -
  ``PMIX_ERR_UNREACH``, for PMIx v4.x through v6.x - and your library
  decides what to do. One that takes it to mean "singleton", as Open MPI
  does, runs each process of the job alone. Sites choose whether to take
  such clients; see :doc:`admins`.
* **Open MPI singletons that spawn.** A singleton that calls
  ``MPI_Comm_spawn`` starts a ``prte`` and reads its address from a
  pipe. A v7 ``prte`` that takes legacy clients writes two addresses
  there, TCP first, and Open MPI built against PMIx v7 must take the
  second. That needs an Open MPI release with the change.

.. DRAFT: name the Open MPI release once open-mpi/ompi#14754 merges.


Data access
-----------

* **Another job's data, output, or control** follows that job's access
  list. A process of a user the list does not admit gets
  ``PMIX_ERR_NO_PERMISSIONS``.
* ``PMIx_Put`` **silently drops reserved** ``pmix`` **keys.** It
  returns ``PMIX_SUCCESS``, but the value is not stored. Set
  ``pmix_client_base_verbose`` to ``1`` or higher to be told. A server
  drops one that arrives in a commit, from a client of an earlier
  release, and stores the rest.
* **Shared-memory job data** (``gds/shmem3``, which replaces
  ``shmem2``) is read-only. A process its server does not hand it to
  fetches from the server instead. A client of an earlier release falls
  back to the hash store.
* ``PMIx_Get`` **on the caller's thread** with ``shmem3`` is now the
  default.
* ``PMIx_Get`` **qualified by** ``PMIX_SESSION_ID`` answers about the
  session named.
* ``PMIx_Data_unpack`` **requires the count that was packed.** Its
  ``max_num_values`` argument must equal the ``num_vals`` given to the
  matching ``PMIx_Data_pack``. If the buffer holds fewer values, or
  none, nothing is unpacked, ``*max_num_values`` is set to zero, and
  ``PMIX_ERR_UNPACK_FAILURE`` is returned. Earlier releases unpacked
  what was there and reported success with the count lowered. Values
  packed one call at a time must be unpacked one call at a time. See
  :ref:`PMIx_Data_unpack(3) <man3-PMIx_Data_unpack>`.
* ``PMIx_Query_info`` **qualifies the answers to a repeated key.** When
  several queries of one call ask for the same key with different
  qualifiers, the answer to each query that has any is now a
  ``PMIX_QUALIFIED_VALUE`` holding the key and its value and then the
  qualifiers of its query. Earlier releases returned them all under the
  key, with nothing to tell them apart. All other answers are returned as
  they were. See :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info-results>`.
* ``PMIx_Query_info`` **returns what it found in more cases.** A call that
  asks for ``PMIX_QUERY_AVAIL_SERVERS`` and other keys is answered for all
  of them, where earlier releases returned the servers alone. When the
  server reports an error, or is lost, and some keys were answered without
  it, the status is ``PMIX_ERR_PARTIAL_SUCCESS``.


Callbacks and threads
---------------------

A blocking PMIx call made from a PMIx callback or event handler
returns ``PMIX_ERR_WOULD_BLOCK`` instead of hanging. Use the
non-blocking form there, or hand the work to another thread.


Groups and events
-----------------

* **A group ID** must be unique while the group exists, non-empty, and
  may not be a job's namespace (``PMIX_ERR_EXISTS``).
* **A process that is not a participant** in a collective or group
  operation gets ``PMIX_ERR_NOT_A_MEMBER``. The server checks this too,
  so clients of earlier releases see it.
* **Events a process raises** reach the host with its verified
  identity. An event at ``PMIX_RANGE_NAMESPACE`` with no targets goes
  only to the source's own job; more than one
  ``PMIX_EVENT_CUSTOM_RANGE`` is refused.
* **An add-members group construct** must name the same leaders in
  every leader's call on a server. Any other construct of its ID while
  it is being built - another list of leaders, the collective method, a
  bootstrap call - gets ``PMIX_ERR_EXISTS``. A collective-method call
  there used to get ``PMIX_ERR_BAD_PARAM``.
* **A monitor's alert** (``PMIx_Process_monitor``) goes only to the
  process that asked for the monitor unless the request names a
  ``PMIX_RANGE``. It used to go to the rest of that process's job
  (``PMIX_RANGE_NAMESPACE``) and never to the process itself. A process
  that relied on another rank seeing the alert must now ask for
  ``PMIX_RANGE_NAMESPACE``. Either way the alert is treated as the
  requester's own event, and is kept for it until it registers a
  handler.
* **A rank that dies or is deregistered** leaves its job's whole-job
  collectives, so the survivors' next ``PMIx_Fence`` completes. A rank
  the host restarts is counted back in.


Spawning
--------

* **When the host provides no spawn**, PMIx starts the processes
  itself only for a requester of the server's own user.
* **GPU visibility is set for you.** New in v7: when a process is
  mapped to GPUs, PMIx sets ``CUDA_VISIBLE_DEVICES``,
  ``ROCR_VISIBLE_DEVICES``, or ``ZE_AFFINITY_MASK`` in its environment
  at launch, naming those devices. A value already set is replaced. A
  process not mapped to a GPU is left alone. An NVIDIA GPU is named by the
  ``GPU-<uuid>`` hwloc's NVML backend records or, where hwloc was built
  without NVML, by the same identity read from the NVIDIA driver's
  ``/proc/driver/nvidia/gpus/<bus id>/information``.
* **NIC selection is set for you too.** When a process is mapped to
  network devices, PMIx names them to the libraries that use them, each in
  the form that library matches, and only for the fabrics whose devices
  the process was given: ``NCCL_IB_HCA`` and ``UCX_NET_DEVICES`` for
  InfiniBand and RoCE adapters (NVIDIA, Broadcom, and Intel's in RoCE
  mode), with ``FI_VERBS_DEVICE_NAME`` as well unless that name would also
  match another device on the node; ``FI_EFA_IFACE`` for EFA;
  ``FI_CXI_DEVICE_NAME`` for Slingshot; and ``FI_OPX_HFI_SELECT`` for a
  single Omni-Path adapter (OPA100, CN5000 and later), for libfabric's OPX
  provider. A value already set is replaced. A variable is left unset
  where the device cannot be named exactly in it, rather than written with
  a name that would select a different device. A device is named by the
  name these libraries accept even when the process was mapped against
  another name for it - an adapter's network interface (``ib0``,
  ``hsn0``) rather than its RDMA device.
* **OPX gets a job key.** On an Omni-Path node, a launch that asks PMIx
  for security keys also sets ``FI_OPX_UUID``, the key libfabric's OPX
  provider uses for its shared-memory segments and hardware contexts.
  A job and the jobs it spawns share one key, so they reach each other
  through shared memory; jobs launched separately get different keys,
  even when they later connect, since OPX reads its key only when it
  opens its device. Give such jobs the same ``FI_OPX_UUID`` to share
  memory between them: a value already in the process's environment is
  kept.
