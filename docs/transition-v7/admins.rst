Installing and Administering PMIx v7
====================================

For people who install PMIx, and the host environment that uses it
(PRRTE, a resource manager), on a system. For what people running jobs
will notice, see :doc:`users`.

The reference pages for this role are :ref:`label-sysadmin` and its
sub-pages; each section below links to the detail.


Installing v7
-------------

**Keep one PMIx installation, the latest.** Applications do not need
to be rebuilt: a program built against any PMIx v4 or v5 release runs
against the v7 library. Users point its library path at the v7 installation,
or you install v7 in place of the earlier library. Such a program is a
v7 client - **it does not need PMIx built with**
``--enable-legacy-peers``. See :doc:`/admin/releases` and
:ref:`label-transition-v7-no-rebuild`.

**Go from v5.0 straight to v7.0.** Skip v6.x, which was announced "do
not use".

**Upgrade the host environment at the same time.** A host environment
must be built against the PMIx release it runs with.

* PRRTE v5 requires PMIx v7, and PRRTE v3 (paired with PMIx v5)
  refuses it. There is no PRRTE release that works with both. See
  :doc:`/admin/prrte`.
* Rebuild any other host environment - a resource manager's PMIx
  plugin, say - against v7.

**Build requirements changed:**

* hwloc 2.1.0 or later (v5.0 took 1.11). 2.14.0 or later is
  recommended: it fixes a crash in reading some topology XML files;
* libevent only - support for libev is gone, along with
  ``--with-libev``;
* a C11 compiler with atomics; ``--enable-c11-atomics`` and
  ``--enable-builtin-atomics`` are gone;
* from a git clone, Python 3.6 or later; flex is no longer needed;
* Solaris and Sun Studio are no longer supported.

**MUNGE is built only when asked for.** v5.0 built the ``munge``
component whenever MUNGE was installed. v7 builds it only with
``--with-munge``. If you use MUNGE authentication, add the option.

**Compression: build every node the same way.** v7 adds the ``zstd``
and ``lz4`` compression components, and prefers ``zstd`` to the zlib
ones when its development headers are installed. Compressed data
crosses nodes, and a node using ``zlib`` cannot read ``zstd`` or
``lz4`` data, so every node in a job must pick the same component.
This follows from a shared installation; it matters during a rolling
upgrade. See :ref:`label-install-optional-support-libraries`.


Containers and applications of earlier releases
-----------------------------------------------

This section concerns processes that *load* an earlier release's
PMIx library: a container image with its own PMIx, a program linked
statically, or one fixed to its old installation by an ``RPATH``. An
application built against an earlier release that loads the installed
v7 library needs none of it.

**What changed.** v7 clients and tools connect over a local socket.
Releases before v7 connect over TCP, and a v7 server takes them only
when both of these hold:

* PMIx was configured with ``--enable-legacy-clients``. It is off by
  default.
* The support is turned on at run time: the MCA parameter
  ``ptl_base_legacy_clients=true``, or the host's
  ``PMIX_SERVER_LEGACY_PEERS`` attribute. PRRTE does not pass the
  attribute, so for PRRTE set the parameter where its daemons read it
  (a parameter file, say).

Even then, the server listens for them on loopback only, and takes
them only on Linux and macOS, from processes its user may look at, and
with the rank's connection token in the environment the process was
started with (see "Clients and Tools of Earlier Releases" in
:doc:`/how-things-work/authentication/native`).

.. warning:: Do not set ``ptl_base_legacy_clients`` in a PMIx built
   without ``--enable-legacy-clients``. Every server, and every
   launcher or scheduler (``prte``, ``prun``), that reads it fails to
   start. ``ptl_base_legacy_peers`` is safe to set in any build: it
   turns on only the directions the build has. See
   :ref:`label-settings-matrix-legacy`.

**What users see without it.** Each process of an older application -
a container with PMIx v5 inside, for example - prints one error line,
and its ``PMIx_Init`` returns ``PMIX_ERR_UNREACH``. What happens then is
up to the library that called it. Open MPI runs each process as a
singleton, unaware of its job: the job does not fail, it just does not
work as a job. Another library may stop with an error.

