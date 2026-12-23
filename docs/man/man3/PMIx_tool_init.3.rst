.. _man3-PMIx_tool_init:

PMIx_tool_init
==============

.. include_body

``PMIx_tool_init`` |mdash| Initialize the PMIx tool library.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix_tool.h>

   pmix_status_t PMIx_tool_init(pmix_proc_t *proc,
                                pmix_info_t info[], size_t ninfo);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxTool()
  # the directives is a list of Python ``pmix_info_t`` dictionaries
  pydirs = [{'key': PMIX_TOOL_NSPACE,
             'value': "mytool", 'val_type': PMIX_STRING},
            {'key': PMIX_TOOL_RANK,
             'value': 0, 'val_type': PMIX_PROC_RANK}]
  rc, myname = foo.init(pydirs)


INPUT PARAMETERS
----------------

* ``info``: Pointer to an array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`
  structures conveying directives that qualify the initialization and any
  subsequent server connection (see `DIRECTIVES`_). A ``NULL`` value is
  supported if no directives are desired.
* ``ninfo``: Number of elements in the ``info`` array.


OUTPUT PARAMETERS
-----------------

* ``proc``: Pointer to a :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` structure in
  which the tool's namespace and rank are to be returned. Unlike
  :ref:`PMIx_Init(3) <man3-PMIx_Init>`, the *initial* call to ``PMIx_tool_init``
  requires a non-``NULL`` value here so that the assigned identifier can be
  returned; passing ``NULL`` on the first call returns ``PMIX_ERR_BAD_PARAM``.


DESCRIPTION
-----------

Initialize the PMIx tool library, returning the process identifier assigned to
this tool in the provided ``pmix_proc_t`` struct.

When called, the PMIx tool library will check for the required connection
information of a local PMIx server and, unless directed otherwise, will attempt
to establish a connection to it. If the information is not found, or the server
connection fails, then an appropriate error constant will be returned |mdash|
unless the caller has requested that the connection be treated as optional (see
``PMIX_TOOL_CONNECT_OPTIONAL``) or has requested that no connection be attempted
at all (see ``PMIX_TOOL_DO_NOT_CONNECT``).

If successful, the function will return ``PMIX_SUCCESS`` and will fill the
provided structure with the namespace and rank of the tool: the ones it was
given with ``PMIX_TOOL_NSPACE`` and ``PMIX_TOOL_RANK``, or else the ones its
server assigned. A tool that does not connect to a server (because it was asked
not to, or because connection was optional and failed) keeps a namespace and
rank it was given; without them it self-assigns its identity, and the returned
namespace is synthesized from the tool's hostname and process ID and the rank
is set to zero.

A process may declare itself to be a *launcher* (via ``PMIX_LAUNCHER``) or the
system *scheduler* (via ``PMIX_SERVER_SCHEDULER``), in which case the tool
library additionally initializes the server-side infrastructure so the process
can host its own PMIx server and spawn or accept connections from clients.

Reference counting
^^^^^^^^^^^^^^^^^^

The PMIx tool library is reference counted, and so multiple calls to
``PMIx_tool_init`` are allowed. Thus, one way to obtain the namespace and rank of
the process is to simply call ``PMIx_tool_init`` with a non-``NULL`` ``proc``
parameter. Each call must be balanced by a matching call to
:ref:`PMIx_tool_finalize(3) <man3-PMIx_tool_finalize>`; only the last such
finalize actually tears the library down.

.. warning:: Use PMIx with caution in a setuid or setgid program. PMIx
   takes its configuration from the environment and from locations the
   environment names: the ``PMIX_*`` variables (including those that name
   the server to connect to and the directories components are loaded
   from), a per-user parameter file under ``$HOME``, and the session
   directory under ``$TMPDIR``. In a setuid or setgid program these are
   set by the user who ran it, not by the program's owner. PMIx cannot
   tell the difference, and it cannot ignore them, because the
   environment is how a process finds its server. A setuid or setgid
   program may need to set or clear these variables itself before calling
   this function.


DIRECTIVES
----------

The following attributes are relevant to this operation. Support for any given
attribute is optional and depends on how the PMIx implementation was built and on
the capabilities of the host environment.

Tool identity attributes
^^^^^^^^^^^^^^^^^^^^^^^^^

