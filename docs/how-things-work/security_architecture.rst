.. _label-security-architecture:

Security Architecture
=====================

PMIx decides who may connect to a server, and what a connected process
may see and do, in layers. Each layer answers one question, using facts
the layer before it established, and a connection or request that fails
at one layer never reaches the next.

This page walks through the layers from end to end. The details of each
are on other pages, which it links to:

* :doc:`connections` - every step of a connection, with its messages,
  limits, and errors
* :doc:`authentication/index` - how each method learns a peer's identity
* :doc:`/hosts/connections` - what a host is told, and must check, as a
  process connects
* :doc:`/hosts/authorization` - what a host is told, and must check, with
  each operation
* :doc:`/hosts/access-control` - the access rule, and everywhere it is
  applied
* :ref:`label-sysadmin-authentication` and
  :ref:`label-settings-matrix-auth` - the controls a site has

To report a suspected security issue, see :doc:`/security`.


The layers at a glance
----------------------

.. code-block:: text

     client, tool, launcher, or server
                  |
                  v
   +-----------------------------------+
   | 0. Transport                      |  Can this process reach the
   |    socket permissions, limits,    |  server, and speak to it?
   |    versions                       |
   +-----------------------------------+
                  |  a connection
                  v
   +-----------------------------------+
   | 1. Authentication (psec)          |  What user and group is it?
   |    native, munge                  |
   +-----------------------------------+
                  |  uid, gid, groups, pid
                  v
   +-----------------------------------+
   | 2. Registration                   |  Is it the process the host
   |    namespace, client, resources,  |  said to expect?
   |    token                          |
   +-----------------------------------+
                  |  identity + namespace and rank
                  v
   +-----------------------------------+
   | 3. Host                           |  Does the host accept it?
   |    client_connected2,             |
   |    tool_connected2                |
   +-----------------------------------+
                  |  connected
                  v
   +-----------------------------------+
   | 4. Authorization                  |  May it have this data, or
   |    access rule, up-calls          |  perform this operation?
   +-----------------------------------+

Layers 0 through 3 run once, as a process connects. Layer 4 runs on every
request the process makes afterwards.

Four principles hold throughout:

* **A stated identity is never taken as it is.** What a process says
  about itself is compared with, or replaced by, what the kernel, the
  security component, or the host's registration says.
* **Nothing is done for a peer until it is authenticated.** Until its
  credential has been validated, the server records nothing about the
  peer and asks the host nothing.
* **PMIx's checks are a triage; the host is the final arbiter.** PMIx
  refuses what it can tell is invalid. Whether to accept what remains is
  policy, and policy belongs to the host.
* **What cannot be established is refused.** A lookup that fails is not
  replaced by the peer's own claim.

The host itself is not governed by any of this. It embeds the server
library, supplies the registrations the library checks against, and is
the authority for its own operations.


Layer 0: Transport
------------------

The first question is whether a process can reach the server at all.

* **The local socket.** Processes of PMIx v7.0 and later connect over an
  ``AF_UNIX`` socket. It is created with mode ``0600`` in a directory of
  mode ``0700``, both owned by the server's user, so by default the file
  system itself admits only that user and root. A host widens this with
  ``PMIX_SOCKET_MODE``, ``PMIX_USERID`` and ``PMIX_GRPID`` when it calls
  ``PMIx_server_init``. See :ref:`label-settings-matrix-socket`.
* **TCP** exists only for processes of releases before v7.0, and only
  where the build and the server's settings both enable it. The listener
  is on a loopback interface.
* **No connections between hosts.** A peer whose address is not one of
  this host's is refused with ``PMIX_ERR_NO_PERMISSIONS`` before any
  credential is read.
* **Limits.** The connection request must arrive within a time limit and
  fit within a size limit, so a peer that stalls does not hold up the
  server.
* **Kind and version.** The peer must say what kind of process it is, and
  must be of a release the server takes: v7.0 and later, or v2.1 and
  later where legacy clients are enabled.

