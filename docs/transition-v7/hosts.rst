Host Environments and PMIx v7
=============================

For developers of resource managers, launchers, schedulers, and other
programs that embed the PMIx server library. PRRTE v5 already does
everything listed here, and serves as an example; the contract applies
to any host.

This page summarizes. The detail is in :ref:`label-host-env`, which
each section links to. A system scheduler should also read
:doc:`schedulers`.


The shape of the change
-----------------------

* **The division of work is written down.** PMIx authenticates each
  connection and makes the inexpensive first checks. **The host is the
  final arbiter** of every connection and every operation passed up to
  it. See :doc:`/hosts/partnership`.
* **PMIx tells the host who is asking** on every up-call made for a
  client or tool, and leaves the decision to the host.
* **A host that has not been updated fails safe.** The identity in an
  up-call is always that of the process connected to the server, as
  the kernel reported it. A host that authorizes on it judges the
  process actually there; a relayed claim arrives beside it, not in
  its place.


Building
--------

* **Build the host against the PMIx major release it runs with.** A
  host built against an earlier release's headers calls the original
  ``PMIx_server_init`` or ``PMIx_tool_set_server_module`` symbol, which
  cannot tell which release's ``pmix_server_module_t`` the host has. It
  takes only the members every such host has, through
  ``client_connected2``, and says once on stderr that
  ``session_control``, ``resource_block``, ``tool_connected2``,
  ``log2``, and ``abort2`` will not be called until the host is
  rebuilt.
* **The library knows the size of the host's module.** In the v7.0
  headers ``PMIx_server_init`` and ``PMIx_tool_set_server_module`` are
  macros that pass ``sizeof(pmix_server_module_t)`` to
  ``PMIx_server_init2`` and ``PMIx_tool_set_server_module2``, and the
  library reads no further than that. Nothing changes in the host's
  source; rebuilding is what makes it pass the size. A host that takes
  the function's address, or finds it with ``dlsym``, gets the original
  symbol, and with it only the members through ``client_connected2``. See
  :ref:`pmix_server_module_t(5) <man5-pmix_server_module_t-abi>`.