* ``PMIX_TOOL_NSPACE`` (char\*) |mdash| namespace to use for this tool. Must be
  accompanied by ``PMIX_TOOL_RANK``; providing one without the other returns an
  error. If not given, the identity is taken from the ``PMIX_NAMESPACE``
  and ``PMIX_RANK`` environment variables (set when the tool was launched by a
  PMIx-enabled daemon, and inherited by a tool that a job script starts) or,
  when those are absent, is assigned by the server's host. A client takes
  those variables out of its environment when it initializes, so a tool it
  starts after that has none of them (see
  :ref:`PMIx_Init(3) <man3-PMIx_Init>`).

  A server accepts one connection per namespace and rank, and the first
  process to connect holds it:

  * a tool that takes its namespace and rank from its environment can find
    them in use - by the script that started it, or by another tool it
    started - or held for the first client process that connected as that
    rank, even after that process finalized or exited, when the tool is
    another process. The server refuses the connection with
    ``PMIX_ERR_EXISTS``, and the tool connects again without an identity, to
    be given one by the host: it comes up under a namespace of its own. If the host does not give
    it one, ``PMIx_tool_init`` returns ``PMIX_ERR_EXISTS``. Tools of releases before
    this one do not connect again, and ``PMIx_tool_init`` returns
    ``PMIX_ERR_EXISTS``;
  * a tool given ``PMIX_TOOL_NSPACE`` and ``PMIX_TOOL_RANK`` keeps that
    identity. If it is in use, ``PMIx_tool_init`` returns ``PMIX_ERR_EXISTS``;
  * a tool that takes a job script's rank before the script's application
    connects holds the rank, and the application is then refused with
    ``PMIX_ERR_EXISTS``. The server cannot tell such a tool from a tool that
    is the script's only PMIx process. Where a script runs a tool alongside
    its application, start the tool without ``PMIX_NAMESPACE`` and
    ``PMIX_RANK`` in its environment, or give it ``PMIX_TOOL_NSPACE`` and
    ``PMIX_TOOL_RANK``.

  A tool that joins a namespace - a client's rank, or a namespace another tool
  of its name holds - must use that namespace's wire format: every process of
  a namespace is sent the same. A tool whose library does not have it is
  refused with ``PMIX_ERR_NOT_SUPPORTED``.
* ``PMIX_TOOL_RANK`` (uint32_t) |mdash| rank of this tool within its namespace.
  A rank that is not valid - ``PMIX_RANK_WILDCARD``, ``PMIX_RANK_UNDEF`` or
  ``PMIX_RANK_INVALID`` - asks the server for one: the tool keeps the
  namespace given with ``PMIX_TOOL_NSPACE``, and the server gives it the
  lowest rank of that namespace that no process has (rank 0 in a namespace
  that is new). The returned ``proc`` holds that rank. The host is told the
  namespace and rank, and does not choose them. A namespace that is a job of
  the host's is refused with ``PMIX_ERR_EXISTS``. A server of a release before
  this one gives no rank: a tool or launcher given ``PMIX_RANK_INVALID``
  connects to one as a tool that needs an identity, and is given a namespace
  of its own by the host, as it was before; one given another rank that is not
  valid sends it as it is. A tool that does not connect keeps the rank it was
  given.
* ``PMIX_LAUNCHER`` (bool) |mdash| the tool is a launcher; causes the
  server-side infrastructure to be initialized, including a listener. Which
  rendezvous files it writes, and whether it accepts the tools that read them,
  is decided as for a server, by the attributes in `Launcher attributes`_ and
  those :ref:`PMIx_server_init(3) <man3-PMIx_server_init>` takes - among them
  ``PMIX_SERVER_TOOL_SUPPORT``, without which the launcher refuses every tool
  that connects to it. See :ref:`label-settings-matrix`.
* ``PMIX_SERVER_SCHEDULER`` (bool) |mdash| the process is hosted by the system
  scheduler and intends to act as the system-level server. The runtimes that
  find it connect as tools, so it implies ``PMIX_SERVER_TOOL_SUPPORT``;
  passing that attribute false as well fails the init.

Connection attributes
^^^^^^^^^^^^^^^^^^^^^^

These attributes govern whether and how the tool rendezvous with a PMIx server
during initialization.

* ``PMIX_TOOL_DO_NOT_CONNECT`` (bool) |mdash| the tool wants to use internal PMIx
  support but does not want to connect to a server. The tool takes the
  namespace and rank it was given, or else self-assigns its identity.