The check runs in the other direction too. Before a v7 client or tool
sends anything of its own, it asks the kernel who is running the server
at the other end of the socket. A client compares the answer with the
server its launcher named in ``PMIX_SERVER_LOCAL_URI``. A tool accepts a
server of its own user, or one it was told to accept with
``PMIX_SERVER_UID`` or ``ptl_base_server_access``. See "Checking the
server" in :doc:`connections`.


Layer 1: Authentication (psec)
------------------------------

The ``psec`` framework settles **who the process runs as**: its user ID
and group ID.

**Choosing the component.** The peer offers the security components it
has, and the server chooses the one of highest priority that it has
loaded too. A process therefore cannot use a method the server does not
offer. A server with no ``psec`` component fails to start: there is no
unauthenticated mode.

Each component supplies two functions that matter here. The peer calls
``create_cred`` to make its credential. The server calls
``validate_cred`` to check it.

.. list-table::
   :header-rows: 1
   :widths: 14 38 48

   * - Component
     - The credential
     - What validating it does
   * - ``native``
     - The effective uid and gid the peer states
     - Asks the **kernel** who is at the other end of the connection, and
       settles the identity from its answer. The credential alone is never
       enough: with no connection to ask the kernel about, it is refused
   * - ``munge``
     - A credential the MUNGE daemon encoded for the peer. On the local
       socket it is made for the server's user alone to decode
     - Decodes it through the MUNGE daemon. The uid and gid the daemon
       reports must be the ones the peer stated

**What the kernel supplies.** On the local socket, whichever component is
chosen, the server also reads from the connection itself:

* the peer's effective uid and gid;
* its process ID, as numbered in the server's own process-ID namespace;
* the groups the process belongs to, where the platform reports them
  (Linux and, up to 16 groups, macOS and FreeBSD).

These describe the process as it connected, and the server keeps them for
as long as the connection lasts.

**Settling the identity.** What becomes of a difference between what the
peer stated and what was found depends on whether the host has said who
the process should be:

.. list-table::
   :header-rows: 1
   :widths: 24 38 38

   * -
     - A client the host registered
     - A tool that names itself
   * - uid
     - Must be the registered one, or the connection is refused
     - The one found replaces the one stated
   * - gid
     - Must be the registered one, or the connection is refused
     - The one stated stands if the process belongs to that group;
       otherwise the effective gid the kernel reports replaces it

The outcome of this layer is a uid, a gid, the name of the component that
settled them (``PMIX_CRED_TYPE``), and, where the kernel gives them, a pid
and a list of groups. Everything after this point uses these, never what
the peer stated. See :doc:`authentication/native` for each lookup and
what each platform provides.


Layer 2: Registration
---------------------

Layer 1 says which user a process belongs to. It cannot say whether the
process is *the one* the host started as a given rank. That comes from
what the host registered before it started the process.

What each registration contributes
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 30 36 34

   * - The host calls
     - And provides
     - Which is used to
   * - :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`
     - The namespace; the job's owner (``PMIX_USERID``, ``PMIX_GRPID``);
       who else may access the job (``PMIX_ACCESS_PERMISSIONS``); the
       owner's groups (``PMIX_USER_GRPIDS``)
     - Refuse a client of a namespace the server does not know. Decide
       access to the job, in layer 4
   * - :ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>`
     - Each local rank, with its uid and gid
     - Refuse a rank the host did not register, or one whose user or group
       is not the registered one
   * - :ref:`PMIx_server_setup_fork(3) <man3-PMIx_server_setup_fork>`
     - The environment the rank is to be started with, to which PMIx adds
       a **connection token** made for that rank
     - Tell the process the host prepared from any other process of the
       same user
   * - :ref:`PMIx_server_register_resources(3) <man3-PMIx_server_register_resources>`
     - ``PMIX_USERID`` with the groups that user belongs to
       (``PMIX_USER_GRPIDS``, or one ``PMIX_GRPID``)
     - Judge access by group for a user who owns no job here, where the
       kernel gives no list of groups

