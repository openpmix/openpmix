The ``native`` Mechanism
========================

``native`` is the security mechanism PMIx uses by default. It needs no
daemon, library, or key. It establishes the user ID (uid) and group ID
(gid) of a peer through the kernel of the host the server runs on, so it
serves peers on that host only |mdash| including peers inside containers
on it. A server takes no peer from another host, whatever its mechanism.

This page describes what ``native`` checks, in what order, and what a
container needs for it to work.


How a Peer Is Authenticated
---------------------------

A peer connects either over the server's local socket |mdash| an
``AF_UNIX`` socket every server listens on, which every client and tool of
this release on the server's host uses |mdash| or over TCP, as peers of
earlier releases do. ``native`` takes these steps in order and stops at
the first that decides the matter.

#. **On the local socket, the kernel names the peer.** The kernel reports
   the uid and gid of the process at the far end of the connection
   (method 1 in :doc:`methods`), whatever the peer claimed. This works in
   a container too, as long as the server's socket is reachable from it.

#. **Over TCP, ask the kernel who owns the connection.** The server looks
   up the peer's end of the TCP connection in its own kernel's table of
   connections (method 2 in :doc:`methods`). If the peer's socket is
   there, its owner is the peer's uid. This covers every peer that shares
   the server's network namespace. The kernel records no group for a TCP
   socket, so the group is the one the peer claims, and a claim that does
   not hold up (see below) is refused.

   In a user namespace whose map has no entry for the overflow id, an
   owner the kernel reports as that id is from outside the namespace, and
   the peer is refused; so, on the local socket, is a peer the kernel
   reports with the overflow uid or gid. See "A peer from outside the
   server's user namespace" in :doc:`../connections`.

   macOS shows a process that is not root only its own connections in
   that table. There the server looks for the peer's socket among the
   open descriptors of the processes it may inspect
   (``proc_pidfdinfo()``), and the owner is the user the process holding
   it runs as. A server on macOS that is not root therefore identifies
   only TCP peers of its own user: another user's peer is not found, and
   is refused as below.

#. **Otherwise, refuse it.** A TCP peer at an address of this host that
   the table does not show is refused. So is every TCP peer on a
   platform with no table to ask: earlier releases took such a peer on
   the uid and gid it claimed, and this one does not. A table there is
   but that could not be read - the server is out of descriptors or
   memory - is no answer, and the peer is refused too.

A server opens its TCP listener only to take peers of earlier releases
(``ptl_base_legacy_clients``), and a peer that passes these steps over TCP
is then identified further - see `Clients and Tools of Earlier
Releases`_.

A peer that connects over TCP from an address that is not this host's
never reaches ``native``: the server refuses it before any security
component is asked (see :doc:`../connections`).


Which Identity Is Used
----------------------

Both kernel lookups report the peer's IDs as the server sees them. In a
container with a user namespace, those differ from the IDs the peer sees
for itself |mdash| for example, root inside a rootless container is an
ordinary user outside it. ``native`` therefore uses the IDs the kernel
reports, not the ones the peer claims:

* **A client the host registered** must be the user and group the host
  registered it as. If the kernel reports a different uid, or a gid that
  differs from the registration, the connection is refused. Over TCP,
  which reports no group, the group compared with the registration is
  the one the client claimed.

* **A tool**, which names its own identity, is given the uid the kernel
  reports in place of the one it claimed. On the local socket, the group
  it claimed stands if it is one of the groups the kernel reports for the
  tool's process (or, where the kernel reports none, the groups the host
  registered for the user, else the gid the kernel reports), and
  otherwise the gid the kernel reports replaces it. Over TCP, which
  reports no group, the group it claimed stands if that user belongs to
  it, and otherwise the connection is refused.

The identity settled on here is what the server passes to its host and
what governs the peer's access to jobs and data.


Clients and Tools of Earlier Releases
-------------------------------------

.. note:: Everything in this section applies only to clients and tools
   of releases before v7.0, and only in a build configured with
   ``--enable-legacy-clients`` with legacy clients turned on. A client or
   tool of v7.0 or later connects over the local socket, where the kernel
   identifies it at no cost; none of these searches, limits or delays
   apply to it. They are not part of how PMIx connects its own peers, and
   they go away entirely once a site no longer runs earlier releases.