* ``PMIX_TOOL_CONNECT_OPTIONAL`` (bool) |mdash| the tool shall connect to a
  server if one is available, but otherwise shall continue (with the namespace
  and rank it was given, or else self-assigning its identity) rather than
  returning an error. This covers a connection that is
  attempted and fails; it does not cover a malformed connection directive,
  which is reported as ``PMIX_ERR_BAD_PARAM`` whether or not the connection is
  optional.
* ``PMIX_CONNECT_TO_SYSTEM`` (bool) |mdash| connect solely to the system-level
  PMIx server.
* ``PMIX_CONNECT_SYSTEM_FIRST`` (bool) |mdash| preferentially look for a
  system-level PMIx server first, then fall back to a server identified by
  another attribute.
* ``PMIX_SERVER_URI`` (char\*) |mdash| connect to the server at the given URI.
  The server must be on this host: a TCP address that is not this host's is
  not dialled, and the tool fails with ``PMIX_ERR_UNREACH``.
* ``PMIX_SERVER_UID`` (uint32_t, or char\*) |mdash| the effective uid the
  server must run as: one uid, or, as a string, several - decimal uids
  separated by commas (``"0,1000,1234"``), any one of which the server may
  run as. The tool connects only to a server the kernel reports running as
  a uid given, and fails with ``PMIX_ERR_INVALID_CRED`` otherwise |mdash|
  including when the kernel cannot say who runs the server, whatever its
  address came from. The uids given are the only ones taken: the tool's own
  user and ``ptl_base_server_access`` do not apply to the connect, and a
  server running as root is taken only if 0 is among them. A string that
  names no uids |mdash| an empty one, an empty entry, a name, or a number
  that is not a uid |mdash| fails with ``PMIX_ERR_BAD_PARAM`` before any
  connection is made. It
  describes only the server being connected to: it never sets or describes
  the tool's own uid, nor that of a server the tool hosts itself
  (``PMIX_LAUNCHER``, ``PMIX_SERVER_SCHEDULER``). Without it, the tool takes
  a server running as its own user or as a user ``ptl_base_server_access``
  names, and never one running as root unless ``ptl_base_server_access``
  names root |mdash| not even when it asks for the system server, the
  scheduler or the system controller. A value that is not a uint32 is
  ``PMIX_ERR_BAD_PARAM``.
* ``PMIX_SERVER_NSPACE`` (char\*) |mdash| connect to the server of the given
  namespace.
* ``PMIX_SERVER_PIDINFO`` (pid_t) |mdash| connect to the server embedded in the
  process with the given PID.
* ``PMIX_TCP_URI`` (char\*) |mdash| URI of the server to connect to, or a file
  name containing it in the form ``file:<name of file>``. For this and
  ``PMIX_SERVER_URI``, a TCP URI is refused with ``PMIX_ERR_NOT_SUPPORTED``
  and no connection is made: pass the server's local-socket (``usock://``)
  URI, or, for a server of a release before v7.0, its file.
* ``PMIX_TOOL_ATTACHMENT_FILE`` (char\*) |mdash| file containing the connection
  information to be used for attaching to a server.
* ``PMIX_CONNECT_TO_SCHEDULER`` (bool) |mdash| connect to the system scheduler.
* ``PMIX_CONNECT_TO_SYS_CONTROLLER`` (bool) |mdash| connect to the system
  controller.
* ``PMIX_SERVER_HOSTNAME`` (char\*) |mdash| the node on which the target server is
  located.
* ``PMIX_MYSERVER_URI`` (char\*) |mdash| the URI of this process's own local
  socket, used when the process itself accepts connections. It is the URI
  to hand a process of this release that is to connect back, such as a
  launcher (``PMIX_LAUNCHER_RNDZ_URI``). To give this process's address to
  a process of a release before v7.0, use ``PMIX_SERVER_URI`` instead.