The last of these is optional, and plays no part in accepting a client. It
supplies groups where the kernel cannot: on a platform that reports no
list, for a peer connected over TCP, and for a request the host relays
from another node. Its use is described under `Where a requester's groups
come from`_.

One job belongs to one user and one group. Registering a client with
another, or naming an owner that differs from the clients already
registered, fails with ``PMIX_ERR_BAD_PARAM``.

Checking a client
^^^^^^^^^^^^^^^^^

The server compares what it established in layer 1 with what was
registered:

#. **The namespace** is one the host registered in full with this server,
   and **the rank** is one it registered as a client here.
   ``PMIX_ERR_INVALID_CRED`` otherwise.
#. **The uid and gid** are the registered ones. On the local socket the
   kernel's answer is compared *before* the credential is validated, and
   whichever component is in use, so a mismatch is found at once; the
   component then settles the identity as above.
#. **The token** the process presents is the one made for that rank.
   ``PMIX_ERR_INVALID_CRED`` if it is missing or is another.
#. **The process** is the one the token is bound to. The first client
   connection accepted with a token binds it to the pid the kernel
   reports. From then on the rank can disconnect and connect again, but
   only from that process.
#. **The rank has no other connection**, live or waiting on the host.
   ``PMIX_ERR_EXISTS`` otherwise.

The token is 128 random bits. A v7 client removes it from its environment
as ``PMIx_Init`` begins, so the processes it starts afterwards do not
inherit it. Preparing the rank again replaces the token, registering the
rank again releases it from its pid, and deregistering the rank discards
it.

Checking a tool
^^^^^^^^^^^^^^^

Nobody registers most tools, so there is less to compare with. The checks
are on what the server will allow:

* The host must have enabled tools (``PMIX_SERVER_TOOL_SUPPORT``).
* A tool of another user is refused unless the host allows it with
  ``PMIX_SERVER_ALLOW_FOREIGN_TOOLS``. Root, the server's own user, and
  the user the host named to ``PMIx_server_init`` are exempt.
* The number of tools waiting on the host is limited, and part of the
  limit is kept for the server's own user and root.
* A tool that says it is a rank the host registered is held to that
  registration - uid, gid, and token.
* A tool that names itself cannot take a namespace the host registered,
  or join one held by tools of another user or group.

A **server** that connects to another server - a launcher to the system's
resource manager, for instance - connects as a tool, and is treated as
one throughout.


Layer 3: The host's decision
----------------------------

A connection that has passed every check above is put to the host, which
alone knows what it meant to start and whom the site allows. The process
waits until the host answers.

What the host is told
^^^^^^^^^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 34 33 33

   * - Information
     - Client (:ref:`client_connected2 <man5-pmix_server_module_t-client_connected2>`)
     - Tool or server (:ref:`tool_connected2 <man5-pmix_server_module_t-tool_connected2>`)
   * - Namespace and rank
     - The ``proc`` argument, and the ``server_object`` the host
       registered for it
     - ``PMIX_NSPACE`` and ``PMIX_RANK``; absent if the host is to assign
       them
   * - ``PMIX_USERID``, ``PMIX_GRPID``
     - Settled in layer 1, equal to the registration
     - Settled in layer 1
   * - ``PMIX_CRED_TYPE``
     - The component that settled them
     - The same
   * - ``PMIX_IDENTITY_FROM_KERNEL``
     - Whether the kernel reported them, for the local socket; false for
       a process of a release before v7.0
     - The same
   * - ``PMIX_PROC_PID``
     - The kernel's pid for the process, and again as
       ``PMIX_REQUESTOR_PID``; absent if there is none
     - The same
   * - Role
     - \-
     - ``PMIX_LAUNCHER`` or ``PMIX_SERVER_SCHEDULER``, from the kind of
       connection it made
   * - ``PMIX_VERSION_INFO``
     - Only for a client of a release before v7.0
     - Always
   * - ``PMIX_TIMEOUT``
     - The seconds the host has to answer; absent if unlimited
     - The same
   * - As the process sent it, **not checked**
     - ``PMIX_REALUID``, ``PMIX_REALGID``
     - Those two, ``PMIX_CMD_LINE``, and the rest of what the tool passed
       to ``PMIx_tool_init``