A client or tool of this release presents the connection token
``PMIx_server_setup_fork`` put in its environment, and its server checks
that the token is the one it made for the rank the client names. A
release before v7.0 presents no token and connects over TCP, which
carries no pid; its tools send their pid, and its clients send none. So
a server that takes them (:ref:`label-settings-matrix-legacy`) asks the
kernel instead. For each such peer, the server:

#. **Holds the peer to its declared release.** A peer that declares a
   release before v7.0 may name only a wire format of that major release
   or earlier. This is checked first, as its connection request is read;
   a peer that fails it is refused with ``PMIX_ERR_NOT_SUPPORTED``.

#. **Finds the process at the far end of the connection**, after the
   steps above. It looks
   through the open descriptors of the processes the connection's owner
   runs for the one holding the peer's socket |mdash| through
   ``/proc/<pid>/fd`` on Linux, ``proc_pidfdinfo()`` on macOS |mdash|
   starting with the pid the peer named, which it takes only if that
   process holds the socket. A socket that more than one process holds
   names the one the peer named, if it is one of them, and otherwise no
   one. On macOS, a socket a set-user-id program holds names no one.
   That pid replaces
   the one the peer named: it is what the host is given as
   ``PMIX_PROC_PID``, and what the server treats as the requester's pid
   in later requests (``PMIX_REQUESTOR_PID``).

#. **Reads the rank's token from that process's environment.** For a
   client, and for a tool that names a rank, whose rank has a token, the
   server reads the ``PMIX_CONNECT_TOKEN`` that process was started with
   (``/proc/<pid>/environ`` on Linux, ``KERN_PROCARGS2`` on macOS). It
   must name this server and hold the rank's token. The server then
   checks that the process still holds the connection, so the environment
   read is not that of another process that took the pid of one that had
   gone. A client's token is then bound to that pid as a client of this
   release's is, and also to when that process started (see below); a
   tool's connection binds nothing, as a tool of this release's does not.

A peer that fails any of these is refused, with one exception: a tool
that names no rank, and so has no token to check, is taken with no pid
when the server may not look at its owner's processes (see "Permission
to look", below). The host's up-call for a client of an earlier release
carries ``PMIX_VERSION_INFO``, so the host can tell it from a client of
this release.

None of this is done for a peer of this release, and none of it is
built into a PMIx configured without ``--enable-legacy-clients``.

A client of this release removes the token from its environment as
``PMIx_Init`` begins, so others of its user can read it there only
between the client's start and its initialization. A client of an
earlier release does not know of the token, and leaves it there for as
long as it runs. While the rank's token is bound to that client's
process, another process presenting it is refused |mdash| a process that
was given the same pid after the client ended included: the token of a
client of an earlier release is bound to when its process started as
well as to its pid, where the platform reports it (see the binding in
:doc:`/hosts/connections`). A client of this release, which removes the
token, is bound by its pid alone. Once the token is unbound |mdash| the host
registers the rank again |mdash| a process of the same user that read it
earlier can connect as the rank.

What it costs, and what it needs:

* **Time, per connection.** On Linux, with a correct pid named, the
  server looks through one process's descriptors and reads its
  environment; with a wrong one or none, it looks through every process
  the connection's owner runs (and root's, when the server runs as
  root). On macOS it looks through every process it may look at for each
  peer, whatever pid is named. Tools of earlier releases name their pid; their clients do
  not, so each such client costs a search of its user's processes, and
  a job of them starts more slowly than one of this release.

* **A thread of its own.** A server that takes peers of earlier releases
  starts one more thread, which does these searches, and the look-up of
  the connection's owner that comes before each (step 2 of ``native``,
  above), one at a time, in the order they are asked for, and nothing
  else. A peer's credential is checked once its owner has been looked
  up. While it searches, the
  server goes on serving everything else |mdash| clients and tools of
  this release included. Peers of earlier releases wait on each other:
  on a server that takes those of several users, one user's connections
  delay another's. At most ``ptl_base_max_pending_connections`` peers
  wait for that thread at once (a tool whose owner is known counts
  against the limit tools have instead, as it does when it waits for the
  host); a further one is refused
  with ``PMIX_ERR_OUT_OF_RESOURCE``. A peer that has closed its
  connection, or stopped waiting for its answer, by the time its turn
  comes is not looked for.
  A server that finalizes finishes the search under way and looks for
  no other.

  On Linux, finding the connection's owner asks the kernel about that one
  connection, and reads the host's whole table of TCP connections only
  if that gives no answer. On macOS it is itself a search of every
  process the server may look at.