**What to do.** Decide whether your systems run containers or
applications with an older PMIx inside. If they do, build PMIx with
``--enable-legacy-clients`` and turn it on. If they do not, leave it off,
and tell users to update the PMIx in their images.

**The other direction is a build option too.** A v7 application runs
under servers from PMIx v3.2 on only if the PMIx it uses was configured
``--enable-legacy-servers``; by default it refuses a server of an
earlier release, and its ``PMIx_Init`` fails. Configure it where v7
applications - a container image, say - may run under an older resource
manager. ``--enable-legacy-peers`` turns on both directions. With
neither, the TCP transport and the earlier releases' wire formats are
left out of the library.

See :ref:`label-sysadmin-releases` and :ref:`clients of earlier releases <label-conn-earlier-clients>`.


Tools on login nodes
--------------------

**What changed.** A tool - ``prun``, ``pterm``, a debugger, a monitor
- reaches a PMIx server only on its own node. PMIx no longer takes
connections from other nodes, and the ``ssl`` authentication that
served them is gone. A server asked to take them
(``PMIX_SERVER_REMOTE_CONNECTIONS``) fails to start.

**What to do.** Users run tools on the node where the server runs.
For a launcher or a debugger, that means ssh to the node where the DVM
controller (``prte`` or ``mpirun``) is running - the approach the DDT
debugger recommends. Make sure users can reach that node.

**Coming.** Launching from a login node will remain possible. The
method is being worked out: most likely ``prun`` will send its launch
request through PRRTE's own messaging rather than through PMIx.
Debuggers are not settled yet.

.. DRAFT: update when the login-node method is decided.


Shared systems
--------------

**Access is by user and group.** A job's data, output, monitoring,
and control belong to the job's owner by default. The host widens it
with an access list for the job (``PMIX_ACCESS_PERMISSIONS``), which
users set when they launch. See :doc:`/hosts/access-control`.

**Groups come from the kernel.** A process's groups are the ones the
kernel reports for its connection (on Linux 4.13 or later, macOS, and
FreeBSD), not a lookup in the group database. Elsewhere PMIx uses the
groups the host gives it, and failing that the process's own group.
A user added to a group takes it only in processes started afterwards.

**Tools of other users are refused by default.** v5.0 took them; v7
takes, besides the server's own user and root, only the user the host
names as the owner of its socket. The host can allow others
(``PMIX_SERVER_ALLOW_FOREIGN_TOOLS``), and must then also widen the
socket's mode to them (``PMIX_SOCKET_MODE``). How a host exposes this
is in its own documentation.

**Tools check the server too.** A tool talks to a server running as
its own user - and to one running as root only when told to, by uid 0
in ``PMIX_SERVER_UID`` or by root in ``ptl_base_server_access``: asking
for a system server is not enough. To let users' tools reach a DVM run by a
service account, name that account in ``ptl_base_server_access``
(``users=<list>,groups=<list>``) in the users' parameter file.

**A size limit is optional.** A process allocates a message as its
bytes arrive, and decompresses and unpacks it in proportion to what
was received, so its memory follows what it is actually sent and no
setting is needed for that. (Compressed strings and cpusets can be much
larger than what was received, up to 4 GiB in all for one call to unpack.)
One parameter, ``bfrops_base_max_unpack_size``,
puts a hard ceiling on every size a process reads from another - the
memory one call to unpack may allocate, the largest message it
accepts, and what compressed data may expand to - for a site that
wants one. It is 0 (no limit) by default, so each accepts as much as
its format can carry - a message between a server and its clients,
for example, up to 4 GiB less one, where v5.0 stopped at 32 MiB.

Give it with an ``M`` or ``G`` suffix - ``512M``, ``32G`` - and not as a
bare number. A bare number is read as bytes, and a setting below
``1M`` is refused: the process reports it and fails to start, since
a limit that small would refuse ordinary startup messages and is
almost always a size meant in MBytes or GBytes.