Any of the checked items the process put in its own information is
dropped first. The connection token is never passed up.

What the host must do
^^^^^^^^^^^^^^^^^^^^^

**For a client:**

* Check that it started a process as this namespace and rank.
* Check that ``PMIX_PROC_PID`` is the process it started. Only the host
  knows the pids it launched.

**For a tool or server:**

* Check that this user may use this server at all.
* Check that this user may have the role asked for. The role is the
  tool's choice; the server only reports it.
* Assign a unique namespace and rank if none was given, and refuse a
  tool-chosen namespace the host might later give to a job of its own.

**For both:** record the identity, answer once and within
``PMIX_TIMEOUT``, and handle ``PMIX_ERR_LOST_CONNECTION``, which reports a
process that left without finalizing or that could not be connected after
the host accepted it.

**A host that provides neither up-call skips this layer.** Clients that
passed layer 2 are then accepted, and so are tools that name themselves.
Tools that need an identity are refused. PRRTE makes all of the checks
above. See :doc:`/hosts/connections`.


Layer 4: Using the identity
---------------------------

Once the host accepts it, the process is connected, and what layers 1 and
2 established stays with the connection. The process does not state its
identity again, and cannot change it: the connection *is* its identity.
The server uses it in two ways. It applies the access rule to what it does
itself, and tells the host who is asking for everything else.

How access is set
^^^^^^^^^^^^^^^^^

Access is granted by job. A job has an **owner**, a user and a group,
which the host names when it registers the namespace. If it names none,
the owner is the user the job's clients were registered as, or failing
that the server's own user. Only the owner has access by default.

The owner may widen that as the job starts, by passing
``PMIX_ACCESS_PERMISSIONS`` to ``PMIx_Spawn`` with lists of users
(``PMIX_ACCESS_USERIDS``) and groups (``PMIX_ACCESS_GRPIDS``). The host
carries the list with the job and gives it to PMIx on each node where it
registers the job.

The access rule
^^^^^^^^^^^^^^^

A requester may access a job if **any** of these is true, and otherwise
gets ``PMIX_ERR_NO_PERMISSIONS``:

#. its uid is 0;
#. its uid is the server's own effective uid;
#. its uid is the job owner's;
#. its uid is in the job's access list;
#. one of its groups is in the job's access list.

A process always has access to its own job, and anyone may read the
server's own namespace, which describes the server rather than a job.

Where a requester's groups come from
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The fifth test uses the first of these that is available:

#. the groups the kernel reported for *that process* as it connected;
#. the groups the host registered for its *user*, with
   ``PMIx_server_register_nspace`` for a job's owner or
   ``PMIx_server_register_resources`` for anyone else;
#. the one group the connection was settled with.

What PMIx checks itself
^^^^^^^^^^^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 34 66

   * - Request
     - Check
   * - ``PMIx_Get`` of another job's data
     - The rule, for the target job
   * - ``PMIx_Get`` of data held on another node
     - The rule, applied **by the server that holds the data**, to the
       identity the requester's server established. The requester's server
       keeps a copy, and remembers whom it was approved for
   * - ``PMIx_Query_info``, ``PMIx_Resolve_peers``,
       ``PMIx_Resolve_nodes``
     - The rule, for each job named. An answer that covers every job
       leaves out those the requester may not access
   * - ``PMIx_Process_monitor`` on this node
     - The rule, for each target process's job. A target given as a pid
       must belong to the requester
   * - Cleanup requested through ``PMIx_Job_control``
     - The rule, for each job named. The cleanup is done as the requester
   * - Events
     - An event reaches a process only if the user who raised it may
       access that process's job, or the process is in the event's source
       job
   * - Output of a spawned job
     - A subscription to the parent's output extends to the child only if
       the subscriber may access the child's job
   * - Fence, connect, disconnect, and group operations
     - The caller must be one of the participants it names
       (``PMIX_ERR_NOT_A_MEMBER``)