* ``PMIX_CONNECTION_ORDER`` (char\*) |mdash| comma-delimited list of
  connection-target attributes (e.g., ``PMIX_CONNECT_TO_SCHEDULER``,
  ``PMIX_CONNECT_TO_SYS_CONTROLLER``, ``PMIX_CONNECT_TO_SYSTEM``) defining the
  order, first to last, in which connections are attempted. Unless the final entry
  is an "only" flag, the tool falls back to the local server if no listed target
  succeeds. Each entry must be one of ``PMIX_CONNECT_SYSTEM_FIRST``,
  ``PMIX_CONNECT_TO_SYSTEM``, ``PMIX_CONNECT_TO_SCHEDULER`` or
  ``PMIX_CONNECT_TO_SYS_CONTROLLER``, given by name or by its string value,
  with no surrounding spaces; any other entry is ``PMIX_ERR_BAD_PARAM``.
* ``PMIX_CONNECT_MAX_RETRIES`` (uint32_t) |mdash| maximum number of times to
  attempt connecting to the server.
* ``PMIX_CONNECT_RETRY_DELAY`` (uint32_t) |mdash| time, in seconds, between
  connection attempts.
* ``PMIX_TIMEOUT`` (int) |mdash| time, in seconds, for the tool to connect to
  its server and receive its job data. Past it the call fails with
  ``PMIX_ERR_TIMEOUT``; a tool given ``PMIX_TOOL_CONNECT_OPTIONAL`` that had
  not yet connected goes on without a server instead. The wait for a
  debugger to release the tool is not part of it. With 0, or no
  ``PMIX_TIMEOUT``, each step of the connection is bounded by the
  ``ptl_base_handshake_wait_time`` parameter (60 seconds by default, and no
  bound if it is 0), and the job data is waited for as long as the
  connection lasts.
* ``PMIX_PRIMARY_SERVER`` (bool) |mdash| designate the server being connected to as
  the tool's primary server once the connection is established.

Launcher attributes
^^^^^^^^^^^^^^^^^^^

These attributes apply to a tool that declares itself a launcher via
``PMIX_LAUNCHER``.

* ``PMIX_LAUNCHER_RENDEZVOUS_FILE`` (char\*) |mdash| pathname of the file in which
  the launcher's connection information is to be stored. The launcher writes it
  whether or not it connects to a server (``PMIX_TOOL_DO_NOT_CONNECT``). A file
  already at the name is replaced if the process that wrote it no longer runs;
  one that a running process holds fails the init, with a message.
* ``PMIX_LAUNCHER_DAEMON`` (char\*) |mdash| path to an executable to use as the
  launcher's backend daemon, replacing the launcher's own. The user is responsible
  for ensuring compatibility with the host launcher.
* ``PMIX_EXEC_AGENT`` (char\*) |mdash| path to an executable that the launcher's
  backend daemons fork/exec in place of the actual application processes. The
  daemon passes the application's full command line to the exec agent, which is
  responsible for exec'ing the application in its own place and does not connect
  back to the daemon.
* ``PMIX_LAUNCH_DIRECTIVES`` (pmix_data_array_t\*) |mdash| an array of
  ``pmix_info_t`` containing directives for the launcher; a convenience attribute
  allowing all directives to be retrieved with a single ``PMIx_Get`` call.

Behavioral attributes
^^^^^^^^^^^^^^^^^^^^^^

* ``PMIX_FWD_STDIN`` (bool) |mdash| forward this process's ``stdin`` to the
  target processes.
* ``PMIX_NOHUP`` (bool) |mdash| any processes started on behalf of the calling
  tool (or the specified namespace) should continue running after the tool
  disconnects from its server.
* ``PMIX_IOF_LOCAL_OUTPUT`` (bool) |mdash| write forwarded output streams to the
  local ``stdout``/``stderr`` (the default for tools).
* ``PMIX_SERVER_TMPDIR`` (char\*) |mdash| temporary directory where the PMIx
  server places its rendezvous connection files. Defaults to the
  ``PMIX_SERVER_TMPDIR`` environment variable, if set.
* ``PMIX_SYSTEM_TMPDIR`` (char\*) |mdash| temporary directory used for the
  system-level server rendezvous point. Defaults to the ``PMIX_SYSTEM_TMPDIR``
  environment variable, if set.
* ``PMIX_BIND_PROGRESS_THREAD`` (char\*) |mdash| comma-delimited ranges of CPUs to
  which the internal PMIx progress thread is to be bound.
* ``PMIX_BIND_REQUIRED`` (bool) |mdash| return an error if the internal PMIx
  progress thread cannot be bound as requested.
