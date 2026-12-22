.. _label-sysadmin-authentication:

Controlling Authentication
==========================

This page covers how PMIx authenticates connections on a system, and
the controls a system administrator has over it.


How PMIx authenticates connections
----------------------------------

When a process connects to a PMIx server, a security (``psec``)
component establishes the process's user and group. Two exist:

* ``native`` - asks the kernel. Always built, and the default.
* ``munge`` - uses the MUNGE daemon.

Either serves processes on the server's own node only: a server takes
no connection from another node.

What each one checks is described in :doc:`/hosts/connections`. The host
environment then makes its own checks before accepting the connection.

**The settings that count are the server's.** A server accepts only
the components it has loaded, and passes its list to the processes it
starts. A process cannot use a method the server does not offer. So
apply the controls below where the host environment's daemons read
them.

You control which methods are available in four ways, from the most
permanent to the least.

1. Do not build the component
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``munge`` is built only when you ask for it, with
``--with-munge[=DIR]``.

To leave out a component that would otherwise build, name it in
``--enable-mca-no-build``:

.. code-block:: sh

   shell$ ./configure --enable-mca-no-build=psec-munge ...

Keep at least one component. A server with none fails to start; it
never accepts connections without authentication.

See :ref:`label-building-pmix-cli-options-optional-support-libraries`
and :ref:`label-building-installation-cli-options`.

2. Restrict the components in a parameter file
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The ``psec`` MCA parameter lists the components that may be used, or,
with a leading ``^``, those that may not:

.. code-block:: sh

   # use only munge
   psec = munge

   # use anything except munge
   psec = ^munge

Put the setting in a parameter file. A parameter file belongs to one
PMIx installation: each PMIx library reads the files under its own
installation prefix when it initializes, and no other. Put the setting
in the installation the host environment's server runs from - its
settings are the ones that count. A system with more than one PMIx
installation, or applications that bring their own library (in a
container, say), has a set of files for each:

* ``$prefix/etc/pmix-mca-params.conf`` - the installation's default. A
  user's ``$HOME/.pmix/mca-params.conf`` and the user's environment can
  override it.
* ``$prefix/etc/pmix-mca-params-override.conf`` - settings here take
  precedence over the environment and over every other parameter file.
  Use this file for settings that users, and the host environment,
  should not change.

A process reads these files because its environment does not say
otherwise. The files themselves are named by MCA parameters
(``mca_base_param_files``, ``mca_base_override_param_file``), so a
process whose environment sets those - or sets
``mca_base_param_files`` to ``none`` - reads other files, or none. A
parameter file is therefore the policy for the processes started
without such settings: the host's servers, when the administrator
starts them or controls their environment. To make a component
unavailable to every process of an installation, build the
installation without it, or remove its plugin (below).

A process running as root reads a parameter file only if root owns it
and no other user or group can write to it.

See :doc:`/mca` for the file format and :ref:`label-running-selecting-framework-components`
for the include and exclude syntax.

3. Remove the component's plugin
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

If PMIx was configured with ``--enable-mca-dso``, each component is a
separate plugin file under ``$prefix/lib/pmix``. Deleting a plugin
makes that component unavailable - for example, a component that was
built by mistake:

.. code-block:: sh

   shell$ rm $prefix/lib/pmix/pmix_mca_psec_munge.so

Components built into the library itself (the default) cannot be
removed this way. Use the parameter file instead.

``pmix_info`` lists the components an installation can load:

.. code-block:: sh

   shell$ pmix_info | grep psec

4. Tune the connection checks
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

These MCA parameters adjust the checks PMIx makes on connections:

.. list-table::
   :header-rows: 1
   :widths: 38 12 50

   * - Parameter
     - Default
     - Effect
   * - ``ptl_base_legacy_clients``
     - ``false``
     - When ``true``, a server takes clients and tools of PMIx releases
       before v7.0, which connect over TCP; a host's
       ``PMIX_SERVER_LEGACY_PEERS`` overrides it, and
       ``ptl_base_legacy_peers`` sets it too in a build with legacy
       clients. Older clients need it.
       The server identifies each such peer by finding the process that
       holds its connection and reading the rank's connection token
       from that process's environment, which makes these connections
       slower; it can do that only for processes of its own user (or
       any, as root), and only on Linux and macOS - elsewhere they are
       refused. A tool that names no rank, of a user whose processes the
       server may not look at, is taken with no pid on Linux; on macOS
       another user's tool is refused. See "Clients and Tools of Earlier Releases" in
       :doc:`../how-things-work/authentication/native`. Only a PMIx configured
       ``--enable-legacy-clients`` takes them; any other refuses this
       setting and fails its init, while ``ptl_base_legacy_peers``, and
       the host's ``PMIX_SERVER_LEGACY_PEERS``, ask it for nothing. See :ref:`label-settings-matrix-legacy`.
   * - ``ptl_base_legacy_search_max_fds``
     - 262144
     - Only in a PMIx configured ``--enable-legacy-clients``. The most
       open descriptors a server looks at to find the process holding
       the connection of a client or tool of a release before v7.0. A
       peer not found within them is refused, and the server says so
       once, naming this parameter. 0 is no limit. The processes looked
       at are, on Linux, those of the connection's owner, and root's too
       when the server runs as root; on macOS, every process the server
       may look at - its own user's, or all when it runs as root. Raise
       the limit where those hold more descriptors than this between
       them. Clients and tools of v7.0 or later are never searched for,
       and are not limited by it.
   * - ``ptl_base_if_include`` / ``ptl_base_if_exclude``
     - none
     - Network interfaces the server may or may not listen on. Keep
       loopback included.
   * - ``ptl_base_connect_ack_timeout``
     - 5
     - Seconds a server allows for a new connection's opening message.
   * - ``ptl_base_max_pending_connections``
     - 0
     - How many connections may still be sending their request, and,
       separately, how many tools may wait for the host's decision, and
       how many clients and tools of releases before v7.0 may wait to be
       looked for. 0
       means an eighth of the process's file-descriptor limit, for each;
       -1 means no limit. At the first of these limits the oldest
       connection of the user who has the most still sending is closed to
       make room; connections over TCP, whose user is not known yet,
       count as one user's. A user other than the server's, root and the
       host's ``PMIX_USERID`` may have at most a quarter of the waiting
       tools (at least one), and all such users together three quarters.
   * - ``ptl_base_max_pending_bytes``
     - 16777216
     - Most bytes the server allocates, between them, for connection
       requests still arriving. Each request's buffer starts at 4 KB and
       doubles as its bytes arrive, up to the length it names. When a
       buffer cannot grow within the limit, the oldest requests still arriving, of
       the user whose buffers hold the most, are closed until it can; a request too large for the
       limit on its own is closed itself. 0 means no limit.
   * - ``ptl_base_max_queued_bytes``
     - 67108864
     - Most memory the server keeps queued to send to any one client or
       tool, behind the message it is sending. A message that would take
       a process past it is not queued, and the process's connection is
       closed, which the server handles as the loss of the process. A
       message to a process with nothing queued is always sent, whatever
       its size. 0 means no limit. The queue also holds at most 16
       messages carrying file descriptors (such as shared-memory
       segments), a fixed limit handled the same way.
   * - ``bfrops_base_max_unpack_size``
     - 0
     - Optional ceiling on every size read from another process: the
       most memory one call to unpack may allocate, and the largest
       message and decompressed size accepted. 0 means no limit beyond
       what each format can carry. Give it with an ``M`` or ``G`` suffix
       (``512M``, ``32G``), not a bare number; a setting below ``1M`` is
       refused. It replaces the deprecated ``ptl_base_max_msg_size``
       (in MBytes: 100 there is ``100M`` here).
   * - ``ptl_base_server_access``
     - none
     - Servers a client or tool will talk to on its host besides one
       running as its own user, when no server started it and the
       connect gives no ``PMIX_SERVER_UID`` (whose uids, given, are the
       only ones taken - root's only if 0 is among them):
       ``users=<list>,groups=<list>``, each list user or group names or
       numbers separated by ``:``. Over TCP only ``users`` can match: the
       kernel records no group for a TCP connection. A name the system
       does not know, an empty list, or a directive given twice makes
       the process fail to initialize.

.. warning:: **Do not have applications write large amounts of output.**
   Every byte a process writes to its standard output or error that
   anyone has asked for is moved through the PMIx servers, at a cost in
   memory and messaging bandwidth that slows the whole system. And
   forwarded output is held to the same limit as everything else a
   server sends: a tool or client that stops reading the output it
   asked for - suspended with Ctrl-Z, held at a debugger breakpoint,
   writing into a pager that is waiting - has its connection closed once
   the messages queued to it hold more than ``ptl_base_max_queued_bytes``
   of the server's memory, and the output queued to it is lost. Each
   message also costs some memory of its own, so output written in many
   small pieces reaches the limit before that many bytes of it are
   queued. Write large results to files.

.. note:: Descriptors a server has already written to a process's
   socket, and the process has not yet read, are not counted against
   the limit of 16 messages carrying them. On Linux the kernel counts
   every descriptor in flight from any process of the server's user
   against the server's open-file limit instead; a server running as
   root is not held to it. A process that does not read what it is sent
   can hold a server that is not root at that limit, and the server's
   sends of descriptors to every process then wait until it reads. Such
   a process is misbehaving; find it and stop it.

To see every parameter and its current value:

.. code-block:: sh

   shell$ pmix_info --param psec all
   shell$ pmix_info --param ptl all

Some policies are set by the host environment rather than by MCA
parameters, because they depend on how the host is deployed:

* **Whether tools of other users may connect.** By default a server
  refuses a tool whose user is not the server's own, root, or the user
  the host named as the owner of its local socket (``PMIX_USERID``). A
  host can allow them (``PMIX_SERVER_ALLOW_FOREIGN_TOOLS``), and must then
  also widen the server's local socket to them (``PMIX_SOCKET_MODE``, with
  ``PMIX_GRPID`` for a group): by default only the server's user can
  connect to it.