The identity also decides who owns what PMIx creates for a job. Output
files are written as the job's owner. The shared memory that holds a job's
data is never opened by name: the server hands each client a read-only
descriptor for it over the client's local socket (see :doc:`shmem3`).

What PMIx passes to the host
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

PMIx does not decide whether a requester may have an operation the host
performs. That covers spawning, allocating, signalling and terminating,
pulling output, sending stdin, publishing and looking up, logging, and
any query PMIx cannot answer. It tells the host who is asking, and the
host decides.

**Every up-call made for a client's or tool's request carries the
requester's uid and gid,** apart from the few listed at the end of this
section. This is not only for connections: PMIx adds them to each request,
every time, so a host never has to remember or look up who a process is.
They are the ones settled for the connection the
request came over. Whatever the requester put under these keys is removed
first:

* ``PMIX_USERID`` and ``PMIX_GRPID`` - the settled identity. This is what
  the host authorizes on.
* ``PMIX_REQUESTOR_PID`` - the kernel's pid, where there is one.

``PMIX_REQUESTED_GRPID`` is different: it is the group the requester asks
to have work charged to, and is passed on as a request. PMIx does not
check that the requester belongs to it, so the host must.

``publish`` carries the uid and gid but not the other two. The up-calls
that do not carry a uid and gid are these:

* ``fence_nb``, ``connect``, ``disconnect``, and ``group``, which are made
  for all of their participants rather than for one requester. PMIx has
  checked that each local caller is a participant.
* ``client_finalized``, ``deregister_events``, and the deprecated
  ``abort`` and ``client_connected``, which have no info array to put them
  in. Provide ``abort2`` and ``client_connected2`` in place of the last
  two.

:doc:`/hosts/authorization` lists what each up-call carries and what the
host must decide.

Requests that cross servers
^^^^^^^^^^^^^^^^^^^^^^^^^^^

A launcher or workflow manager may relay a request made by one of its own
clients. The server keeps the identity such a request carries only if the
connection it arrives on belongs to root or to the server's own user -
processes that can already act as the server can - and only if both the
uid and the gid are given. From any other peer the request is stamped with
that peer's own identity, and is judged as its own. A host that relays a
request must therefore pass on the identity its up-call gave it,
unchanged.


Legacy clients compared with v7 clients
---------------------------------------

A **legacy** process is one linked with a PMIx release from v2.1 to v6.x.
A server takes them only if it was built with ``--enable-legacy-clients``
and they are turned on with ``ptl_base_legacy_clients`` or
``PMIX_SERVER_LEGACY_PEERS``. Both are off by default. See
:ref:`label-settings-matrix-legacy`.

The layers are the same for both. The registration comparison, the
host's decision, the access rule, and the stamping of requests all apply
to a legacy process. What differs is **the evidence the first layers have
to work with**. Legacy processes connect over loopback TCP, and a TCP
connection does not carry the credentials of the process at its far end.
Their releases also know nothing of the connection token.

What the server knows
^^^^^^^^^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 18 38 44

   * - Fact
     - v7 process
     - Legacy process
   * - uid
     - Reported by the kernel for the socket
     - Looked up in the kernel's table of TCP connections
   * - gid
     - Reported by the kernel for the socket
     - **Not available.** The process states it. A client's must equal the
       registration; a tool's must be a group its user holds in the
       system's user and group database
   * - Other groups
     - Reported by the kernel for the process, where the platform supports
       it
     - **Not available.** The groups the host registered for the user are
       used, or else only the group it connected with
   * - pid
     - Reported by the kernel for the socket
     - **Not carried by the connection.** The server searches the owner's
       processes for the one holding the socket. The search can fail: it
       needs permission to look at those processes, and has a limit
   * - Token
     - Presented by the process, which removes it from its environment
     - **Never presented.** The server reads it from the environment of
       the process it found, where it stays for as long as that process
       runs
   * - Release
     - Implied: only v7 and later use the local socket
     - Stated by the process, and held to a wire format of that release

