PMIx v7.x series
================

This file contains all the NEWS updates for the PMIx v7.x
series, in reverse chronological order.

7.0.0 -- TBD
------------
.. important:: This is the first release in the v7 family. As with the
               v6 series, releases are intended to be infrequent
               "reference tags" that mark the completion of some
               significant body of work rather than a regular cadence.

               For this release, that work is fivefold: completion of
               the Group family of APIs with the invite/join construction
               mode (see the
               :ref:`Group Construction <group-construction-label>`
               section of the documentation); a substantial reduction in
               the amount of data PMIx moves during startup, aided by a
               new shared-memory datastore (``gds/shmem3``); a connection
               model in which every client and tool reaches a server on
               its own host over a local socket, where the kernel names
               both ends of the connection; an access model in which
               every job records its owner and the server holding its
               data decides, request by request, who may see it; and a
               systematic review of every subtree under ``src`` that
               closed a long list of crashes, leaks, and use-after-free
               defects.

               Sites, host environments, and tool writers moving from
               an earlier release should read
               :ref:`Moving to PMIx v7 <label-transition-v7>`, which
               describes what changed for each role, and the
               :ref:`settings matrix <label-settings-matrix>`, which
               sets the configure options, MCA parameters, and server
               attributes that a server's behavior depends on against
               one another.

               Proper execution of the group construction modes, and of
               the session and allocation support described below,
               requires that the host provide the necessary backend
               support. Please check with your host provider to ensure it
               is available, or feel free to use the PMIx Reference
               RunTime Environment
               (`PRRTE <https://github.com/openpmix/prrte/releases>`_).

Highlights
^^^^^^^^^^

.. rst-class:: open

* **Group construction by invitation now works end to end,** including
  endpoint exchange, context-id assignment, and invitations that name a
  whole namespace. ``PMIX_CAP_GROUP_JOIN_COMPLETES``,
  ``PMIX_CAP_GROUP_INVITE_CTXID``.

* **Startup moves far less data.** ``PMIx_Commit`` and the collecting
  fence send only what changed since the last commit rather than the
  entire store, and a get for a process of another job no longer
  resends that job's job-level data when the requester already holds
  it. A value posted at ``PMIX_GLOBAL`` scope is sent once rather than
  twice, and a server holds one copy of what its clients post rather
  than one for each use. The wire format is unchanged.