* **New module entries since v5.0:** ``tool_connected2``, ``log2``,
  ``abort2``, and ``resource_block``. The older ``tool_connected``,
  ``log``, and ``abort`` are called only when the new ones are
  ``NULL``. See :ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>`.
* **Capability flags** in ``pmix_version.h`` say what this library
  does, for a host's ``configure`` to test: for example
  ``PMIX_CAP_REQUESTER_ID``, ``PMIX_CAP_RELAYED_ID``,
  ``PMIX_CAP_DMODEX_REQUEST2``, ``PMIX_CAP_DEREG_DEPARTS``,
  ``PMIX_CAP_NSPACE_UPDATE``, and
  ``PMIX_CAP_SERVER_MODULE_SIZE``.
* **A host that uses PMIx's internal headers**, as PRRTE does, has no
  compatibility guarantee across release series (:doc:`/admin/prrte`).


Starting the server
-------------------

* **Ask for tool support** (``PMIX_SERVER_TOOL_SUPPORT``) if tools are
  to connect. Without it, none can - and that includes the tools that
  find a system or session server, and the debugger that reads a
  ``PMIX_LAUNCHER_RENDEZVOUS_FILE``. A scheduler or system controller
  (``PMIX_SERVER_SCHEDULER``, ``PMIX_SERVER_SYS_CONTROLLER``) is the
  exception: it serves only tools, so the role implies tool support,
  and passing ``PMIX_SERVER_TOOL_SUPPORT`` false with it fails the init.
  A launcher passes it to ``PMIx_tool_init``. See
  :ref:`label-host-env-starting`, and :ref:`label-settings-matrix` for
  every combination.
* **Decide on clients and tools of earlier releases.**
  ``PMIX_SERVER_LEGACY_PEERS`` takes them, if PMIx was built
  ``--enable-legacy-clients`` (``PMIX_CAP_LEGACY_CLIENTS`` is then
  defined in ``pmix_version.h``); the site's
  ``ptl_base_legacy_clients`` does the same when the host does not say. Without either, they are
  refused: ``PMIx_Init`` returns an error in an older client, whose caller
  decides what to do about it. Passing the
  attribute false overrides the site, so a host that has no reason to
  decide should not pass it. Passing it true is safe in a build without
  the support: the server starts and takes no older clients, saying so
  at ``ptl_base_verbose`` level 1.
* **Remote connections are gone.** ``PMIX_SERVER_REMOTE_CONNECTIONS``
  set to true fails init.
* **The local socket is owner-only.** To take tools of other users,
  pass ``PMIX_SERVER_ALLOW_FOREIGN_TOOLS`` *and* widen the socket
  (``PMIX_SOCKET_MODE``, with ``PMIX_USERID`` and ``PMIX_GRPID`` naming
  its owner and group). A tool of the user named as ``PMIX_USERID`` is
  taken without ``PMIX_SERVER_ALLOW_FOREIGN_TOOLS``, as root's and the
  server's own are.
* **Use a short temporary directory.** The server refuses one another
  user could change, and a socket path is limited to about 100
  characters.
* **A session-level server must name its session**
  (``PMIX_SESSION_RNDZ_ID`` or ``PMIX_SESSION_ID``).
* **Reporting the address** (``PMIX_TCP_REPORT_URI``): ``-`` and ``+``
  now give the local socket's address; ``tcp-`` and ``tcp+`` the TCP
  address. A pipe gets both when the server listens on TCP, TCP first.
* **After a failed init**, do not call ``PMIx_server_finalize``. The
  server library does not change the host's own environment.


Registering jobs and processes
------------------------------

* **Register each job's owner** (``PMIX_USERID``, ``PMIX_GRPID``) with
  ``PMIx_server_register_nspace``, on every node that hosts part of the
  job. A host running as a service account must: otherwise the owner
  falls back to the clients' user, and on a node with none of the
  job's processes to the server's own user.
* **Register an access list** (``PMIX_ACCESS_PERMISSIONS``) to widen
  access beyond the owner, and accept one in spawn requests.
* **Give users' groups where the kernel cannot.** A process's groups
  come from the kernel for the local socket. For a request relayed
  from another node, a TCP peer, or a platform where the kernel gives
  no list, PMIx uses the groups the host gives with
  ``PMIX_USER_GRPIDS`` - at ``register_nspace`` for the job's owner, or
  ``PMIx_server_register_resources`` for another user. PMIx never
  looks groups up itself.
* **Prepare every local process before starting it**, with
  ``PMIx_server_register_client`` and ``PMIx_server_setup_fork``. The
  environment ``setup_fork`` produces carries the local socket's
  address and a connection token for that process; the token is bound
  to the first process that connects with it.
* **Re-registering a client** updates it and returns ``PMIX_UPDATED``.
  It used to return ``PMIX_ERR_DUPLICATE_KEY``.
* **Sessions** can be registered and deregistered on their own
  (``PMIx_server_register_session``,
  ``PMIx_server_deregister_session``). Registering a known session
  again updates it. A process that reads a session by its
  ``PMIX_SESSION_ID`` must be allowed to: give the session's owner and
  access list when you register it (``PMIX_CAP_SESSION_ACCESS``). See
  :ref:`PMIx_server_register_session(3) <man3-PMIx_server_register_session>`.
* **A rank the host deregisters leaves its job's collectives**, and is
  counted back in if the host restarts it under the same rank
  (``PMIX_CAP_DEREG_DEPARTS``).
* **Mark an update with** ``PMIX_NSPACE_UPDATE``
  (``PMIX_CAP_NSPACE_UPDATE``). A negative number of local processes
  still marks one, and is deprecated. With the attribute, a count of
  zero or more is the job's number of processes on this node after the
  update, so a restart or growth that maps processes onto the node or
  off it says so; a negative count leaves the number unchanged. A
  connect's endpoint data moves no process, so its update passes a
  negative count.
* **The count an update gives is kept exactly.** Ranks it counts that
  are not registered yet are waited for by collectives started after
  it, and fill the count when they register or reconnect, rather than
  raising it again. A count below what was expected drops ranks that
  are no longer coming, and a collective already counted with them in
  it stops waiting for them. A registered rank leaves the count only
  when it is deregistered.
* **Name every job's session** (``PMIX_SESSION_ID``) at registration.
  An update's session values revise that session for every job in it;
  an update naming another session, or changing the session values of a
  job registered without one, is refused with ``PMIX_ERR_BAD_PARAM``.


Accepting connections
---------------------

* **What the host is told.** ``client_connected2`` and
  ``tool_connected2`` receive the verified user and group, the
  authentication method, whether the kernel reported that user and
  group (``PMIX_IDENTITY_FROM_KERNEL``), the kernel's pid for the
  process, and ``PMIX_TIMEOUT``.
* **What the host checks.** What PMIx cannot: that the host started
  this client, with this pid; that this tool's user may do what it
  asks.
* **Answer once, within the timeout.**
* **A tool may arrive with no namespace.** Assign one, and keep
  assigned names unique. Do not register a job under the name a tool
  gave itself.
* **Handle** ``PMIX_ERR_LOST_CONNECTION``. It is raised for a process
  that leaves without finalizing, one accepted that never connected,
  and one that execs.
* **Client clones are gone**: one connection per rank.
  ``PMIX_ALLOW_CLIENT_CLONES`` is deprecated and ignored.

See :doc:`/hosts/connections`.


Authorizing operations
----------------------

* **Every up-call for a client or tool carries** ``PMIX_USERID`` and
  ``PMIX_GRPID`` - the ids the requester's connection established - and
  ``PMIX_REQUESTOR_PID``, and a group the requester asks to be charged
  to as ``PMIX_REQUESTED_GRPID``. A requester's own ``PMIX_GRPID`` is
  identity, and is replaced; it is no longer taken as a requested group.
* **A relayed request** carries those of the process that made it,
  passed on unchanged by each server on the way. The library keeps them
  only from a peer running as root or as the server's own user, whatever
  kind of process it is; from any other peer it stamps the peer's own. A host relaying a request passes on what its up-call
  carried, unchanged.
* **The library no longer relays on its own.** A spawn or query that
  a peer sends to a server embedded in a launcher goes to the host's
  up-call. With no up-call, a query is refused; a spawn is started by a
  launcher attached to nothing, only for a requester of its own user.
* **Direct modex**: use ``PMIx_server_dmodex_request2``, which carries
  the requester; the server that holds the data applies the access
  rule.
* **The access rule for the host's own operations.** A host that wants
  them to follow the library's rule applies it from its own records of
  each job's owner and access list and of the requester's groups. The
  rule is in :doc:`/hosts/access-control`.
* **Events raised by clients** reach the host with the requester's
  identity. An event at namespace range with no targets goes only to
  the source's own job.

See :doc:`/hosts/authorization` and :doc:`/hosts/operations`.


Data, output, and shared memory
-------------------------------

* **PMIx applies the access rule to what it answers itself**: job and
  process data, queries and resolves, monitoring of local processes,
  and output it forwards. The host applies it to its up-calls.
* **Output files are written once, by the tool that is sent the
  output.** The tool keeps the file names to itself, so a host no longer
  sees them in a tool's spawn request. For a job spawned by a process,
  the host registers the request's file directives and
  ``PMIX_IOF_FILE_WRITER`` with the job, and hands the output to the
  server the tool is attached to. With no such tool, PMIx writes the
  files as the job's owner. A file owned by anyone else is not
  overwritten, and is reported once per job.
* **A spawned job is formatted, and written to files, as its parent is**
  unless its request says otherwise. Register the parent before the
  child, and give each process its ``PMIX_HOSTNAME``.
* **Shared-memory job data** is sealed: once the server has published it,
  no process can write it. The server hands it, over the local socket,
  only to processes the access rule admits. A process that is not handed
  it fetches from the server instead.
* **A reserved** ``pmix`` **key in a commit** (other than
  ``PMIX_QUALIFIED_VALUE``) is dropped; the rest of the commit is
  stored.
* ``PMIx_server_deregister_resources`` honors its qualifiers.
* ``PMIx_Data_unpack`` **requires the count that was packed.** Its
  ``max_num_values`` argument must equal the ``num_vals`` given to the
  matching ``PMIx_Data_pack``. If the buffer holds fewer values, or
  none, nothing is unpacked, ``*max_num_values`` is set to zero, and
  ``PMIX_ERR_UNPACK_FAILURE`` is returned. Earlier releases unpacked
  what was there and reported success with the count lowered. Values
  packed one call at a time must be unpacked one call at a time. See
  :ref:`PMIx_Data_unpack(3) <man3-PMIx_Data_unpack>`.

See :doc:`/hosts/access-control`.


Up-call return codes and groups
-------------------------------

* **Returning** ``PMIX_OPERATION_SUCCEEDED`` from ``spawn``,
  ``lookup``, ``direct_modex``, ``get_credential``, or
  ``validate_credential`` is treated as an error.
* **A group ID** must be unique, non-empty, and may not name a job the
  server knows. A group controller should refuse a duplicate with
  ``PMIX_ERR_EXISTS``.
* **Joining a group construct** that is still collecting must be the
  same operation, and - when the first call listed every participant -
  by one of them. An add-members construct is joined only by a leader
  naming the same leaders; any other construct of its ID gets
  ``PMIX_ERR_EXISTS`` from the server. Added members are still the
  host's to check.
* **Participant checks** apply to clients of every release.
* **A monitor's alert** may raise only its own code, a monitor code, or
  a user code; it now carries the monitor's ID and settings and the
  heartbeats or checks missed. It is raised as the requesting process's
  own event, with that process's ``PMIX_USERID`` and ``PMIX_GRPID``. With
  no ``PMIX_RANGE`` it goes to that process alone and never reaches the
  host. At a range beyond the node it reaches the host's
  ``notify_event`` as an event of that process's, where before it never
  did.