A ceiling has to admit the largest thing the system legitimately
sends, which on most systems is the release of a fence that collects
data: the gathered modex of every process in the job, which a host may
unpack as one block. PRRTE does: each daemon unpacks the whole modex
in one call, and holds the messages between its daemons to the same
limit. So if you set one, set it well above the largest modex the
system will run - processes in the largest job, times the entries each
contributes, times the size of an entry, doubled for framing (a
million processes of 64 entries of 256 bytes is about 15 GiB, so
``32G``) - and to no less than ``1G``, for messages made mostly of small
info structures, which unpack to many times their size. Set it where
the server reads it - the parameter file or environment of the host's
daemons (``PMIX_MCA_bfrops_base_max_unpack_size=32G``). A client or
tool that reads the same setting is held to it too.

An unpack or a message refused at the limit fails, and the process
prints the sizes involved and names the parameter - for a fence, the
fence fails and the job with it. Raise the limit, or remove it, if
that happens for a job that should run.

**The other size parameters are deprecated.** ``ptl_base_max_msg_size``,
``pcompress_base_max_size`` and ``bfrops_base_max_unpack_expansion``
still apply when they are set, alongside ``bfrops_base_max_unpack_size``,
and a process that reads one says once that it is deprecated. Remove
the setting, or move it to ``bfrops_base_max_unpack_size`` with a
suffix: a ``ptl_base_max_msg_size`` of 100 (MBytes) is
``bfrops_base_max_unpack_size=100M``.

**Output files are written by the launcher.** Files from ``--output
file=`` or ``dir=`` are written once, by ``prun`` as the user who ran
it, on the node it runs on. ``prterun`` writes them on its own node.
Earlier releases also wrote them on the nodes the processes ran on,
so a script that collected them from there no longer needs to. An
existing file owned by anyone else is not overwritten; PMIx reports it
once per job.


Temporary directories
---------------------

* **Keep** ``$TMPDIR`` **short.** The local socket is created under
  it, and a socket path is limited to about 100 characters. The
  default on macOS is too long.
* **The server checks its temporary directory at start.** It refuses a
  directory another user could change: one on a path not owned by
  root or the server's user, or one others can write without the
  sticky bit. Some container volumes are like that - a Kubernetes
  ``emptyDir``, for example. ``ptl_base_tmpdir_check`` set to
  ``warn`` or ``silent`` lets the server run there; see
  :ref:`label-sysadmin-containers`.
* **A root server checks the path of its report file too.** One told to
  write its URI to a file (``ptl_base_report_uri``, or the host's
  ``PMIX_TCP_REPORT_URI``) refuses a path through a directory or a
  symbolic link of another user's, under the same parameter. Servers of
  other users are not affected.
* **Rendezvous files moved.** Each user's servers write theirs in
  ``<tmpdir>/pmix-user.<uid>/``. A system server, scheduler, or system
  controller running as root writes its files in ``/run/pmix``, unless
  the host names a system temporary directory.
* **Cleaning up.** A rendezvous file whose server is gone is reclaimed
  automatically. Session and socket directories still accumulate after
  a crash; clean out old ``pmix*`` entries as before.

See the "Temporary files" section of :doc:`/admin/authentication`.


Scripts that read a server's address
------------------------------------

* ``--report-uri -`` and ``+`` (``PMIX_TCP_REPORT_URI``) now print the
  local socket's address, which v7 tools use.
* ``tcp-`` and ``tcp+`` print the TCP address instead, for a tool of
  an earlier release. They need legacy clients on.
* A v7 tool given a TCP address for a v7 server is refused with
  ``PMIX_ERR_LOCAL_URI_REQUIRED``, and told to use the local address.


.. _label-transition-v7-admin-settings:

Settings that now fail
----------------------

**What changed.** PMIx no longer ignores a setting it cannot honor.
Naming a component that no longer exists, a user in
``ptl_base_server_access`` the system does not know, or a relative
socket directory makes the process fail to start, with a message. So
does a number or a boolean that is not one, does not fit the parameter,
or is empty: ``12abc`` was read as 12, and an empty value as 0 or false.
See :ref:`label-running-mca-param-values`.

**What to do.** Check parameter files (``pmix-mca-params.conf``) and
``PMIX_MCA_*`` settings in module files and job scripts against this
list. For a process that runs as root, also check each directory
``mca_base_component_path`` names: one that others can write, or that is
owned by an ordinary user, stops it from starting (see :doc:`/mca`).