* **New shared-memory datastore.** ``gds/shmem3`` replaces
  ``gds/shmem2``, with lock-free reads and the ability to update the
  data of a running job. Its segments are no longer files: the server
  writes each in memory, seals it against any further change, and hands
  a read-only descriptor to the clients that may read it. Each user's
  jobs in a session share a copy of the session's data that only that
  user can read. A segment is published at the size of what it holds and
  rebuilt when it outgrows its estimate, up to
  ``gds_shmem3_max_segment_size`` (0, the node's memory), and a job that
  fences repeatedly keeps at most ``gds_shmem3_max_generations`` (4)
  segments of posted data. It is built where the system can create and
  seal such memory; elsewhere ``gds/hash`` is used.

* **Access control by user and group.** Every job records its owner --
  named by the host, or the user its clients run as -- together with an
  optional list of others who may read it. The server holding a job's
  data decides who may have it, answering ``PMIX_ERR_NO_PERMISSIONS``
  otherwise, and a job's output files belong to its owner.
  ``PMIX_ACCESS_PERMISSIONS``, ``PMIX_ACCESS_USERIDS``,
  and ``PMIX_ACCESS_GRPIDS`` -- until now accepted only for published
  data -- name who else may read a job when they are given in the
  job-level info of ``PMIx_Spawn`` or
  ``PMIx_server_register_nspace``. A process's groups are those the
  kernel reports for its connection, or those the host gives with the
  new ``PMIX_USER_GRPIDS``. The same rule decides who is sent an event
  a process raises, and who is told that a key was deleted. A session
  has an owner and an access list too, given to
  ``PMIx_server_register_session``, which a get naming the session is
  checked against. ``PMIX_CAP_ACCESS_CHECK``,
  ``PMIX_CAP_SESSION_ACCESS``.

* **Up-calls name the requester.** Every call a server makes on a
  peer's behalf now says who asked. ``PMIX_USERID`` and ``PMIX_GRPID``
  are those of the process that made the request, as its connection
  established them, with ``PMIX_REQUESTOR`` where the up-call's
  signature cannot carry it and ``PMIX_REQUESTOR_PID`` where the
  kernel reports the peer's pid. The server that process connected to
  stamps them, and a server the request is relayed to passes them on
  unchanged when the relaying process runs as root or as the server's
  own user. A requester asks to have work charged to a group with
  ``PMIX_REQUESTED_GRPID``. ``PMIX_IDENTITY_FROM_KERNEL`` tells the
  host whether the kernel reported a connecting process's user and
  group. A spawn up-call says whether a tool or a client asked.
  ``PMIx_server_dmodex_request2`` takes an info array, and the new
  ``abort2`` up-call carries the requester's identity, which ``abort``
  cannot. ``PMIX_CAP_REQUESTER_ID``, ``PMIX_CAP_DMODEX_REQUEST2``,
  ``PMIX_CAP_RELAYED_ID``, ``PMIX_CAP_ABORT2``.

* **Clients and tools connect over a local socket.** Every server
  listens on an owner-only ``AF_UNIX`` socket, where the kernel reports
  the pid, uid, gid, and groups of each peer, and takes connections
  from its own host only; TCP remains solely for clients, tools, and
  servers of earlier releases (see below). A connecting process offers
  its security, wire-format, and datastore components and the server
  chooses among them; the process then presents a credential and, for
  a client, the connection token ``PMIx_server_setup_fork`` hands its
  rank, which is bound to the first process that presents it. A rank
  has one connection at a time, the host's decision on a connection
  has a deadline, and a client or tool checks who runs the server it
  reached. ``PMIX_CAP_LOCAL_SOCKET``.

* **Servers are found in directories only their user writes.** A
  server's rendezvous files go in ``<system tmpdir>/pmix-user.<uid>``,
  or ``$XDG_RUNTIME_DIR/pmix`` when that directory cannot be used, and a
  root system server, scheduler, or system controller writes to
  ``/run/pmix``. The files are a tree by host, then by session, pid, and
  namespace, so a long namespace on a long-named host no longer makes a
  name the file system refuses. A server holds a lock on each file while
  it runs, so a search passes over the file of a server that is gone,
  and a tool takes a file only of the user who wrote it. A session-level
  server is named by ``PMIX_SESSION_RNDZ_ID`` or its
  ``PMIX_SESSION_ID``, so servers of different sessions can share a
  node, and one that shares its node with another server of its
  namespace leaves the shared names to it with
  ``PMIX_SERVER_RNDZ_DEFER``. Before it starts, a server checks that no
  other user can change its tmpdirs or, when it runs as root, the path
  of its report file (``ptl_base_tmpdir_check``).
  ``PMIX_CAP_RNDZ_DEFER``.

* **A tool can name the users whose server it takes.**
  ``PMIX_SERVER_UID``, one uid or a comma-delimited list of them, given
  to ``PMIx_tool_init``, ``PMIx_tool_attach_to_server``, or
  ``PMIx_tool_set_server``, lists the only users the server may run as.
  ``PMIX_CAP_SERVER_UID``, ``PMIX_CAP_SERVER_UID_LIST``.

* **Data can be deleted.** New ``PMIX_DEL_*`` scopes on ``PMIx_Put``
  remove a key, including from clients that cached it.
  ``PMIX_CAP_DATA_DELETE``.

* **Process sets can be deleted.** ``PMIX_JOB_CTRL_DELETE_PSET`` has
  ``PMIx_Job_control`` delete a process set, and ``pctrl`` takes
  ``--delete-pset``. A process that asks for ``PMIX_PSET_NAMES`` again
  is told of sets defined or deleted since. The processes of a job that
  ends leave the sets they were in.

* **Sessions are first class.** ``PMIx_server_register_session`` and
  ``PMIx_server_deregister_session`` describe a session independently of
  its jobs. ``PMIX_CAP_SESSION_REGISTRATION``.

* **Stdin flow control.** ``PMIx_server_IOF_flow_control`` lets a host
  suspend and resume its stdin source, including across chained
  launchers. ``PMIX_CAP_IOF_FLOW_CONTROL``.

* **Expanded allocation support** through new ``PMIX_ALLOC_*``
  attributes; ``palloc`` can target an existing allocation, and a spawn
  can carry the allocation request it needs. ``PMIX_ALLOC_UID`` and
  ``PMIX_ALLOC_GID`` name the user and group an allocation or session
  belongs to, which ``PMIX_USERID`` and ``PMIX_GRPID`` cannot, since
  they name the caller -- a scheduler or host acting for that user.
  ``PMIX_ALLOC_GRANT_TIME`` gives the time the scheduler granted an
  allocation that the host answered before the grant, so the time a
  request spent queued can be told from the time the DVM took to grow.
  ``PMIX_ALLOC_SUBMIT_TIME`` gives the time the host received the
  request, on the same clock, so the two differ by the time the request
  waited.

* **A spawn can carry resource limits.** ``PMIX_SPAWN_RLIMITS`` lists
  the limits the requester wants its job to run under. A host applies
  none higher than its own.

* **Allocations can shrink as well as grow.** ``PMIX_ALLOC_TIME`` is a
  duration: the limit with ``PMIX_ALLOC_NEW``, added to the time left
  with ``PMIX_ALLOC_EXTEND``, and taken off it with
  ``PMIX_ALLOC_RELEASE``. The new ``PMIX_ALLOC_TIME_LIMIT`` sets the
  limit an existing allocation has from now on, longer or shorter. A
  query for ``PMIX_QUERY_DEFAULT_ALLOC_TIME`` returns the limit a new
  allocation is given when its request names no time. A scheduler
  directs a runtime to release resources from a session, or to shorten
  or set its limit, with the new ``PMIX_SESSION_REDUCE``, the
  counterpart of ``PMIX_SESSION_EXTEND``, and a runtime tells the
  scheduler that resources a session gave up have been recovered, while
  the session goes on, with the new ``PMIX_SESSION_RETURNED``.

* **Resources below the whole node.** A scheduler that allocates parts
  of nodes learns from ``PMIX_QUERY_ALLOCATION`` which processing units
  of each node the host can use (``PMIX_AVAIL_CPUSET``), how a node's
  topology differs from the one it shares with nodes of the same
  hardware (``PMIX_TOPOLOGY_DIFF``), and each topology with the index
  its nodes refer to it by (``PMIX_TOPOLOGY_INFO``). A grant says what
  it gave on each node with ``PMIX_ALLOC_NODE_RESOURCES``, holding
  ``PMIX_ALLOC_CPUSET`` and ``PMIX_ALLOC_DEVICES``, in the answer to an
  allocation request and in ``PMIX_SESSION_RESOURCES``; a node granted
  whole carries neither. A resource block can count packages and NUMA
  domains (``PMIX_DEVTYPE_PACKAGE``, ``PMIX_DEVTYPE_NUMA``), and
  ``PMIX_QUERY_MIN_ALLOC_UNIT`` is documented to answer in
  ``pmix_resource_unit_t``, the form ``PMIX_ALLOC_MAU`` is given in.
  ``PMIX_CAP_NODE_RESOURCES``.

* **New compression components.** ``zstd`` (preferred when available,
  roughly 6x faster than zlib) and ``lz4``. All nodes in a job must use
  the same component.

* **GPU discovery repaired.** ``pgpu/amd`` and ``pgpu/nvd`` activate on
  the right nodes, including nodes whose AMD GPUs report themselves as
  processing accelerators, and Intel GPUs get a correct
  ``ZE_AFFINITY_MASK``. ``ROCR_VISIBLE_DEVICES`` names each AMD GPU as
  ``GPU-`` and its 16-digit unique id, the form ROCm reads; it is left
  unset for a partitioned GPU. A 3D-controller GPU that hwloc reports
  with no OS device is counted as a GPU and named by its PCI bus id.
  Where any of a process's GPUs cannot be named to its runtime, the
  visible-devices variable is not set, so the process sees every GPU
  rather than having one it was given hidden. An NVIDIA GPU is named to
  CUDA even where hwloc was built without NVML, from the identity the
  NVIDIA driver publishes for it; a host that discovers the topology
  itself records that identity with
  ``pmix_hwloc_add_driver_identities()``. ``PMIX_CAP_DEVICE_ENUM``,
  ``PMIX_CAP_DRIVER_IDENTITIES``.

* **NICs are named to the libraries that use them.** A process mapped
  against network devices is told which through the variable its fabric
  library reads: ``NCCL_IB_HCA``, ``UCX_NET_DEVICES``, and
  ``FI_VERBS_DEVICE_NAME`` for InfiniBand and RoCE adapters from NVIDIA,
  Broadcom, and Intel (iWARP excluded); ``FI_EFA_IFACE`` for Amazon EFA
  (new ``pnet/efa``); ``FI_CXI_DEVICE_NAME`` for HPE Slingshot (new
  ``pnet/cxi``, which prefers the ``cxiN`` device and finds it in sysfs
  under an hwloc older than 2.14); and ``FI_OPX_HFI_SELECT`` for a single
  Omni-Path adapter, for libfabric's OPX provider, on OPA100 and on
  CN5000, whose HFIs ``pnet/opa`` now recognizes. A value already set is
  replaced, and a variable that cannot name the assigned devices
  exactly, as the library will read it, is left unset rather than
  written to select another device. A device is named as these
  libraries accept it even when the host mapped the process against
  another name for it, such as its network interface (``ib0``,
  ``hsn0``).

* **OPX gets a job key.** A launch that asks for security keys on an
  Omni-Path node also sets ``FI_OPX_UUID``, the key OPX uses for its
  shared-memory segments and hardware contexts. A job and the jobs it
  spawns share one key, and a key already in the process's environment
  is kept. ``FI_OPX_*`` variables are now forwarded by default.

* **A loaded topology survives its caller.** The structure
  ``PMIx_Load_topology`` fills in refers to the library's own topology.
  A caller that destructs it -- as ``MPI_Finalize`` does in older MPICH
  builds -- now only clears it, before or after ``PMIx_Finalize``, where
  the library's topology was destroyed a second time. A process that
  finalizes and initializes again loads its topology afresh rather than
  being handed none.

* **Distances can be measured from a device.**
  ``PMIX_DEVICE_DIST_ORIGIN`` answers questions such as which NICs are
  nearest a given GPU, and distances now account for the PCIe tree.
  ``PMIX_DEVICE_ID`` and ``PMIX_DEVICE_DIST_ORIGIN`` take a
  ``pmix_device_t``, or an array of them -- the form ``PMIx_Get``
  returns a process's own ``PMIX_DEVICE_ID`` in -- as well as a string.
  A device named by its PCI bus id is matched by value, so the
  eight-digit domain ``nvidia-smi`` prints names it as well as the
  four-digit one ``lspci`` prints, and a network interface is also
  named by its hardware address. A ``PMIX_DEVICE_TYPE`` of any type but
  ``PMIX_DEVTYPE`` or ``PMIX_UINT64`` is refused with
  ``PMIX_ERR_BAD_PARAM``. ``PMIx_Compute_distances(3)`` describes each
  way of naming a device. ``PMIX_CAP_DEVICE_DIST_ORIGIN``,
  ``PMIX_CAP_DEVICE_ID_STRUCT``, ``PMIX_CAP_DEVICE_ID_MAC``.

* **Connections no longer stall a process.** A silent or unresponsive
  peer can no longer hang a server, client, or tool, and intermittent
  connection failures under spawn-heavy workloads have been fixed. A
  connect to a busy server is retried within the connect's bound, and a
  ``PMIX_TIMEOUT`` given to ``PMIx_Init`` or ``PMIx_tool_init`` bounds
  the whole of it, the job data included, ending in
  ``PMIX_ERR_TIMEOUT``.

* **One user's work no longer holds up a server.** The files a server
  opens, writes, and removes for a user, and the resource usage it
  samples for one, are handled on threads of that user's own, so a slow
  filesystem or a large node delays only that user. ``runas_timeout``
  bounds how long a deregistration or a finalize waits for them. Lookups
  that grew with the square of a request's length no longer do.

* **Collectives account for departed ranks.** A rank the host
  deregisters, or whose connection is lost, leaves every collective of
  its job exactly once, whichever happens first, and a rank that
  returns is counted back in. A rank that calls more than once, or is
  named twice in a participant list, is counted once.
  ``PMIX_CAP_DEREG_DEPARTS``.

* **The host learns who took part in a collective.** Every fence,
  connect, disconnect, and group up-call carries
  ``PMIX_LOCAL_PARTICIPANTS``, naming the local processes that called,
  and a host names the members that never took part with the new
  ``PMIX_COLLECTIVE_NONPARTICIPANTS``, which reaches each caller in the
  results of ``PMIx_Group_construct`` -- now returned on a failure that
  carries the list as well as on success. A collective whose local
  ``PMIX_TIMEOUT`` fires is handed to the host as it stands, with
  ``PMIX_ERR_TIMEOUT`` as its local status, rather than failed where the
  host never hears of it, and the new ``PMIx_server_collective_expire``
  lets a host hand up every server's collective at its own deadline.
  ``PMIX_CAP_COLLECTIVE_EXPIRE``.

* **A group ID belongs to one group.** A group ID is held by one group
  until it is destructed, and may not name a job the server knows.
  Every caller of a construct or destruct must be a participant and
  name the same participants -- a bootstrap or add-members leader
  included, which must name itself -- and a destruct runs over the
  recorded membership. An invitation is aborted when its leader
  departs, and a get by group rank is answered only for a member of the
  group. The leaders of an add-members construct must each name the same
  leaders, and what the local callers of a construct give is combined
  into one list for the host. An operation that names a job that has
  ended goes to the host rather than waiting for that job to be
  registered, and ``PMIx_Group_invite`` and ``PMIx_Group_join`` return
  the server's error when it refuses them.
  ``PMIX_CAP_GROUP_LEADER_NAMED``.

* **Surviving group members are told of a lost one.** Each surviving
  member that registered for ``PMIX_GROUP_MEMBER_FAILED`` receives it,
  whatever node it is on, when a member is lost before it calls a
  construct given ``PMIX_GROUP_FT_COLLECTIVE``, or before it calls the
  destruct of a group constructed with
  ``PMIX_GROUP_NOTIFY_TERMINATION``. The host's ``notify_event`` carries
  the event to other nodes.

* **Output files are written once, where the output is sent.** The files
  a tool names for a job's output are written by that tool, on its node.
  Earlier releases also wrote them on the nodes the processes ran on. A
  job spawned by a process of that job has files too: names made for
  each process carry the new job's namespace, and a name that comes out
  the same for both is one file that both write to. Processes given one
  name through ``PMIX_IOF_FILE_PATTERN`` share it, where each used to
  empty it, and ``%h`` in a pattern is the host the process runs on. A
  writer keeps no more than half its descriptor limit open, and a last
  line without a newline is no longer lost.

* **Output files belong to the job's owner.** A server that writes a
  job's files and is not the job's owner does so in a child running as
  the owner, with the groups the host registered for it. A server that
  cannot act as the owner leaves the files to a launcher that names
  itself with ``PMIX_IOF_FILE_WRITER``, or else tells the job once that
  its files are not written. A tool does not write files a job of
  another user names: the spawn is refused where the server can tell,
  and otherwise that output is not sent to the tool, and the job gets a
  ``PMIX_ERR_IOF_FAILURE`` event and keeps running.

* **Log output can be addressed.** The new ``PMIX_LOG_TARGET`` directive
  names the only processes a server's log output is for, so a message
  about one tool's request -- such as a hostfile that would not parse --
  goes to that tool alone instead of to every tool connected, and is not
  cached for tools that connect later.

* **Spawned jobs' output follows the parent's.** A spawned job's output
  now arrives formatted as its parent's (``PMIX_IOF_JOB_DIRECTIVES``),
  and the ``PMIX_FWD_*`` channels a spawn names are honored on every
  server.

* **Self-started tools keep namespaces of their own.** The namespace a
  tool names for itself is never merged into a job the host registers;
  a host registration of that name takes it back, and the namespace is
  released when its last tool leaves. A tool that names itself keeps
  that name when its optional connection (``PMIX_TOOL_CONNECT_OPTIONAL``)
  finds no server. ``PMIX_CAP_TOOL_NSPACE_RELEASE``.

* **Registering a rank again updates it,** and returns the new success
  status ``PMIX_UPDATED``.

* **A running job can grow and shrink.** A host marks a registration
  of a namespace it already registered as an update with the new
  ``PMIX_NSPACE_UPDATE``, and an update's ``nlocalprocs`` is the
  namespace's count of processes on the node once the update is carried
  out. A rank registered past that count raises it. A collective
  counted before a rank was added does not wait for it, and slots an
  update drops are taken out of the collectives that counted them. The
  node and process maps, and the node, app, and process arrays, in an
  update are applied: the values derived from them -- such as
  ``PMIX_LOCAL_PEERS``, ``PMIX_LOCAL_RANK``, and ``PMIX_NODE_LIST`` --
  are revised and what changed is sent to the running clients, and a
  client that connects later is given the job's data as it then stands.
  The ranks left after a shrink need not be contiguous: a job's data
  reaches every rank it holds, and its wildcard rank names the ranks
  the maps place rather than 0 through its size. Session values in an
  update, at the top level or in a job or session array, revise the
  job's session. ``PMIx_server_register_nspace(3)`` describes how a
  host changes the size of a running job; nothing yet tells a running
  process that its job has changed. ``PMIX_CAP_NSPACE_UPDATE``.

* **New regex interface.** ``PMIx_generate_regex2`` and
  ``PMIx_parse_regex2`` work on a structured ``pmix_regex2_t``; the
  ``preg/native`` component has been removed. ``PMIX_CAP_REGEX2``.

* **New wire format.** ``bfrops/v70`` carries this release's data
  types, and ``bfrops/v61`` again carries exactly the set v6.1.0
  shipped.

* **No more hangs from event handlers.** Blocking APIs called from the
  progress thread now return ``PMIX_ERR_WOULD_BLOCK``.

* **Concurrent gets are answered separately.** A ``PMIx_Get`` shares an
  outstanding request to the server only when it asks for the same key
  of the same process with no directives, so a get for a key a peer
  never posted no longer fails the other gets for that peer.

* **Gets find what the host registered.** A session, node, or app key
  given inside a ``PMIX_JOB_INFO_ARRAY`` is filed by its realm, so a
  ``PMIX_UNIV_SIZE`` given there can be read back. ``PMIX_NODEID``
  qualified by ``PMIX_HOSTNAME`` answers that node's ID, and
  ``PMIX_HOSTNAME`` qualified by ``PMIX_NODEID`` its name. A client's
  get of its own ``PMIX_SESSION_ID`` answers its session, and jobs
  registered without ``PMIX_SESSION_ID`` no longer share one session's
  values. A get with a NULL key returns what the process posted as well
  as what the host said of it.

* **Queries reach the host as they were asked.** The keys of one
  ``PMIx_Query_info`` query that the library cannot answer go to the
  host together, as one query carrying that query's qualifiers, and the
  qualifiers a tool or client gives -- such as the functions named with
  ``PMIX_HOST_ATTRIBUTES`` -- reach its server as given. A scheduler's
  own queries go to the controller it is attached to rather than to its
  own host module. ``PMIX_CAP_SCHED_QUERY_CONTROLLER``.

* **Answers to the same key can be told apart.** When several queries of
  one ``PMIx_Query_info`` request ask for the same key with different
  qualifiers, each answer is a ``PMIX_QUALIFIED_VALUE``: the key and its
  value, followed by the qualifiers of its query. Every other answer is
  returned as before. A request that was answered in part returns
  ``PMIX_ERR_PARTIAL_SUCCESS`` with what was found, and
  ``PMIX_QUERY_AVAIL_SERVERS`` no longer hides the other keys asked for
  with it. ``PMIX_CAP_QUERY_QUALIFIED``.

* **A get returns the copy meant for the reader.** A key posted at both
  ``PMIX_LOCAL`` and ``PMIX_REMOTE`` scope with different values -- as
  Open MPI's UCX layer posts its addresses -- is answered from the
  ``PMIX_LOCAL`` copy for a reader on the poster's node and from the
  ``PMIX_REMOTE`` copy for any other, under ``gds/shmem3`` and
  ``gds/hash`` alike, and ``PMIX_GET_REFRESH_CACHE`` brings back the
  same. A ``PMIX_DATA_SCOPE`` on the get names where the target is, and
  one that contradicts that finds nothing. The host's own gets, and the
  library's fence, direct-modex, and connect collection, read the data
  as stored. The rules are set out in ``docs/how-things-work``.

* **PMIX_ANL_MAP on request.** When the host does not supply it, a
  server computes ``PMIX_ANL_MAP`` from the job's node list and each
  node's local peers, so MPICH need not resolve its peers node by node.
  ``PMIX_CAP_ANL_MAP_COMPUTED``.

* **Finalize reports its outcome.** ``PMIx_Finalize`` and
  ``PMIx_tool_finalize`` return the host's answer to the finalize
  request, or ``PMIX_ERR_TIMEOUT``, and a server writes out the replies
  it has queued before its progress thread stops.
  ``PMIX_CAP_FINALIZE_STATUS``.

* **Safer file handling.** Topology and rendezvous files are created
  exclusively and verified before they are used, each server has a
  topology file of its own, and a search for a server's file reads only
  the directories and files of users whose server it would take. A
  process running as root loads components only from directories no other
  user can change.

* **Wire data is bounded before it is trusted.** Every count read off
  the wire is checked against the bytes actually received before it
  sizes an allocation, and the datatype of each element is verified
  before it is read -- across ``bfrops``, ``gds``, ``pstat``, ``ptl``,
  the event system, and the client, server, and tool message handlers.
  A string's length is checked against the buffer before anything is
  allocated for it, and memory for a message grows as its bytes arrive.
  What one unpack allocates is held to a multiple of the bytes it has
  left to read. One optional parameter, ``bfrops_base_max_unpack_size``
  (0, no limit), caps every size read from another process. A topology's
  XML is checked before hwloc reads it, and one whose objects lack the
  sets of CPUs and nodes that hwloc writes is refused.

* **Large payloads.** A byte object or buffer of 2 GiB or more is packed
  whole, where it failed or was cut short, and a message may be up to
  4 GiB, where 32 MiB was the default limit. A string of 2 GiB or more
  is refused.

* **What a server holds for others is limited.** The messages queued to
  a peer that does not read them, the output nobody has asked for yet,
  the cached events, and the requests one process may have waiting each
  have a limit, so that one process, user, or job does not use up the
  server's memory. The limits are listed below.

* **Programs built against earlier releases need no rebuild.** A
  program built against any v4 or v5 release runs with the v7 library
  unchanged, and needs no legacy support: a program that loads the v7
  library is a v7 client. The seventeen functions that the macros of
  v4.0.0 through v4.1.2 compile into a program -- ``pmix_value_load``,
  ``pmix_argv_split``, ``pmix_info_list_start``, and the rest -- are
  exported again, so such a program, which could not start with v4.1.3
  through v5.0, starts with v7, and ``PMIX_DEBUG_WAIT_FOR_NOTIFY`` is
  restored. :ref:`label-transition-v7-no-rebuild` says how to point a
  program at the v7 library, and lists the three exceptions.

* **Clients of earlier releases start cleanly.** A server lists in
  ``PMIX_SECURITY_MODE`` and ``PMIX_GDS_MODULE`` only the components any
  release can take, and its full lists in the new
  ``PMIX_SECURITY_MODE70`` and ``PMIX_GDS_MODULE70``, so a v3.2.0
  through v3.2.3 client -- as Open MPI 4.1 bundles -- starts under a v7
  server that takes legacy clients, and a v4.2.2 through v5.0 client no
  longer reports a missing component. A get the server answers once
  the target's data arrives is written in the requester's encoding, as
  one answered at once always was, and the extra byte a v4.1.0 through
  v4.2.2 client or tool sends with its connection is no longer logged
  as an error. A server identifies a client or tool of an earlier
  release by the process holding its connection, which it can find on
  Linux and macOS, and checks the connection token in that process's
  environment. A v7 client reports a same-node key a v3.2 server does
  not hold as ``PMIX_ERR_NOT_FOUND`` rather than ``PMIX_ERR_TIMEOUT``.

* **PMIx Standard v5.0.** The library reports Standard 5.0, at extension
  level 7, stable ABI 5.0, and provisional ABI 7.0, through its version
  string, configure, and ``PMIX_QUERY_STABLE_ABI_VERSION`` and
  ``PMIX_QUERY_PROVISIONAL_ABI_VERSION`` -- which a blocking
  ``PMIx_Query_info`` answers before initialization, as the Standard
  permits. ``docs/exceptions.rst`` lists where the library departs from
  the ABI 1.0 headers, and ``PMIX_FABRIC_COORDINATES`` and
  ``PMIX_FABRIC_DEVICE_COORDINATES`` take the strings the Standard gives
  them (see below).

* **A value of every type is handled.** The ``pmix_value_t`` union
  gains ``infodirs``, ``dtype``, and ``channel`` members, without
  changing its size or layout, so a ``PMIX_INFO_DIRECTIVES``,
  ``PMIX_DATA_TYPE``, or ``PMIX_IOF_CHANNEL`` value can be loaded,
  transferred, stored, compared, and printed. A ``PMIX_NODE_PID`` value
  can be transferred and released, a registered attribute's type
  arrives intact, ``PMIx_Value_string`` prints every type, and a
  pointer-backed value with nothing behind it is refused by pack with
  ``PMIX_ERR_BAD_PARAM`` rather than dereferenced. ``PMIx_Value_compare``
  compares every element of an array, strings as strings, and processes
  by name, and reports the greater of two numbers by value, where it
  compared their bytes.

* **A qualified value is replaced only by one with the same
  qualifiers.** A value stored under a key with some of the qualifiers
  of an earlier one replaced it, so the two could not both be read back.
  A get returns the value with exactly the qualifiers it gives if there
  is one, and otherwise one that has others as well.

* **Cpusets and topologies are always hwloc's.** Each is taken as
  hwloc's whatever its ``source`` says, NULL included, so a topology
  equals its own copy and one that ``PMIx_Load_topology`` returned can
  be asked for again. A cpuset with no bitmap, meaning a process that is
  not bound, can be copied, compared, and printed.

* **Python bindings reviewed.** A server-module up-call written in
  Python completes its request exactly once, whatever the handler
  returns or raises; every method that can wait releases the GIL, so
  Python run by the progress thread meanwhile -- an event handler, a
  callback, an up-call -- no longer deadlocks against it; and a method
  that must wait for the progress thread refuses a call made on it.
  Two threads that call ``setup_application``, ``dmodex_request``, or
  ``collect_inventory`` at once no longer get each other's results, and
  ``setup_fork`` returns values that are not ASCII.
  Every data type converts in both directions, alone and in arrays,
  with integers checked against their range. ``register_session`` and
  ``deregister_session`` are bound, the ``PMIX_PROC_STATE_*`` constants
  are present, and the man pages show the Python form of each method
  and type.

* **Email logging is configurable.** ``plog/smtp`` takes its recipients
  and sender from MCA parameters, accepts ``PMIX_LOG_EMAIL_MSG`` as the
  message body, bounds the SMTP dialogue with ``plog_smtp_timeout``,
  and reports a message as sent only once the server has accepted it.

* **Tool fixes.** ``pmix_info`` honors the arguments its usage text
  documents for ``--param`` and ``--show-version``. ``palloc`` and
  ``pctrl`` exit with 0 or 1, and report a request that was refused after
  it was accepted. ``pquery`` prints the qualifiers of an answer, and the
  answers of a query that was answered in part. ``plookup --wait`` no
  longer takes the key that follows it as its argument. ``pevent`` uses
  the global range when ``--range`` is not given, reports a range that is
  not a number, and exits with an error when the server reports that the
  event failed.

* **MCA parameter files** are parsed by a new line reader, fixing
  several silent misreads (CRLF endings, quoted values, a missing final
  newline).

* **Command-line matching.** The new ``pmix_cli_match()`` resolves an
  input against all of an option's choices and reports ambiguous
  abbreviations. ``PMIX_CAP_CLI_MATCH``.

* **Command-line shortcuts.** The new
  ``pmix_cmd_line_apply_shortcuts()`` applies options that are
  shorthand for an MCA parameter as a command-line setting of that
  parameter, and refuses one given with a different setting of the same
  parameter, naming both. ``PMIX_CAP_CLI_SHORTCUTS``.

* **Argv lookup.** ``PMIx_Argv_idx`` returns the position of a string
  in an argv array. ``PMIX_CAP_ARGV_IDX``.

* **Capability flags for what v7 changed.** A consumer that supports
  both v6 and v7 can tell them apart by flags for the changes no
  ``#ifdef`` detects, each named with its entry here, and for these:
  the ``PMIx_Info_list_*`` calls record the first failure on a list,
  and ``PMIx_Info_list_convert`` reports it
  (``PMIX_CAP_INFO_LIST_STATUS``); ``PMIx_Job_control`` acts on
  ``PMIX_CLEANUP_EMPTY`` (``PMIX_CAP_CLEANUP_EMPTY``);
  ``PMIx_Group_destruct`` honors ``PMIX_GROUP_NOTIFY_TERMINATION``
  (``PMIX_CAP_GROUP_DESTRUCT_NOTIFY``); a data array of data arrays can
  be constructed, unpacked, copied, and destructed
  (``PMIX_CAP_NESTED_DARRAY``); ``PMIx_server_init`` takes the
  directed-connect attributes (``PMIX_CAP_SERVER_DIRECTED_CONNECT``);
  and the exported functions PRRTE calls
  (``PMIX_CAP_DIRPATH_UNDER``, ``PMIX_CAP_RUN_AS``,
  ``PMIX_CAP_SHOW_HELP_NORENDER_DIRS``,
  ``PMIX_CAP_JOB_CONTROL_RELAY``). Every flag in ``pmix_version.h`` now
  says what it promises.

* **Memory binding.** ``PMIX_MEMBIND`` names the memory attribute (for
  example, ``latency`` or ``bandwidth``) by which ``PMIx_Spawn`` selects
  the memory a process is bound to.

* **Resource usage can be monitored.** ``PMIx_Process_monitor`` reports
  the resource usage of processes, nodes, disks, and network interfaces,
  once or every ``PMIX_MONITOR_RESOURCE_RATE`` seconds.
  ``PMIX_MONITOR_CANCEL`` ends the monitor it names, or all of the
  caller's monitors when it names none.

* **FreeBSD.** A new ``pstat/pfreebsd`` component samples processes,
  nodes, disks, and interfaces, and ``psec/native`` finds the owner of
  a TCP peer there.

* **Build.** hwloc 2.14.0 or later is recommended; the minimum is 2.1.0.
  ``flex`` is no longer required, the Python bindings now receive the
  build's optimization and hardening flags, and the tree builds
  warning-free with gcc 16. The Cython check, the documentation's
  Markdown converter, and the unit tests' Python scripts all run with
  the Python interpreter configure found rather than the first
  ``python3`` on ``PATH``, and a tarball now finds Cython when it is
  installed only as a Python package. ``pmixcc`` and ``pmix.pc`` carry
  the flags a static link needs, including those of ``lz4``, ``zstd``,
  ``zlib-ng``, and ``libesmtp``, and configure completes on OpenBSD. The
  library builds on GNU/Hurd, which sets no limit on the length of a
  path.

* **Documentation.** 277 new man pages cover the public API,
  ``docs/how-things-work`` describes the major subsystems, and the
  security policy now lives in ``SECURITY.md``. New guides cover host
  environments, system administration, and moving from v5 to v7 for
  each role, schedulers included. The transition guide lists the NIC
  variables PMIx sets at launch, and the allocation-request and
  session-control pages explain how the two calls work together. A
  page for administrators covers containers and Kubernetes, including
  a server's tmpdir check in a pod
  (:ref:`label-sysadmin-containers`). New pages follow an event from the
  process that raises it to those that receive it, describe the steps
  that check a connection and its requests, and describe the test
  suites.

* **Testing.** New unit tests, multi-node Docker Swarm suites,
  multi-user output-file tests, AddressSanitizer CI, cross-version CI
  with clients back to v2.1, a CI build without support for earlier
  releases, topologies from Slingshot, CN5000, MI350, and AWS GPU
  nodes as device-discovery fixtures, a CI check of each pull
  request's public headers for changes that break programs built
  against the earlier ones, and a CI job that runs a program built
  against v3.2, v4.1.2, v4.2, and v5.0, unrebuilt, on this release's
  library. CI also runs PRRTE and Open MPI with each pull request across
  ten container nodes, and links and runs a static program. The
  multi-node suites run on a real cluster as well as in containers.

Compatibility notes
^^^^^^^^^^^^^^^^^^^

.. rst-class:: open

* **Out-of-tree MCA components must be rebuilt** against the v7
  headers; framework versions are now checked at load time, and the
  ``pnet`` interface is at 4.0.0, the ``gds`` interface at 4.0.0, and
  the ``pstat`` interface at 2.0.0. ``PMIX_CAP_MCA_FW_VERSION``. The
  layouts of ``pmix_object_t`` and the hash table changed after the third
  release candidate, so PRRTE, and anything else that uses PMIx's
  internal classes, must be rebuilt against this one.

* **pmix_server_module_t has the v5.0 and v6.0 layout again.** v6.1.0
  moved ``session_control`` and ``resource_block`` behind the new
  ``tool_connected2`` and ``log2``. Those two now follow
  ``resource_block``, so each member is at the offset it had when first
  released. A host built against v6.1 must be rebuilt, and one that
  fills the structure with positional initializers must be corrected.
  The v6.x series has been withdrawn; see :ref:`label-v6-withdrawn`.

* **A host tells the library how large its server module is.**
  ``PMIx_server_init`` and ``PMIx_tool_set_server_module`` are now
  macros that pass ``sizeof(pmix_server_module_t)`` to the new
  ``PMIx_server_init2`` and ``PMIx_tool_set_server_module2``, and the
  library reads no member past that size. A host needs no source
  change, only a rebuild. A host built against earlier headers calls
  the original symbols, which read only the members every earlier
  release has, through ``client_connected2``. Such a host loses
  ``session_control`` and ``resource_block`` until it is rebuilt, and
  ``tool_connected``, ``log``, and ``abort`` are called in place of
  ``tool_connected2``, ``log2``, and ``abort2``. A message at its first
  init names what is left out. ``PMIX_CAP_SERVER_MODULE_SIZE``.

* **Earlier releases are supported only when built for.** A default
  build speaks only this release's wire format and has no TCP
  transport. Configure with ``--enable-legacy-clients`` for a server to
  take clients and tools from v2.1 on, then turn it on at run time with
  ``ptl_base_legacy_clients`` or ``PMIX_SERVER_LEGACY_PEERS``; the
  server listens for them on loopback TCP only. Configure with
  ``--enable-legacy-servers`` for a client or tool to connect to
  servers from v3.2 through v6.x. ``--enable-legacy-peers`` and
  ``ptl_base_legacy_peers`` ask for both. A client of an earlier
  release under a server that does not take legacy clients cannot
  connect, and runs as a singleton. Refusals by version report
  ``PMIX_ERR_OUTDATED``. In a build without legacy clients,
  ``PMIX_SERVER_LEGACY_PEERS`` true asks for nothing -- the server
  starts with no TCP listener -- so a host may pass it whatever the
  build, while ``ptl_base_legacy_clients`` set alone still fails the
  init. ``PMIX_CAP_LEGACY_CLIENTS`` and ``PMIX_CAP_LEGACY_SERVERS`` are
  defined only in a build that serves that direction.

* **Tools on other hosts are not supported.** A server takes
  connections from its own host only, and a process connects only to a
  server on its own host. ``PMIX_SERVER_REMOTE_CONNECTIONS`` is
  deprecated: true fails ``PMIx_server_init``, and false changes
  nothing.

* **A connecting peer must present a credential.** The handshake-only
  model is gone, and with it the ``psec/none`` and
  ``psec/dummy_handshake`` components. A host or tool that selected
  either must choose ``native`` or ``munge``.

* **One connection per rank.** A second connection for a connected
  rank is refused with ``PMIX_ERR_EXISTS``, and
  ``PMIX_ALLOW_CLIENT_CLONES`` is deprecated and ignored. Every socket
  the library makes is close-on-exec, so an exec ends the process's
  connection, and
  ``PMIx_Init`` and ``PMIx_tool_init`` remove the variables that
  identify the process and its server from the environment, so a
  process it starts afterwards does not inherit them.

* **Server URIs.** ``PMIX_MYSERVER_URI`` is now always the local
  socket's URI; ``PMIX_SERVER_URI`` is unchanged, and is what a process
  of an earlier release should be given. A TCP URI given alone to a
  tool, an attach, or a launcher is refused with
  ``PMIX_ERR_NOT_SUPPORTED``: name the server's local-socket URI, or
  ``file:<path>``. A server refuses a peer of this release on TCP with
  the new ``PMIX_ERR_LOCAL_URI_REQUIRED``. The ``-`` and ``+``
  report-URI outputs print the local socket's URI, and the new ``tcp-``
  and ``tcp+`` print the TCP URI.

* **No silent singleton fallback.** ``PMIx_Init`` fails with
  ``PMIX_ERR_COMM_FAILURE`` when it cannot reach a server it was told
  about, or when it is given ``PMIX_NAMESPACE`` but no server URI.
  ``PMIX_ERR_UNREACH`` now means no server was described. A singleton
  that calls ``PMIx_Init`` again to join a server is told when it could
  not, where the call returned success.

* **Connection waits are bounded by default.**
  ``ptl_base_handshake_wait_time`` now defaults to 60 seconds and the
  new ``ptl_base_connect_ack_timeout`` to 5 seconds; set either to 0 for
  an unbounded wait.

* **Registration requirements.** ``PMIx_server_register_nspace``
  refuses job data that does not include ``PMIX_JOB_SIZE``, and a
  client connects only once the host has registered its namespace. A
  session-level server must be given ``PMIX_SESSION_RNDZ_ID`` or
  ``PMIX_SESSION_ID``, and a server given no namespace takes
  ``pmix-server-<host>-<pid>``. A host should not register the
  namespace a self-started tool names. ``PMIX_CAP_REGISTER_JOB_SIZE``,
  ``PMIX_CAP_CLIENT_NEEDS_NSPACE``. A host should name each job's
  session with ``PMIX_SESSION_ID``, as the Standard requires: an update
  that changes a session value of a job registered without one is
  refused, as is an update naming another session.

* **A namespace registered again is updated.** A registration of a
  namespace the server already holds is applied as an update to it,
  not as a fresh registration. Mark an update with
  ``PMIX_NSPACE_UPDATE``. A negative ``nlocalprocs`` without the
  attribute still makes the call an update, but is deprecated and may
  change in a future major release; with the attribute false it is
  refused with ``PMIX_ERR_BAD_PARAM``. A host that changes where a
  job's processes run must supply the revised ``PMIX_NODE_MAP`` and
  ``PMIX_PROC_MAP`` in the update to every server hosting the job.

* **A user's groups come from the host.** The library no longer looks
  a user's groups up. A host supplies them with ``PMIX_USER_GRPIDS``,
  for a job's owner in ``PMIx_server_register_nspace`` and for any
  other user in ``PMIx_server_register_resources``, where a single
  ``PMIX_GRPID`` names one group.

* A scheduler or system controller serves tools unless the host passes
  ``PMIX_SERVER_TOOL_SUPPORT`` false, which now fails the init. A host
  is now told through ``client_finalized`` when a connected scheduler
  finalizes.

* A host must not complete a collective whose
  ``PMIX_LOCAL_COLLECTIVE_STATUS`` is ``PMIX_ERR_TIMEOUT`` as a success:
  it was handed up without the members that never called. On a group
  construct that asked for ``PMIX_GROUP_FT_COLLECTIVE``,
  ``PMIX_ERR_LOST_CONNECTION`` is a degraded success, and the group
  forms on the survivors. Such a construct can wait for a node that lost
  all of its members before any of them called, so its callers should give
  a ``PMIX_TIMEOUT`` as well.

* A host is given every ``PMIX_MONITOR_CANCEL`` that is not limited to the
  local node, since only the host knows on which other nodes it started
  the monitor. It passes the cancel to those nodes, and returns
  ``PMIX_OPERATION_SUCCEEDED`` if there are none.

* A host's ``spawn`` and ``direct_modex`` up-calls may not return
  ``PMIX_OPERATION_SUCCEEDED``, since their result travels only in the
  callback; such a request is refused. ``PMIX_CAP_UPCALL_RESULT_CB``.

* ``PMIx_Put`` drops a key beginning with the reserved ``pmix`` prefix
  and returns ``PMIX_SUCCESS``: the value is neither stored nor sent.
  Set ``pmix_client_base_verbose`` to 1 to have each such key reported.
  A server drops such a key from the commit of a client of an earlier
  release and stores the rest of it. ``PMIX_CAP_PUT_RESERVED_KEYS``.

* ``PMIx_Data_unpack`` must be asked for exactly the number of values
  that were packed. Asked for more, it returns
  ``PMIX_ERR_UNPACK_FAILURE`` and unpacks nothing, where it returned
  what there was with ``PMIX_SUCCESS``.

* Every process of a job runs as one user and one group.
  ``PMIx_server_register_client`` refuses a client whose uid or gid is
  not that of the job's owner with ``PMIX_ERR_BAD_PARAM``, as
  ``PMIx_server_register_nspace`` does an owner who is not the user of
  the clients already registered.

* A tool or singleton that looks for a server takes one running as root
  only when ``PMIX_SERVER_UID`` or ``ptl_base_server_access`` says it
  may.

* ``PMIx_tool_set_server`` refuses, with ``PMIX_ERR_INVALID_CRED``, a
  process that connected to the tool and runs as a user whose server the
  tool would not have connected to. A tool no longer passes events from
  its other servers on to its primary one.

* A parameter given a value it cannot have -- a number with trailing
  characters or out of range, a word that is no boolean, or nothing --
  is reported, and the init fails, where the default was used without a
  word. Every boolean now accepts the words ``PMIx_Value_true`` does,
  which gains ``on``, ``off``, and the first letters of ``true`` and
  ``false``.

* An alert from a heartbeat or file monitor goes to the process that
  asked for the monitor alone, unless the request names a
  ``PMIX_RANGE``. It went to the rest of that process's job.

* A process that posts a key only at ``PMIX_REMOTE`` scope finds it with
  ``PMIx_Get`` only by naming that scope. A get that cannot tell where
  the target runs, of a key posted at both scopes, returns
  ``PMIX_ERR_DUPLICATE_KEY``.

* A direct-modex request no longer passes the reader's
  ``PMIX_DATA_SCOPE`` to the host. A request naming
  ``PMIX_REQUIRED_KEY`` waits until that key is posted at
  ``PMIX_REMOTE`` or ``PMIX_GLOBAL`` scope, and a key posted only at
  ``PMIX_LOCAL`` is reported to the requester as not found. Per-process
  data the host supplies is stored at ``PMIX_GLOBAL`` scope.

* A rank's ``PMIX_NODEID`` is the ID the host gave its node, where it
  was the node's index in the job map; a node the host gave no ID takes
  its map index, as before.

* ``PMIx_Get`` of ``PMIX_APPNUM`` for the caller's own namespace with
  ``PMIX_RANK_WILDCARD`` or a NULL proc returns the caller's app
  number, as ``PMIX_NODEID`` asked that way returns its node ID, where
  it returned ``PMIX_ERR_NOT_FOUND``.

* Group membership keeps the order the host provided, and group ranks
  follow it. ``PMIX_GROUP_FINAL_MEMBERSHIP_ORDER`` is deprecated and
  ignored.

* A blocking ``PMIx_IOF_pull`` now returns the registration id (a
  non-negative value) instead of ``PMIX_OPERATION_SUCCEEDED``
  (``PMIX_CAP_IOF_PULL_REFID``). Output for a pull is forwarded only
  once the host approves it; what arrives meanwhile is held until then
  (``PMIX_CAP_IOF_PULL_APPROVAL``).

* ``PMIx_Finalize`` and ``PMIx_tool_finalize`` can return
  ``PMIX_ERR_TIMEOUT``, and ``PMIx_tool_finalize`` returns
  ``PMIX_ERR_WOULD_BLOCK`` when called on the progress thread.

* ``PMIx_Compute_distances`` values differ from earlier releases because
  of the new PCIe term; relative order is otherwise unchanged.

* Directories PMIx creates below a given root are reused only when
  owned by the effective uid, and existing directories PMIx is given are
  used with their permissions as found.

* ``PMIX_SERVER_ALLOW_FOREIGN_TOOLS`` now defaults to ``false``. Hosts
  that want tools from other users to connect must pass it; PRRTE does.
  Tools of the user the host names as ``PMIX_USERID`` are taken without
  it. ``PMIX_CAP_FOREIGN_TOOLS_OPTIN``.

* A command-line option value must now be a leading part of the name it
  matches, so ``packagefoo`` no longer matches ``package``.

* Support for the Solaris, Sun Studio, and KAI toolchains has been
  removed.

* ``PMIX_COMPRESSED_STRING`` is deprecated.

* A server answers a request for a job's data only when the requester
  is permitted it, and returns ``PMIX_ERR_NO_PERMISSIONS`` when it is
  not. A host that registers a namespace for another user should name
  the owner, since a job with no owner named belongs to the user its
  clients run as.

* ``PMIX_USERID`` and ``PMIX_GRPID`` may now be given as a user or
  group name as well as a number. ``palloc`` drops ``--uid`` and
  accepts a group name for ``--gid``. ``PMIX_CAP_ID_NAMES``.

* A tool looks for a server's rendezvous file in the ``pmix-user``
  directories of the users whose servers it may talk to -- its own,
  root's, and those ``ptl_base_server_access`` names -- and in
  ``/run/pmix``. It walks the system tmpdir, at most
  ``ptl_base_search_depth`` directories deep (default 8), only for a
  server of an earlier release when ``ptl_base_legacy_servers`` is set,
  and matches a file it was told to look for by its whole name rather
  than by prefix.

* New limits: ``psensor_base_max_monitors_per_peer`` and
  ``pstat_base_max_monitors_per_peer`` (each 16 by default) cap the
  periodic monitors one process may hold, ``iof_max_partial_line``
  (64KB) caps how long a partial output line is held before it is
  written out as it stands, and ``pmix_hwloc_max_cpu_index`` (65535)
  bounds the processor indices accepted in a cpuset list or in a topology
  received from another process, and how many processors a list may name.

* More limits: ``ptl_base_max_pending_connections`` (an eighth of the
  descriptor limit) and ``ptl_base_max_pending_bytes`` (16MB) bound
  connections still being read; ``pmix_server_max_event_regs_per_peer``,
  ``pmix_server_max_iof_reqs_per_peer``, and
  ``pmix_server_max_invites_per_peer`` (each 1024) cap what one
  connection may hold; ``pmix_max_events_per_source`` (a quarter of
  ``pmix_max_events``) caps one namespace's share of the event cache;
  ``ptl_base_max_queued_bytes`` (64MB) caps what is queued to one client
  or tool, whose connection is closed past it, so a tool that stops
  reading the output it asked for is disconnected;
  ``pmix_max_iof_cache_bytes`` (256MB) caps the output held until
  somebody asks for it; ``pmix_server_max_modex_marks`` (32) caps the
  sets of participants a server remembers for each rank's fences;
  ``ptl_base_legacy_search_max_fds`` (262144) bounds the search for the
  process of a client of an earlier release;
  ``bfrops_base_max_unpack_size`` (0, no limit) caps every size read from
  another process, and is given with an ``M`` or ``G`` suffix;
  ``plog_base_max_suppressed`` (1024) caps the log messages held for
  duplicate suppression; ``pmdl_ompi_max_param_file_size`` (1MB) caps
  an Open MPI parameter file read for a job; ``iof_writer_backlog``
  (16384 chunks) caps output queued for a file another user's job
  writes; ``runas_timeout`` (10 seconds) bounds work done as another
  user; and ``pmix_tool_finalize_timeout`` (5 seconds) bounds a tool's
  wait at finalize. One process may have 131072 gets waiting, and 65536
  cleanup paths, 65536 groups, and 1024 group calls.

* ``ptl_base_max_msg_size``, ``pcompress_base_max_size``, and
  ``bfrops_base_max_unpack_expansion`` are deprecated in favor of
  ``bfrops_base_max_unpack_size``. They are still applied, and a process
  that is given one says so. ``pstat_base_use_separate_thread`` is
  accepted and has no effect.

* PMIx reads a parameter file only if nobody could have written it but
  root, the user it runs as, the owner of the loaded PMIx library or of
  a directory above it, and -- except when running as root -- the
  members of a group it is in. The same holds for the directory holding
  the file unless that directory is sticky, and for the directory of a
  symbolic link's target. A file that fails is passed over with a
  message saying why, and a FIFO at the file's name no longer blocks
  startup. The MCA home-directory defaults are omitted when the user
  has no home directory.

* ``pstat`` takes an empty field list to mean every field, and answers
  a pid the requester does not own as one with no process. One sample
  covers at most 65536 processes, and a request that covers more, or that
  the host answered only in part, returns ``PMIX_ERR_PARTIAL_SUCCESS``
  with the results. On Linux the proportional set size no longer counts
  the same memory more than once.

* The installed ``pmix_getline()`` utility reads a line of any length,
  and takes a second argument that reports a read that stopped short.

* The provisional resource-usage structures of v5.0
  (``pmix_proc_stats_t`` and its relatives), with their data types,
  functions, and macros, are deprecated in favor of the attribute
  arrays the Standard adopted; use ``PMIx_Process_monitor``. They remain
  in ``pmix_deprecated.h`` with their v5.0 values so that a program
  built against v5.0 still loads, but nothing produces or accepts them:
  each ``*_create`` function returns ``NULL`` and the others do
  nothing. Three attributes that shared another attribute's string in
  v5.0 -- ``PMIX_FABRIC_COORDINATES``,
  ``PMIX_JOB_CTRL_CHECKPOINT_TIMEOUT``, and
  ``PMIX_QUERY_SUPPORTED_QUALIFIERS`` -- now have strings of their own,
  and the fabric pair has the strings the Standard gives it. A program
  built against an earlier release that uses one of the three still
  sends the old string, which is read as the other attribute of its
  pair.

* ``PMIx_Proc_info_construct`` and ``PMIx_Pdata_construct`` set the
  rank of their ``pmix_proc_t`` to ``PMIX_RANK_UNDEF``, as their static
  initializers do, where they left it 0, and
  ``PMIx_Proc_stats_construct`` initializes its structure as
  ``PMIX_PROC_STATS_STATIC_INIT`` does.

* ``PMIX_SESSION_PROVISION``, missing since v5.0, is restored, and
  ``PMIX_CAP_BASE`` is again 1, as it was in v5.0.

* The Autotools versions used to build official release tarballs now
  live in ``VERSION`` as ``*_dist_version`` fields rather than inside
  ``contrib/make_dist_tarball``, and the required toolchain is m4
  1.4.21, autoconf 2.73, automake 1.19, and libtool 2.6.2.

A full list of individual changes will not be provided here,
but will commence with the v7.0.1 release.
