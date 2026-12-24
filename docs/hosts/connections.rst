.. _label-host-env-connections:

Accepting Connections
=====================

Every client and tool reaches a PMIx server over a connection. This
page says what PMIx checks when a connection arrives, what it tells
the host, and what the host is expected to check in turn. **The host
always makes the final decision to accept or reject a connection.**


What PMIx checks
----------------

PMIx's checks are a first pass. They reject a connection that is
plainly invalid as early as possible, before the host spends any work
on it.

**For every connection:**

* The opening message must arrive within a time limit
  (``ptl_base_connect_ack_timeout``) and stay within a size limit.
* The peer must say what it is: a client, a tool, or a launcher.
* The peer's PMIx version must be one the server supports.
* The peer's credential is checked by the security (``psec``)
  component the peer named, which must be one the server has loaded.
  That check settles the peer's user ID (uid) and group ID (gid). How
  it does so depends on the component - see `Authentication methods`_.

**For a client,** in addition:

* Its namespace and rank must already be registered with this server
  (:ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>`).
* The uid and gid the credential establishes must be the ones the host
  registered for that client.
* A client of this release must present its rank's connection token,
  the one
  :ref:`PMIx_server_setup_fork(3) <man3-PMIx_server_setup_fork>` put in
  its environment. A connection with no token, or another one, is
  refused with ``PMIX_ERR_INVALID_CRED``, and the host is not asked
  about it. **The token is bound to the first client process that
  connects with it.** The first client connection accepted with a
  rank's token on the local socket binds the token to the pid the kernel
  reports for that connection, and from then on a client presenting the
  token is taken only from that pid: the process connects again after
  it finalizes or loses its connection, but a client connection
  presenting the token from any other pid is refused with
  ``PMIX_ERR_INVALID_CRED``, before the host is asked. The binding
  stays when the connection ends. It ends when the host replaces the
  rank: preparing the rank again with ``PMIx_server_setup_fork`` issues
  a new token, not yet bound to any pid, and the old token is refused
  from then on; deregistering the rank or its namespace drops its
  token; and registering the rank again with
  :ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>`
  keeps its token but ends the binding, so the next client process to
  connect with it binds it. Where the kernel reports no pid for a connection on
  the local socket, that connection is checked for its token alone and
  binds nothing. A tool that names a client's rank presents the rank's
  token too. Once the token is bound, a tool on the local socket is
  taken on it only from the process it is bound to: a tool from any
  other pid is refused with ``PMIX_ERR_EXISTS``, before the host is asked, as
  it is while the rank has a connection, and one that took the rank from
  its environment then connects with an identity the host gives it (see
  :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`). A token not yet bound
  is checked alone, from any pid. A tool's connection never binds the
  token, so the tools a job script starts, one after another, each take
  the script's rank while no client process has connected with it.
* A client of an earlier release, which a server takes only with legacy
  clients enabled, presents no token. The server finds the process
  holding its connection and reads the token from the environment that
  process was started with, so the token must be in the environment the
  host starts it with, exactly as for a client of this release. The
  binding is the same, but for one thing: such a client leaves the token
  in its environment for as long as it runs, so the token is bound to
  when the process started too, where the platform reports it (Linux
  and macOS, the platforms that take such clients, do). A process given the same pid after the client
  ended is then refused, as a client with ``PMIX_ERR_INVALID_CRED`` and as
  a tool with ``PMIX_ERR_EXISTS``, while the client itself connects again
  after it finalizes, and so does a program it execs, which has its
  start time and its environment. Where the start time cannot be read as
  the process is found, the pid alone is compared. The pid the host is
  given is that process's, and
  the up-call carries ``PMIX_VERSION_INFO`` with the release the client
  declared. The search for the process is done on a thread the server
  starts only when it takes legacy clients, one peer at a time, so the
  host may be asked about such a client some time after it connected;
  it looks at no more than ``ptl_base_legacy_search_max_fds`` open
  descriptors. The
  same thread first looks up which user owns the connection, before
  the client's credential is checked. At most
  ``ptl_base_max_pending_connections`` such clients, and tools whose
  owner is not known yet, wait for that thread at once; a further one is
  refused with ``PMIX_ERR_OUT_OF_RESOURCE``, and the host is not asked
  about it. A client the server cannot identify this way is refused -
  see "Clients and Tools of Earlier Releases" in
  :doc:`/how-things-work/authentication/native`.
* A rank takes one connection at a time. A second connection for a
  rank that already has one - live, or waiting on the host's answer -
  is refused with ``PMIX_ERR_EXISTS``, and the host is not asked about
  it - a tool's as a client's. A client connection from a pid other
  than the one the rank's token is bound to is refused for its token
  first, with ``PMIX_ERR_INVALID_CRED``, whether or not the rank has a
  connection. A process the client started before
  it called ``PMIx_Init`` inherits its identity, and makes such a
  connection if it calls ``PMIx_Init`` too. One it starts afterwards
  inherits none: the client library takes the variables
  ``PMIx_server_setup_fork`` set out of the environment as it
  initializes (see :ref:`PMIx_Init(3) <man3-PMIx_Init>`). A rank whose
  earlier connection finalized, or was lost, can connect again.
* **A client of this release that execs is lost**: its connection is
  close-on-exec, so it closes in the exec, and the host is sent
  ``PMIX_ERR_LOST_CONNECTION`` at once, whether the process runs on or
  not (see `When a connection ends`_). The program it execs is a new
  process to the server. A client of an earlier release leaves its
  connection open across an exec: the rank stays connected until the
  program it exec'd exits, and that program cannot connect for the
  rank meanwhile.

A ``PMIX_USERID`` or ``PMIX_GRPID`` in a client's connection data is
ignored. The client's identity is the one the credential establishes.

**For a tool,** in addition:

* The uid the credential establishes replaces whatever uid the tool
  claimed. On the local socket, a gid the tool claims stands only if it
  is one of the tool's process's groups - those the kernel reports for
  the connection, or where it reports none, those the host registered
  for the tool's user (``PMIX_USER_GRPIDS``), or where it registered
  none, the effective gid the kernel reports; otherwise that effective
  gid replaces it. Over TCP, a gid the tool claims stands only if its
  user belongs to that group (see below); otherwise the tool is refused.
* A tool whose uid differs from the server's is refused unless the host
  started the server with ``PMIX_SERVER_ALLOW_FOREIGN_TOOLS`` - except a
  tool of root's, and a tool of the user the host named to
  :ref:`PMIx_server_init(3) <man3-PMIx_server_init>` as ``PMIX_USERID``,
  if it named one. A host that runs the server as root for one job's user,
  and names that user as ``PMIX_USERID``, therefore takes that user's
  tools without allowing tools of other users.
* A tool that says it is a registered client, or that joins a namespace
  the server already knows, must have that process's uid and gid.
* **A tool that names its own namespace never joins a job of the
  host's.** One naming a namespace the host registered, whose rank the
  host did not register for it, is refused with ``PMIX_ERR_EXISTS`` -
  and so is one whose namespace the host registers while it decides on
  the tool, even with no processes in it yet: the namespace is taken to
  be a job of the host's that took the name meanwhile. **So do not
  register a self-named tool's namespace while deciding on it**; the
  tool library sets the well-known job values (job size, local rank,
  hostname) for itself. A host that registers the name in full after
  accepting the tool takes the name back: the tool's namespace and data
  go, its connections are closed, and the host's job is built fresh. A
  tool the host names may join the namespace the host registers for it.
* **Refuse a self-started tool whose name you could give a job of your
  own.** The server knows only the jobs you have registered so far, so it
  cannot tell which names are yours. A tool naming a namespace of your
  own naming scheme that you have not handed out must be refused with
  ``PMIX_ERR_EXISTS`` in ``tool_connected2``. Otherwise the tool holds a
  name you may later give a job, and registering that job takes the name
  back from a tool that is running.
* **A tool that names a namespace but no valid rank keeps the namespace,
  and the server gives it a rank.** Such a tool sends
  ``PMIX_RANK_WILDCARD``, ``PMIX_RANK_UNDEF`` or ``PMIX_RANK_INVALID``
  as its rank - a caller gave ``PMIx_tool_init`` that value as
  ``PMIX_TOOL_RANK``, say - and the same goes for a launcher and a
  scheduler. When the tool's turn comes, the server gives it the lowest
  rank of that namespace that no process has and no tool waiting ahead
  of it holds: rank 0 in a namespace that is new. The host is asked
  about it as about any tool that named itself, with that namespace and
  rank in ``PMIX_NSPACE`` and ``PMIX_RANK``; it does not choose the
  rank, and a name it returns is not used. Things to know:

  - **A namespace that is the host's is refused.** One the host
    registered - a job of the host's - is refused with
    ``PMIX_ERR_EXISTS`` before the host is asked, and so is a tool-client
    (a tool whose environment named it) that sends no valid rank in such
    a namespace. A namespace another user's tools hold is refused as for
    any tool.
  - **A tool of this release reads its rank back**, and from then on
    knows itself by it: ``PMIx_tool_init`` and
    ``PMIx_tool_attach_to_server`` return it.
  - **A tool of an earlier release does not.** It cannot read the rank,
    so it is not sent one. The server and the host know it by the rank
    the server gave it; the tool still knows itself by the rank it sent.
    Nothing can be done about this from the server's side.
  - **A tool-client of an earlier release** - one whose environment held
    a namespace but no valid rank - is not one of the ranks the host
    registered, so it is taken as a tool that named itself, under the
    same rules.
* A tool joining a rank that already has a connection is refused with
  ``PMIX_ERR_EXISTS``, as a client is. A tool that execs is lost, as a
  client is - the host is sent ``PMIX_ERR_LOST_CONNECTION`` - and if its
  new program initializes, it connects as a new tool, which the host is asked about, under the same name if it
  names one.
* A tool that took its namespace and rank from its environment - one
  started from a job script, which inherits the script's - and is
  refused that way connects again as a tool that needs an identity.
  **The host must then give it one**: such a tool arrives at
  ``tool_connected2`` with no ``PMIX_NSPACE``. A tool of an earlier
  release does not connect again; its ``PMIx_tool_init`` fails with
  ``PMIX_ERR_EXISTS``.
* A tool of an earlier release with the server's address in its
  environment but no namespace and rank also arrives at
  ``tool_connected2`` with no ``PMIX_NSPACE``, and must be given an
  identity in the same way. The tool is not told the name it was given.
* A scheduler given no namespace and rank arrives at
  ``tool_connected2`` with no ``PMIX_NSPACE`` too, and must be given an
  identity: one of this release asks for one and is told it, as a tool
  is; one of an earlier release (v4.2 on) is not told the name it was
  given.
* While tools wait for the host's decision, at most
  ``ptl_base_max_pending_connections`` of them may wait at once, and a
  tool of a uid other than the server's, root's and the ``PMIX_USERID``
  the host gave ``PMIx_server_init`` may have at most a quarter of that
  number waiting (at least one). Tools of all such users together may
  have at most three quarters of it waiting: the last quarter is kept
  for tools of the server's user, root and that ``PMIX_USERID``, so that
  tools of other users cannot keep them out. A tool beyond any of these
  limits is refused with ``PMIX_ERR_OUT_OF_RESOURCE``, and the host is
  not asked about it.
* **The host decides on one tool of a name at a time.** A tool that
  brings its own namespace and rank waits while the host decides on a
  tool of that name, so the host never decides on two tools for one
  name at once. Once it accepts a tool, any waiting tool of the same
  name is refused without the host being asked. Tools of other names,
  and tools that need an identity, are put to the host together: the
  host must keep the names it gives unique, and a tool it gives a name
  that a tool has taken for itself meanwhile is refused with
  ``PMIX_ERR_EXISTS`` once the host accepts it - the host is then sent
  the notice described below.

When a tool connects over TCP, for which the kernel reports no gid -
unless it is the server's own user claiming the server's own gid - the
server checks whether the tool's user belongs to the gid it claims in the
system's user and group database (``getpwuid_r`` and ``getgrouplist``);
root belongs to every group without a lookup. A tool on the local socket
is never checked this way: its gid is decided from its process's groups,
as above. The check runs on
the server's progress thread, before the host is asked about the tool,
and waits for the database to answer - which, for a directory service,
may mean a network round trip. The answer is every group the database
lists the user in, and it is kept for 60 seconds for that uid, for up to
256 uids; when all 256 are in use, the least recently used is dropped. A
claim of any gid for a uid that is kept is answered from it. A lookup
that fails, rather than answering, is not kept. Repeated connections of
one user therefore consult the database at most once a minute, whatever
gids they claim.

A connection that fails any of these checks is sent a status saying
why, and closed. The host is not told about it.


What the host is told
---------------------

A connection that passes reaches the host through one up-call. Until
the host answers, the process waits.

**A client** arrives at
:ref:`client_connected2 <man5-pmix_server_module_t-client_connected2>`.
The host receives:

* the client's process ID (namespace and rank), as its ``proc``
  argument;
* ``PMIX_USERID`` and ``PMIX_GRPID`` - the uid and gid PMIx established
  for the connection, which it has checked against the registration;
* ``PMIX_CRED_TYPE`` - the name of the security component that
  established them;
* ``PMIX_IDENTITY_FROM_KERNEL`` - true if the kernel reported that uid
  and gid, for a connection on the local socket; false for a client of
  an earlier release, which connects over TCP. A host that will act on
  nothing less than the kernel's word can refuse on it;
* ``PMIX_PROC_PID`` - the client's process ID on the node. On the
  local socket it is the pid the kernel reports for the connection, in
  the host's own process-ID namespace; where the kernel reports none,
  the host is given none. Over TCP - a client of an earlier release -
  it is the pid of the process the server found holding the connection
  as it connected, also in the host's namespace. The same pid is given
  as ``PMIX_REQUESTOR_PID``, as on every up-call made for a requester;
* ``PMIX_REALUID`` and ``PMIX_REALGID``, if the client's library sent
  them.

**A tool** arrives at
:ref:`tool_connected2 <man5-pmix_server_module_t-tool_connected2>`. The host receives everything
the tool sent, with these replaced by values PMIx established:
``PMIX_USERID`` and ``PMIX_GRPID``, ``PMIX_CRED_TYPE``,
``PMIX_IDENTITY_FROM_KERNEL``, and ``PMIX_VERSION_INFO``; and
``PMIX_PROC_PID`` and ``PMIX_REQUESTOR_PID``, as for a client |mdash|
never the pid the tool sent; a tool of an earlier release whose process
the server may not look for (see "Clients and Tools of Earlier
Releases" in :doc:`/how-things-work/authentication/native`) is given
none. ``PMIX_NSPACE`` and ``PMIX_RANK`` are the name the tool connected
with - with the rank the server gave it, if it named none (above) - and
are absent for a tool the host is to name.

**The tool's role comes from the server too.** The server records a
tool's role - tool, launcher or scheduler - from the kind of connection
the tool made, and tells the host that role: ``PMIX_LAUNCHER`` (true)
for a launcher, ``PMIX_SERVER_SCHEDULER`` (true) for a scheduler, once
each, and neither for a plain tool. Any ``PMIX_LAUNCHER`` or
``PMIX_SERVER_SCHEDULER`` the tool put in its own info is dropped, so
the host and the server always agree on the role. This matters
because a tool's own info can disagree with how it connected: a plain
tool that passes ``PMIX_SERVER_SCHEDULER`` to
``PMIx_tool_attach_to_server`` - where it describes a server the tool
hosts, not the tool - connects as a plain tool, and the host is not
told it is a scheduler. The role is still the tool's choice: decide
whether its user may have it. ``PMIX_SERVER_SYS_CONTROLLER`` has no
kind of connection of its own, and is passed on as the tool sent it.

The rest is passed on as the tool sent it: ``PMIX_REALUID`` and
``PMIX_REALGID``, which the tool's PMIx library obtains from the
operating system, and ``PMIX_CMD_LINE``.

Both are also given ``PMIX_TIMEOUT``: the number of seconds the host is
asked to answer within. It is what the process has left of the time
it waits for the reply - the server's ``ptl_base_handshake_wait_time``,
less any time it has already spent waiting for this reply, behind a
tool of its name, say - and is absent when that wait is unbounded. A
process with none left is refused with ``PMIX_ERR_TIMEOUT``, and the
host is not asked.

The deprecated forms, ``client_connected`` and ``tool_connected``, are
called only when the newer form is ``NULL``. ``client_connected``
receives no information about the client beyond its process ID.


What the host is expected to check
----------------------------------

PMIx cannot know which processes the host meant to start, or which
tools the site allows. The host does. Before accepting a connection, a
host should check at least:

**For a client:**

* that it started a process with this namespace and rank;
* that ``PMIX_PROC_PID`` is the pid of the process it started with
  that identity, or of a process descended from it: a script the host
  started may run the client as its child. The host knows the pids of
  the processes it launched; PMIx does not.

**For a tool:**

* that the tool's user may use this server at all;
* that what the tool asks to be - a launcher, a scheduler, a debugger
  attaching to a job - is something that user is allowed to be.

**For a tool on a client's rank** - the tool a script started, which took
the rank from its environment - the pid check is the same as for a client.

PRRTE, the reference host, makes all of these checks. It compares the pid
wherever PMIx gives it one, and records that of a singleton, which it did
not start.

To reject a connection:

* return an error from ``client_connected2`` or ``tool_connected2``; or
* return ``PMIX_SUCCESS`` and later call the callback with an error.

``tool_connected2`` must return ``PMIX_SUCCESS`` to accept: the tool's
assigned identity can only come back through the callback.

**Answer within** ``PMIX_TIMEOUT``. A host that cannot decide in time
should answer no. The server waits a little longer, then refuses the
process with ``PMIX_ERR_TIMEOUT``. The host still owes its answer -
the callback's ``cbdata`` stays valid until it gives it - and until it
does, the process's name stays held. A slow answer for a tool also
delays every tool behind it.

**Always answer, in the end.** The server keeps its record of a
connection it asked about, with everything the process sent, until the
host answers or the server is finalized. It neither limits nor reports
how many it is keeping, so a host that loses requests without answering
them makes the server grow by one record for each.

A server finalized before the host has answered refuses the process with
``PMIX_ERR_UNREACH``. The host may still call the callback afterwards,
once, as for any other answer; it does nothing but release the ``cbdata``.

**A yes does not always stand.** The server may be unable to complete
a connection the host accepted:

* the yes came after the server stopped waiting;
* the process went away while the host decided;
* the host deregistered the client, its job, or the tool's rank while
  it decided.

The host is then sent a ``PMIX_ERR_LOST_CONNECTION`` event naming the
process, as for any process that leaves without finalizing (see
`When a connection ends`_), and should release what it recorded for it.

A host that provides neither connection up-call accepts every client
PMIx accepts. Tools that need an identity assigned are then refused.


When a connection ends
----------------------

* **A client or tool that finalizes** reaches the host through
  :ref:`client_finalized <man5-pmix_server_module_t-client_finalized>`.
  For a tool, ``server_object`` is ``NULL``.
* **A connection that closes without a finalize** - a process that
  died, a tool that disconnected, or a tool's connection to a server
  other than the one it finalized with - raises
  ``PMIX_ERR_LOST_CONNECTION`` naming the process. It goes only to the
  event handlers the host registered in its own process with
  :ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`,
  not to clients or tools. For a client that registered paths for
  cleanup, it comes after they have been removed, or once that has taken
  longer than the ``runas_timeout`` MCA parameter, so that a process
  started in its place does not find them.
* **A process the host accepted that never became connected** raises
  the same event (see `What the host is expected to check`_). It is not
  raised when another connection has the process's name by then, since
  it would name that connection.
* **A process of this release that execs** raises the same event, at
  once: its connection closes in the exec.

A client is the host's child, so the host sees it end anyway. A tool
the host did not start is not, and the lost-connection event is the
only notice that it left. **A host that accepts such tools should
register a handler for** ``PMIX_ERR_LOST_CONNECTION`` and release what
it holds for the tool when the event names it. PRRTE does.

A tool that disconnects is treated as gone: neither PMIx nor the host
can tell when it later ends, so its state is released at once. If it
connects again, it arrives as a new tool.

See :doc:`/how-things-work/connections` for everything the server does
when a connection ends.


Authentication methods
----------------------

The ``psec`` framework does the authentication. Two components exist:

.. list-table::
   :header-rows: 1
   :widths: 14 46 40

   * - Component
     - How it establishes the peer's uid and gid
     - Availability
   * - ``native``
     - Takes the uid and gid the kernel reports for a connection on the
       local socket. Over TCP, asks the server's own kernel who owns the
       peer's end of the connection.
     - Always built. The default.
   * - ``munge``
     - Decodes a credential issued by the MUNGE daemon.
     - Built only when configured ``--with-munge``. Preferred over
       ``native`` when present, and skipped at run time if the MUNGE
       daemon does not respond.

``munge`` decodes a credential on the server's progress thread, with a
synchronous call to the MUNGE daemon: while the daemon is slow to answer,
the server handles nothing else - no other connection, and no request
from a connected client. A credential a process of this release makes
for the local socket is restricted to the server's uid, which the kernel
names to it there (MUNGE's uid restriction). The credential carries no such
restriction over TCP - clients and tools of releases before v7.0 - nor
where the process runs in a user namespace, a container's for one, that
does not give the server's uid the same number as the namespace outside
it: the MUNGE daemon could take the number for another user's.

A server loads every component that is available and permitted, and
uses for each peer the one that peer names. A server with no usable
component fails to start; it never accepts unauthenticated
connections.

From v7.0, ``native`` takes the peer's uid from the kernel rather than
from the peer. Over TCP, on a platform whose kernel keeps no table of TCP
connections, the peer is refused. A client or tool of a release earlier
than v7.0, which a server takes only with legacy clients enabled, presents
no connection token; the server finds the process holding its connection
and checks the rank's token in that process's environment instead (see
`What PMIx checks`_ above). For how it works, and what a container
needs for it, see :doc:`/how-things-work/authentication/native`. For a
survey of methods for authenticating a peer in a container, see
:doc:`/how-things-work/authentication/methods`.

.. note:: The search for a peer's process described on this page applies
   only to clients and tools of releases before v7.0, and only in a build
   configured with ``--enable-legacy-clients`` with legacy clients turned
   on. A client or tool of v7.0 or later connects over the local socket,
   where the kernel identifies it at no cost; none of these searches,
   limits or delays apply to it. They are not part of how PMIx connects
   its own peers, and they go away entirely once a site no longer runs
   earlier releases.

What a system administrator can control is on
:ref:`label-sysadmin-authentication`.


Credentials requested by applications
-------------------------------------

:ref:`PMIx_Get_credential(3) <man3-PMIx_Get_credential>` and
:ref:`PMIx_Validate_credential(3) <man3-PMIx_Validate_credential>` let
an application obtain and check credentials of its own - for example,
to authenticate to another service. For a client connected to a server,
these are the host's job. PMIx passes the request to the host's
``get_credential`` or ``validate_credential`` up-call, with the
requester's identity. If the host does not provide the up-call, the
client receives ``PMIX_ERR_NOT_SUPPORTED``.