* **Processes on other nodes never connect.** A server takes no TCP
  connection at all by default, and when it takes clients and tools of
  earlier releases it listens for them on loopback only. A host that
  asks for connections from other nodes
  (``PMIX_SERVER_REMOTE_CONNECTIONS`` set to true) fails its init. A
  client or tool refuses to dial a server at an address that is not its
  own host's, and a server refuses a TCP peer at such an address.
* **Clients are always checked** against the user and group the host
  registered them with. No setting changes that.
* **A tool takes a system server by its user.** A tool looking for the
  system server talks to one running as the tool's own user or as a user
  ``ptl_base_server_access`` names, and to one running as root only when
  told to: ``PMIX_SERVER_UID`` of 0, or ``ptl_base_server_access`` naming
  root. A server started by a
  process of the tool's own user is therefore taken as the system server
  by that user's tools. This is by design: access is decided by user, and
  a process of a user already acts as that user.

Consult your host environment's documentation for how it exposes these
choices.


Temporary files
---------------

A PMIx server writes rendezvous files, session directories and its
local socket under its temporary directory (``$TMPDIR``, or ``/tmp``).
Tools find servers through those files. The local socket is in a
directory of its own, ``pmix-XXXXXX``. A server that is killed can leave
its files behind; PMIx reclaims a rendezvous file whose server is gone,
but session directories and socket directories accumulate. Clean out old
``pmix*`` entries as you would other stale temporary files.

Keep the temporary directory's path short: the local socket's path is
built under it, and is limited to about 100 characters. A server whose
path is too long fails to start. The default ``$TMPDIR`` on macOS is too
long - start the host environment with a shorter one.

A server checks the path to its temporary directory before it uses it,
and will not start if another user could change a directory on that
path: one not owned by root or the server's user, or one others may
write without the sticky bit. A Kubernetes ``emptyDir`` mounted at
``/tmp`` is such a directory (root's, mode 0777, not sticky).
:ref:`label-sysadmin-containers` describes the message and the fixes,
among them the ``ptl_base_tmpdir_check`` MCA parameter.

See :doc:`/how-things-work/session_dirs`.