* **A limit on the search.** Each search looks at no more than
  ``ptl_base_legacy_search_max_fds`` open descriptors (262144 by
  default; 0 for no limit) - each look, that is: finding the process,
  checking it still holds the connection, and on macOS finding the
  owner are limited separately. A peer not found within the limit is
  refused, and the server says so, naming the parameter, the first time
  it happens. Raise the limit where the processes searched hold more
  descriptors than that between them.

* **Permission to look.** The server can see the descriptors and the
  environment only of its own user's processes, or of any process when
  it runs as root, and not of a process made non-dumpable. On macOS it
  cannot read the environment of a system binary (one under
  ``/usr/bin``, say): an application run by such an interpreter cannot
  connect as a client of an earlier release. When the search for a
  tool's process is denied |mdash| as on Linux for a tool of another user
  (``PMIX_SERVER_ALLOW_FOREIGN_TOOLS``) under a server not run as root,
  or when no process the server may look at holds the connection and one
  it may not might |mdash| a tool that names no rank is taken anyway, on
  the uid the kernel's TCP table names, and the host is given no pid for
  it; one that names a rank is refused. A process the server cannot see
  at all, as under a ``/proc`` mounted ``hidepid=2``, is not found, and
  the tool is refused. On macOS the owner of another user's connection
  cannot be found at all, so a tool of another user is refused there.

* **A supported platform.** Linux and macOS. Elsewhere a client or tool
  of an earlier release is refused.

The first time a server refuses a peer because it cannot identify it, it
says why, once - and once more, separately, the first time the reason
is the limit on the search.


Running a Peer in a Container
-----------------------------

A client or tool of this release reaches its server over the server's
local socket, which is in a directory of its own beneath the server's
temporary directory (``PMIX_SERVER_TMPDIR``, else ``TMPDIR``). For a
process in a container to reach it, that temporary directory must be
mounted into the container at the same path, and the socket must let the
container's user in - see ``PMIX_SOCKET_MODE`` in
:ref:`PMIx_server_init <man3-PMIx_server_init>`. A process that cannot
reach the socket fails its initialization rather than falling back to TCP.

A container with a user namespace of its own - rootless Podman, say -
maps the server's ids for the processes in it. A client there maps the
server's ids back to the ones the server named; for that, the server's
user and group must be mapped into the container's namespace, as they are
when the container runs as the user who started the job.

The container's namespace must be one level below the server's: its
parent must be the namespace the server runs in. A client maps ids back
through its own ``/proc/self/uid_map`` and ``gid_map`` only, which go up
one level, and nothing lets it look further. A client in a namespace
nested inside another below the server's - rootless Podman with
``--userns=keep-id``, which puts the container's namespace inside
Podman's own - is refused its server, and fails its initialization.


Limits
------

* ``native`` cannot validate a credential passed to
  ``PMIx_Validate_credential``: no connection comes with it, so there is
  nothing to ask the kernel about.

* A peer on another host, or in a container with a network of its own,
  connects from an address that is not this host's. The server refuses
  it before ``native`` is asked - see :doc:`../connections`.

* On a platform whose kernel keeps no table of TCP connections - any
  but Linux, macOS and FreeBSD 12 or later, and a Linux host where
  neither ``sock_diag`` nor ``/proc/net/tcp`` can be read - step 2 is
  not available, so a peer connecting over TCP is refused. On FreeBSD,
  which has a table, a server that does not run as root confirms
  another user's peer only while ``security.bsd.see_other_uids`` is
  left at its default of ``1`` |mdash| but a client or tool of an
  earlier release is refused there all the same, as the server cannot
  find its process (see `Clients and Tools of Earlier Releases`_).

* A peer that reaches the server over TCP through a relay on the server's
  host (``socat``, ``docker-proxy``, or any other process that accepts the
  peer's connection and opens its own to the server) is identified in
  step 2 as the relay's user: the connection the server sees is the
  relay's. A registered client is then refused, because that is not the
  user it was registered as, and a tool takes the relay's identity.
  Peers in containers should reach the server through its local socket
  instead.