* ``PMIX_EXTERNAL_AUX_EVENT_BASE`` (void\*) |mdash| pointer to an ``event_base``
  the library is to use for auxiliary functions (e.g., capturing signals) that
  would otherwise interfere with the host.


RETURN VALUE
------------

Returns ``PMIX_SUCCESS`` on success. On error, a negative value corresponding to
a PMIx error constant is returned, including:

* ``PMIX_ERR_INIT`` |mdash| the PMIx library could not be initialized (for
  example, a usock-only transport was requested, or a tight race between
  concurrent init calls left the library in an unusable state).
* ``PMIX_ERR_BAD_PARAM`` |mdash| an invalid combination of directives was
  supplied (e.g., a namespace without a rank), a connection directive was
  malformed (a value of the wrong type, a server URI that does not parse, or an
  unrecognized ``PMIX_CONNECTION_ORDER`` entry) |mdash| even when the connection
  was marked optional, since no connection was attempted |mdash| or ``proc``
  was ``NULL`` on the initial call.
* ``PMIX_ERR_UNREACH`` |mdash| the requested PMIx server could not be reached and
  the connection was not optional.
* ``PMIX_ERR_TIMEOUT`` |mdash| the ``PMIX_TIMEOUT`` given passed before the
  tool had connected and received its job data; or, without one, the server
  did not answer a step of the connection within
  ``ptl_base_handshake_wait_time``.
* ``PMIX_ERR_INVALID_CRED`` |mdash| the server reached is not one the tool may
  talk to: it runs as a user other than the one expected
  (``PMIX_SERVER_UID``, for one), or the kernel cannot say who runs it.
* ``PMIX_ERR_OUTDATED`` |mdash| the requested PMIx server uses a version of the
  PMIx library older than this one can connect to (v3.2), and the connection was
  not optional. A message naming the server's version is printed.
* ``PMIX_ERR_LOCAL_URI_REQUIRED`` |mdash| the tool was given the server's TCP
  address - as a URI, or in a file that names no local socket - and the server
  is of v7.0 or later, which offers TCP only to tools of earlier releases. A
  message says to pass the ``usock://`` URI the server reports, or its own
  report file.
* ``PMIX_ERR_NOMEM`` |mdash| the library could not allocate required internal
  storage.
* ``PMIX_ERR_EXISTS`` |mdash| the namespace and rank the tool was to connect
  as already have a connection, and the tool did not come up under a
  namespace of its own (see ``PMIX_TOOL_NSPACE``).
* ``PMIX_ERR_NOT_SUPPORTED`` |mdash| among other causes, the tool would join a
  namespace whose processes use a wire format its library does not have.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.

A ``PMIx_tool_init`` refused for its input before the library is set up
|mdash| the ``PMIX_ERR_BAD_PARAM`` cases above, other than a malformed
connection directive |mdash| leaves the library as it found it, and the tool may
call ``PMIx_tool_init`` again. After any other failure the library cannot be
initialized again in this process: later calls return ``PMIX_ERR_INIT``.


NOTES
-----

``PMIx_tool_init`` is intended for use by *tool* processes |mdash| debuggers,
profilers, and workflow managers |mdash| that may or may not have been registered
with a PMIx server before being started. Processes that were registered as
*clients* before being started should instead call
:ref:`PMIx_Init(3) <man3-PMIx_Init>`, and processes hosting a PMIx server on
behalf of a resource manager should call
:ref:`PMIx_server_init(3) <man3-PMIx_server_init>`.

A tool is restricted to the ``hash`` component of the GDS framework for
interacting with a server's data store.

After initialization, a tool may establish additional server connections with
:ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>` and select
among them with :ref:`PMIx_tool_set_server(3) <man3-PMIx_tool_set_server>`.


.. seealso::
   :ref:`PMIx_tool_finalize(3) <man3-PMIx_tool_finalize>`,
   :ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>`,
   :ref:`PMIx_tool_disconnect(3) <man3-PMIx_tool_disconnect>`,
   :ref:`PMIx_tool_get_servers(3) <man3-PMIx_tool_get_servers>`,
   :ref:`PMIx_tool_is_connected(3) <man3-PMIx_tool_is_connected>`,
   :ref:`PMIx_tool_set_server(3) <man3-PMIx_tool_set_server>`,
   :ref:`PMIx_Init(3) <man3-PMIx_Init>`,
   :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_proc_t(5) <man5-pmix_proc_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`