What that changes in each layer
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. list-table::
   :header-rows: 1
   :widths: 18 38 44

   * - Layer
     - v7 process
     - Legacy process
   * - Transport
     - File permissions decide who can open the socket
     - Any local process can open a connection to the port. Layer 0 checks
       only the address, limits, and version, and layer 1 becomes the
       first check of the user
   * - Server identity
     - Checked by the process before it sends anything
     - Not checked: earlier releases do not ask who the server is
   * - Authentication, ``native``
     - One kernel call gives uid, gid, and pid together
     - A table lookup gives the uid. The gid is a statement checked
       against other records
   * - Authentication, ``munge``
     - The credential can be decoded only by the server's user - except
       from a process in a user namespace that numbers that user
       differently from the namespace outside it, where it is not
       restricted
     - The credential is not restricted to one user
   * - Registration
     - The kernel's uid **and** gid are compared with the registration
     - The kernel's uid and the *stated* gid are compared with it
   * - Token
     - Shows that the process was given the token. Bound to the kernel's
       pid
     - Shows that the process holding the socket was started with the
       token. Bound to that pid and its start time, because the token
       stays readable in the environment
   * - Host
     - Has the kernel's pid to compare with the one it launched, on
       platforms that report it
     - Has the pid the search found. A tool that names no rank may be
       accepted with none. ``PMIX_VERSION_INFO`` identifies a legacy
       client, so a host can apply a different policy to one
   * - Access rule
     - Group tests use the process's own groups
     - Group tests are only as complete as the groups the host registered.
       With none, just one group is tested
   * - Job data
     - Can be shared through read-only descriptors passed over the socket
     - Copied over the connection (``gds/hash``). A TCP connection cannot
       pass a descriptor
   * - Exec
     - The connection closes, and the host is told
     - The connection stays open in the program that was exec'd

What it means in practice
^^^^^^^^^^^^^^^^^^^^^^^^^

* **The user is reliably known for both.** Neither kind of process can
  connect as a user other than its own, because the uid comes from the
  kernel each time.
* **The group is weaker for legacy processes.** For a v7 process it is a
  fact about the process. For a legacy process it is a statement
  consistent with the host's registration or the system's database. A host
  that grants access by group to legacy processes should register its
  users' groups with ``PMIX_USER_GRPIDS``.
* **Telling apart two processes of one user is weaker for legacy
  processes.** It rests on a search and on an environment that other
  processes of that user can read, rather than on the socket itself. The
  host's check of ``PMIX_PROC_PID`` matters more here.
* **Legacy processes cost more.** Each client is searched for, one at a
  time, on a thread kept for that purpose. A server that is not root can
  identify only processes it may look at, so in general only those of its
  own user.
* **Fewer platforms are covered.** The search exists on Linux and macOS.
  A server on any other platform refuses legacy processes.
* **Enabling them affects only them.** v7 processes still use the local
  socket, with every check described above. But the server then has a TCP
  listener it otherwise would not.

**Recommendation.** Leave legacy support off unless a site has
applications or containers that need it, and turn it off once they are
gone. Where it is needed, register users' groups, compare
``PMIX_PROC_PID`` with the pid launched, and give each job's owner
explicitly.

A v7 client or tool can also be built to reach a *server* of an earlier
release (``--enable-legacy-servers``). What protects the server is then
whatever that release implements, not what this page describes.


Who is responsible for what
---------------------------

.. list-table::
   :header-rows: 1
   :widths: 20 80

   * - Party
     - Responsibility
   * - The kernel
     - Says which user, groups, and process are at the other end of a
       socket, and enforces the permissions on it
   * - PMIx
     - Authenticates every connection, holds clients to their
       registration, applies the access rule to what it answers or does
       itself, and puts a verified identity on every request it passes up
   * - The host
     - Registers jobs, owners, access lists, and clients correctly;
       accepts or refuses each connection; authorizes every operation
       passed up to it; carries identities between its own daemons
       unchanged, over links it secures itself
   * - The administrator
     - Chooses the authentication components and whether legacy processes
       are taken, and protects the PMIx installation and its parameter
       files
   * - The user
     - Chooses who else may access a job
