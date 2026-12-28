Schedulers and PMIx v7
======================

For developers of system schedulers (workload managers) that use PMIx:
a scheduler that embeds the PMIx server library and declares itself the
system scheduler (``PMIX_SERVER_SCHEDULER``), so that runtime
environments - a DVM such as PRRTE's ``prte``, say - attach to it and
pass on their users' requests.

A scheduler is a host environment, so everything on :doc:`hosts`
applies to it. This page collects what matters most to a scheduler, and
adds the parts only a scheduler meets: being found by the runtimes that
attach to it, accepting them, and judging the requests they relay. How
the scheduler integration works is in
:doc:`/how-things-work/schedulers/index`.


How a scheduler fits
--------------------

A runtime environment attaches to the scheduler as a tool, with
``PMIX_CONNECT_TO_SCHEDULER``. It then uses that connection for two
things:

* **its own business with the scheduler** - for example, telling it
  that a session has ended;
* **its users' requests**, which it relays: an allocation request
  (``PMIx_Allocation_request``, the ``allocate`` up-call), a session
  control request (``PMIx_Session_control``, ``session_control``), a
  resource block (``PMIx_Resource_block``, ``resource_block``), a
  query, or a fabric request.

The second is where v7 changes the most: what a request tells the
scheduler about who made it. See `Who is asking`_.


Runtimes connect only on the scheduler's node
---------------------------------------------

**What changed.** PMIx messaging is node-local. A tool - and an
attaching runtime is a tool to the scheduler - connects only to a PMIx
server on its own node. Connections from other nodes are gone, and a
server that asks for them (``PMIX_SERVER_REMOTE_CONNECTIONS``) fails
to start.

**What it means.** A runtime attaches to a scheduler server on the node
it runs on. It looks for ``pmix.sched.<hostname>``, named for its own
node. A scheduler that serves runtimes on other nodes runs a PMIx
server on each of those nodes - an agent - and carries requests between
its agents and its core over its own transport, as resource managers
always have for their clients.


Being found
-----------

**Ask for tool support** (``PMIX_SERVER_TOOL_SUPPORT``) at
``PMIx_server_init``. Without it, no runtime can attach.

**Where the scheduler's rendezvous file goes.** The scheduler writes
``pmix.sched.<hostname>``:

* in the system temporary directory, if the host names one
  (``PMIX_SYSTEM_TMPDIR``);
* else in ``/run/pmix``, when the scheduler runs as root;
* else in its own user's directory, ``<tmpdir>/pmix-user.<uid>/``.

**Where a runtime looks.** A runtime looking for the scheduler tries, in
order, the system temporary directory it was given, ``/run/pmix``,
``/var/run/pmix``, root's and its own user's directories, and the
directories of the users its ``ptl_base_server_access`` parameter
names - root's places (``/run/pmix``, ``/var/run/pmix`` and root's
directory) only when it runs as root or names uid 0 in
``PMIX_SERVER_UID``. With legacy servers on (``ptl_base_legacy_servers``), it also looks in the system temporary
directory, where a scheduler of an earlier release writes its file.

**What a runtime believes.** It uses a file only if it was written by
its own user or by a user ``ptl_base_server_access`` names - or by
root, when it names uid 0 in ``PMIX_SERVER_UID`` - and only if the
kernel confirms that the server behind the socket runs as the user who
wrote the file.

**So:**

* a scheduler running as each runtime's own user is found with no
  configuration;
* a scheduler running as root is found only by a runtime that names
  uid 0 in ``PMIX_SERVER_UID`` when it connects, or whose
  ``ptl_base_server_access`` names root;
* a scheduler running as a service account - ``sched``, say - is found
  only by runtimes that name its uid in ``PMIX_SERVER_UID`` when they
  connect, or whose PMIx parameters name that account:
  ``ptl_base_server_access = users=sched`` in the parameter file of
  each account a runtime runs as.

**Handing out the address yourself.** A TCP address for a v7 server is
refused (``PMIX_ERR_LOCAL_URI_REQUIRED``). ``PMIX_TCP_REPORT_URI`` set
to ``-`` or ``+`` now reports the local socket's address, which is the
one to give a runtime; ``tcp-`` and ``tcp+`` report the TCP address,
for runtimes of earlier releases.

**Use a short temporary directory.** The local socket lives under it,
and a socket path is limited to about 100 characters.


Accepting runtimes
------------------

**The local socket is owner-only.** The server takes, without being
told to, tools of root, of the scheduler's own user, and of the user
the host names as ``PMIX_USERID`` at ``PMIx_server_init``. Runtimes
usually run as other accounts - a user's own DVM, or a privileged
"backbone" DVM. To take them:

* pass ``PMIX_SERVER_ALLOW_FOREIGN_TOOLS`` at ``PMIx_server_init``;
* and widen the socket to them: ``PMIX_SOCKET_MODE``, with
  ``PMIX_USERID`` and ``PMIX_GRPID`` naming the socket's owner and
  group - for example, a group the runtimes' accounts belong to, with
  mode 0660. Connecting to a socket takes write permission on it.

**Decide in** ``tool_connected2``. It receives the runtime's verified
user and group, the authentication method, the kernel's pid for the
process, and ``PMIX_TIMEOUT``. Check:

* that this user may use the scheduler at all;
* that what the runtime asks to be is something that user may be. The
  role a tool connects in (``PMIX_LAUNCHER``, for instance) is its own
  claim. The server tells you that role from the way the tool connected,
  and drops any copy the tool put in its own info, so what you are told
  is the role the server records for it.

Answer once, within the timeout. A runtime may arrive with no namespace:
assign one, and keep the names you assign unique. One that arrives with a
namespace and a rank the server gave it - it named the namespace and no
valid rank - keeps them: the name you return is not used. See
:doc:`/hosts/connections`.

**Handle** ``PMIX_ERR_LOST_CONNECTION``. It is raised for a runtime
that leaves without finalizing, so the scheduler can act on the
sessions and requests it held.

**Runtimes of earlier releases.** A runtime linked to a PMIx release
before v7 connects over TCP, on loopback only, and only to a server set
up to take legacy clients: PMIx configured with
``--enable-legacy-clients``, and either the host's
``PMIX_SERVER_LEGACY_PEERS`` or the site's ``ptl_base_legacy_clients``.
Without both, it is refused.


Who is asking
-------------

**What changed.**

* ``PMIX_USERID`` and ``PMIX_GRPID`` in an up-call describe the process
  that made the request, as the server it connected to established them.
  A runtime relaying a request for one of its users passes them on
  unchanged, with ``PMIX_REQUESTOR_PID`` and, for a spawn,
  ``PMIX_REQUESTOR_IS_TOOL`` and ``PMIX_REQUESTOR_IS_CLIENT``.
* PMIx keeps what a runtime relays only when the runtime runs as root
  or as the scheduler's own user, by the uid its connection
  established. From a runtime of any other user, PMIx stamps the
  runtime's own ids in place of what it sent, and a request carrying
  any of them more than once is refused.
* A group the requester asks the work to be charged to arrives as
  ``PMIX_REQUESTED_GRPID``, when the requester names one with that
  attribute; a group name is resolved to a number; two are refused. PMIx
  does not check whether the requester belongs to the group. A
  requester's own ``PMIX_GRPID`` is identity, and is no longer turned
  into a requested group.
* ``PMIX_INFO_RELAYED`` and ``PMIx_Info_relayed()`` are gone.
* ``PMIX_CAP_RELAYED_ID`` in ``pmix_version.h`` says the library behaves
  this way.

**What it means.** A scheduler authorizes on ``PMIX_USERID`` and
``PMIX_GRPID`` as they arrive: they are the user who asked, when a
runtime of root or of the scheduler's user relayed the request, and the
runtime itself otherwise. A runtime of another user can only ask as
itself.

**What to do.**

#. **Authorize on** ``PMIX_USERID`` **and** ``PMIX_GRPID``.
#. **Run the runtime that relays your users' requests as root or as the
   scheduler's own user.** A multi-user runtime runs as root already.
#. **Check** ``PMIX_REQUESTED_GRPID`` against that user.
#. **If the scheduler passes a request on** to another server, pass on
   the ``PMIX_USERID``, ``PMIX_GRPID``, ``PMIX_REQUESTOR_PID`` and
   ``PMIX_REQUESTED_GRPID`` its up-call carried, unchanged.

See "Requests that pass through more than one server" in
:doc:`/hosts/authorization`.


Users' groups
-------------

PMIx never looks groups up. A process's groups come from the kernel for
a connection on the local socket; for anything else, PMIx uses the
groups the host gave, else the single gid the request is made under.

So a scheduler that checks ``PMIX_REQUESTED_GRPID`` needs the user's
groups from its own source. Look them up on the scheduler's own thread,
not in an up-call it must answer quickly.

A scheduler that applies PMIx's access rule to its own objects does so
from its own records, the users' groups among them. For the checks PMIx
makes, it gives the groups of users who own no job registered with it
through ``PMIx_server_register_resources``, with ``PMIX_USERID`` and
``PMIX_USER_GRPIDS``. See :doc:`/hosts/access-control`.


The up-calls
------------

* **Every up-call made for a runtime** carries ``PMIX_USERID``,
  ``PMIX_GRPID`` and ``PMIX_REQUESTOR_PID`` - the runtime's, or those
  it relays.
* ``allocate``, ``session_control`` **and** ``resource_block``: PMIx
  passes the request up with that identity. The
  scheduler decides whether the requester may obtain, change or release
  the resources or session concerned. A ``NULL`` entry answers
  ``PMIX_ERR_NOT_SUPPORTED``.
* **Returning** ``PMIX_OPERATION_SUCCEEDED`` from ``spawn``,
  ``lookup``, ``direct_modex``, ``get_credential`` or
  ``validate_credential`` is treated as an error: each has a result that
  only the callback can deliver.
* **The library no longer relays on its own.** A spawn or query it
  cannot serve goes to your up-call, and is refused if there is none.

See :doc:`/hosts/operations`.


Building
--------

* **Build against the PMIx major release the scheduler runs with.** The
  library takes the host's ``pmix_server_module_t`` to be laid out as
  its own headers define it, and a scheduler built against an earlier
  release's headers does not tell the library how large its module is
  (see :ref:`pmix_server_module_t(5) <man5-pmix_server_module_t-abi>`).
* **Test the capability flags** in ``pmix_version.h`` from
  ``configure`` - ``PMIX_CAP_RELAYED_ID`` and ``PMIX_CAP_REQUESTER_ID``
  in particular - if the scheduler must also build against earlier
  releases.