.. list-table::
   :header-rows: 1
   :widths: 30 70

   * - v5.0 component
     - In v7
   * - ``gds/shmem2``
     - Replaced by ``gds/shmem3``.
   * - ``pstat/linux``
     - Renamed ``pstat/plinux``; ``pmacos`` and ``pfreebsd`` are new.
   * - ``ptl/client``, ``ptl/server``, ``ptl/tool``
     - Replaced by ``ptl/usock`` (local socket) and ``ptl/tcp`` (earlier
       releases only). Every available transport is used; the ``ptl``
       selection parameter is ignored.
   * - ``psec/none``, ``psec/dummy_handshake``
     - Removed. ``native`` and ``munge`` remain.
   * - ``preg/native``
     - Removed. ``raw`` and ``compress`` remain.
   * - ``plog/default``
     - Removed. ``stdfd``, ``syslog``, and ``smtp`` remain.
   * - ``bfrops/v12``, ``bfrops/v20``
     - Removed (they served releases v7 no longer talks to).
   * - the ``psquash`` framework
     - Removed.


New and changed parameters
--------------------------

.. list-table::
   :header-rows: 1
   :widths: 35 15 50

   * - Parameter
     - Default
     - What it does
   * - ``ptl_base_legacy_clients``
     - ``false``
     - Take clients and tools of releases before v7 (needs
       ``--enable-legacy-clients``).
   * - ``ptl_base_legacy_search_max_fds``
     - 262144
     - The most open descriptors a server taking legacy clients looks at
       to find a legacy peer's process; a peer not found within them is
       refused. 0 is no limit (needs ``--enable-legacy-clients``).
   * - ``ptl_base_legacy_servers``
     - ``false``
     - With no server named, also look for servers of releases before
       v7 where they write their files (needs
       ``--enable-legacy-servers``; set true in a build without it, every
       client and tool fails to start).
   * - ``ptl_base_legacy_peers``
     - ``false``
     - Both of the above, for whichever directions the build has. Unlike
       either of them, it makes nothing fail to start in a build that
       lacks a direction: it asks for nothing the build does not have.
   * - ``ptl_base_server_access``
     - none
     - Servers besides one's own user's that a client or tool will
       talk to. Root's are among them only if this names root, or
       ``PMIX_SERVER_UID`` names uid 0.
   * - ``ptl_base_tmpdir_check``
     - ``refuse``
     - What a server does with a temporary directory - or, as root, a
       report file's directory - another user could change: ``refuse``,
       ``warn``, or ``silent``.
   * - ``ptl_base_connect_ack_timeout``
     - 5
     - Seconds a new connection has to send its whole request.
   * - ``ptl_base_max_pending_connections``
     - 0
     - Connections still sending their request, and, separately, tools
       waiting for the host's decision, and clients and tools of releases
       before v7 waiting to be looked for. 0 means an eighth of the
       file-descriptor limit; -1 no limit. A user other than the
       server's, root's, and the host's own may have at most a quarter
       of the waiting tools, and all such users together three quarters.
   * - ``ptl_base_max_pending_bytes``
     - 16 MiB
     - Total buffer allocated to connection requests still arriving.
   * - ``ptl_base_max_queued_bytes``
     - 64 MiB
     - Most memory a server keeps queued to send to any one client or
       tool, behind the message it is sending. A process that does not
       read what it is sent has its connection closed at the limit; a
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
       (``32G``), not a bare number; below ``1M`` is refused (see
       `Shared systems`_). ``ptl_base_max_msg_size``,
       ``pcompress_base_max_size`` and
       ``bfrops_base_max_unpack_expansion`` are deprecated.
   * - ``pmix_hwloc_max_cpu_index``
     - 65535
     - Largest processor index accepted in a cpuset, and largest index of
       a processor or NUMA node in a topology received from another
       process. A cpuset may also name no more processors in all than
       there are indices up to it. The default was 1048575 in v5.0.12.
   * - ``plog_base_max_suppressed``
     - 1024
     - Distinct log messages remembered for duplicate suppression.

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

See :ref:`label-settings-matrix` for how these combine with build
options and host attributes, :ref:`label-sysadmin-authentication` for
the full list, and
``pmix_info --param all all`` for every parameter and its value.
