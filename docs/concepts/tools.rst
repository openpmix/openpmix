.. _std-chap-api-tools:

Tools and Debuggers
===================

The term *tool* widely refers to programs executed by the user or system
administrator on a command line. Tools frequently interact with either the SMS,
user applications, or both to perform administrative and support functions. For
example, a debugger tool might be used to remotely control the processes of a
parallel application, monitoring their behavior on a step-by-step basis.
Historically, such tools were custom-written for each specific host environment
due to the customized and/or proprietary nature of the environment's
interfaces.

The advent of PMIx offers the possibility for creating portable tools capable
of interacting with multiple RMs without modification. Possible use-cases
include:

* querying the status of scheduling queues and estimated allocation time for
  various resource options

* job submission and allocation requests

* querying job status for executing applications

* launching, monitoring, and debugging applications

Enabling these capabilities requires some extensions to the PMIx Standard (both
in terms of APIs and attributes), and utilization of client-side APIs for more
tool-oriented purposes.

This chapter defines specific APIs related to tools, provides tool developers
with an overview of the support provided by PMIx, and serves to guide RM
vendors regarding roles and responsibilities of RMs to support tools. As the
number of tool-specific APIs and attributes is fairly small, the bulk of the
chapter serves to provide a "theory of operation" for tools and debuggers.
Description of the APIs themselves is therefore deferred to the Section
:ref:`std-chap-api-tools-apis` later in the chapter.


.. _std-chap-api-tools-cnct:

Connection Mechanisms
---------------------

The key to supporting tools lies in providing mechanisms by which a tool can
connect to a PMIx server. Application processes are able to connect because
their local RM daemon provides them with the necessary contact information upon
execution. A command-line tool, however, isn't spawned by an RM daemon, and
therefore lacks the information required for rendezvous with a PMIx server.

Once a tool has started, it initializes PMIx as a tool (via
:ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`) if its access is restricted to
PMIx-based informational services such as :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>`. However, if the tool intends to start jobs, then it
must include the :pmix:attr:`PMIX_LAUNCHER` attribute to inform the library of
that intent so that the library can initialize and provide access to the
corresponding support.

Support for tools requires that the PMIx server be initialized with an
appropriate attribute indicating that tool connections are to be allowed.
Separate attributes are provided to "fine-tune" this permission by allowing the
environment to independently enable (or disable) connections from tools
executing on nodes other than the one hosting the server itself. The PMIx
server library shall provide an opportunity for the host environment to
authenticate and approve each connection request from a specific tool by
calling the :ref:`pmix_server_tool_connection_fn_t <man5-pmix_server_module_t>`
"hook" provided in the server module for that purpose. Servers in environments
that do not provide this "hook" shall automatically reject all tool connection
requests.

Tools can connect to any local or remote PMIx server provided they are either
explicitly given the required connection information, or are able to discover
it via one of several defined rendezvous protocols. Connection discovery
centers around the existence of *rendezvous files* containing the necessary
connection information, as illustrated in Fig. :ref:`std-fig-rndvz`.

.. _std-fig-rndvz:

.. figure:: /images/concepts/rndvz.png
   :align: center

   Tool rendezvous files

The contents of each rendezvous file are specific to a given PMIx
implementation, but should at least contain the namespace and rank of the
server along with its connection URI. Note that tools linked to one PMIx
implementation are therefore unlikely to successfully connect to PMIx server
libraries from another implementation.

The top of the directory tree is defined by either the
:pmix:attr:`PMIX_SYSTEM_TMPDIR` attribute (if given) or the ``TMPDIR``
environmental variable. PMIx servers that are designated as *system servers* by
including the :pmix:attr:`PMIX_SERVER_SYSTEM_SUPPORT` attribute when calling
:ref:`PMIx_server_init(3) <man3-PMIx_server_init>` will create a rendezvous
file in this top-level directory. The filename will be of the form
*pmix.sys.hostname*, where *hostname* is the string returned by the
``gethostname`` system call. Note that only one PMIx server on a node can be
designated as the system server.

Non-system PMIx servers will create a set of three rendezvous files in the
directory defined by either the :pmix:attr:`PMIX_SERVER_TMPDIR` attribute or
the ``TMPDIR`` environmental variable:

* *pmix.host.tool.nspace* where *host* is the string returned by the
  ``gethostname`` system call and *nspace* is the namespace of the server.

* *pmix.host.tool.pid* where *host* is the string returned by the
  ``gethostname`` system call and *pid* is the PID of the server.

* *pmix.host.tool* where *host* is the string returned by the ``gethostname``
  system call. Note that servers which are not given a namespace-specific
  :pmix:attr:`PMIX_SERVER_TMPDIR` attribute may not generate this file due to
  conflicts should multiple servers be present on the node.

The files are identical and may be implemented as symlinks to a single
instance. The individual file names are composed so as to aid the search
process should a tool wish to connect to a server identified by its namespace
or PID.

Servers will additionally provide a rendezvous file in any given location if
the path (either absolute or relative) and filename is specified either during
:ref:`PMIx_server_init(3) <man3-PMIx_server_init>` using the
:pmix:attr:`PMIX_LAUNCHER_RENDEZVOUS_FILE` attribute, or by the
``PMIX_LAUNCHER_RNDZ_FILE`` environmental variable prior to executing the
process containing the server. This latter mechanism may be the preferred
mechanism for tools such as debuggers that need to fork/exec a launcher (e.g.,
"mpiexec") and then rendezvous with it. This is described in more detail in
Section :ref:`std-chap-api-tools-indirect`.

Rendezvous file ownerships are set to the UID and GID of the server that
created them, with permissions set according to the desires of the
implementation and/or system administrator policy. All connection attempts are
first governed by read access privileges to the target rendezvous file - thus,
the combination of permissions, UID, and GID of the rendezvous files act as a
first-level of security for tool access.

A tool may connect to as many servers at one time as the implementation
supports, but is limited to designating only one such connection as its
*primary* server. This is done to avoid confusion when the tool calls an API as
to which server should service the request. The first server the tool connects
to is automatically designated as the *primary* server.

Tools are allowed to change their primary server at any time via the
:ref:`PMIx_tool_set_server(3) <man3-PMIx_tool_set_server>` API, and to
connect/disconnect from a server as many times as desired. Note that standing
requests (e.g., event registrations) with the current primary server may be
lost and/or may not be transferred when transitioning to another primary server
- PMIx implementors are not required to maintain or transfer state across
tool-server connections.

Tool process identifiers are assigned by one of the following methods:

* If :pmix:attr:`PMIX_TOOL_NSPACE` is given, then the namespace of the tool
  will be assigned that value.

  * If :pmix:attr:`PMIX_TOOL_RANK` is also given, then the rank of the tool
    will be assigned that value.

  * If :pmix:attr:`PMIX_TOOL_RANK` is not given, then the rank will be set to a
    default value of zero.

* If a process ID is not provided and the tool connects to a server, then one
  will be assigned by the host environment upon connection to that server.

* If a process ID is not provided and the tool does not connect to a server
  (e.g., if :pmix:attr:`PMIX_TOOL_DO_NOT_CONNECT` is given), then the tool
  shall self-assign a unique identifier. This is often done using some
  combination involving hostname and PID.

Tool process identifiers remain constant across servers. Thus, it is critical
that a system-wide unique namespace be provided if the tool itself sets the
identifier, and that host environments provide a system-wide unique identifier
in the case where the identifier is set by the server upon connection. The host
environment is required to reject any connection request that fails to meet
this criterion.

For simplicity, the following descriptions will refer to the:

* ``PMIX_SYSTEM_TMPDIR`` as the directory specified by either the
  :pmix:attr:`PMIX_SYSTEM_TMPDIR` attribute (if given) or the ``TMPDIR``
  environmental variable.

* ``PMIX_SERVER_TMPDIR`` as the directory specified by either the
  :pmix:attr:`PMIX_SERVER_TMPDIR` attribute or the ``TMPDIR`` environmental
  variable.

The rendezvous methods are automatically employed for the initial tool
connection during :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` unless the
:pmix:attr:`PMIX_TOOL_DO_NOT_CONNECT` attribute is specified, and on all
subsequent calls to :ref:`PMIx_tool_attach_to_server(3)
<man3-PMIx_tool_attach_to_server>`.

Rendezvousing with a local server
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Connection to a local PMIx server is pursued according to the following
precedence chain based on attributes contained in the call to the
:ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` or
:ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>` APIs.
Servers to which the tool already holds a connection will be ignored. Except
where noted, the PMIx library will return an error if the specified file cannot
be found, the caller lacks permissions to read it, or the server specified
within the file does not respond to or accept the connection — the library will
not proceed to check for other connection options as the user specified a
particular one to use.

Note that the PMIx implementation may choose to introduce a "delayed
connection" protocol between steps in the precedence chain - i.e., the library
may cycle several times, checking for creation of the rendezvous file each time
after a delay of some period of time, thereby allowing the tool to wait for the
server to create the rendezvous file before either returning an error or
continuing to the next step in the chain.

* If :pmix:attr:`PMIX_TOOL_ATTACHMENT_FILE` is given, then the tool will
  attempt to read the specified file and connect to the server based on the
  information contained within it. The format of the attachment file is
  identical to the rendezvous files described in earlier in this section. An
  error will be returned if the specified file cannot be found.

* If :pmix:attr:`PMIX_SERVER_URI` or :pmix:attr:`PMIX_TCP_URI` is given, then
  connection will be attempted to the server at the specified URI. Note that it
  is an error for both of these attributes to be specified.
  :pmix:attr:`PMIX_SERVER_URI` is the preferred method as it is more
  generalized — :pmix:attr:`PMIX_TCP_URI` is provided for those cases where the
  user specifically wants to use a TCP transport for the connection and wants
  to error out if one isn’t available or cannot be used.

* If :pmix:attr:`PMIX_SERVER_PIDINFO` was provided, then the tool will search
  for a rendezvous file created by a PMIx server of the given PID in the
  ``PMIX_SERVER_TMPDIR`` directory. An error will be returned if a matching
  rendezvous file cannot be found.

* If :pmix:attr:`PMIX_SERVER_NSPACE` is given, then the tool will search for a
  rendezvous file created by a PMIx server of the given namespace in the
  ``PMIX_SERVER_TMPDIR`` directory. An error will be returned if a matching
  rendezvous file cannot be found.

* If :pmix:attr:`PMIX_CONNECT_TO_SYSTEM` is given, then the tool will search
  for a system-level rendezvous file created by a PMIx server in the
  ``PMIX_SYSTEM_TMPDIR`` directory. An error will be returned if a matching
  rendezvous file cannot be found.

* If :pmix:attr:`PMIX_CONNECT_SYSTEM_FIRST` is given, then the tool will look
  for a system-level rendezvous file created by a PMIx server in the
  ``PMIX_SYSTEM_TMPDIR`` directory. If found, then the tool will attempt to
  connect to it. In this case, no error will be returned if the rendezvous file
  is not found or connection is refused — the PMIx library will silently
  continue to the next option.

* By default, the tool will search the directory tree under the
  ``PMIX_SERVER_TMPDIR`` directory for rendezvous files of PMIx servers,
  attempting to connect to each it finds until one accepts the connection. If
  no rendezvous files are found, or all contacted servers refuse connection,
  then the PMIx library will return an error. No "delayed connection" protocols
  may be utilized at this point.

Note that there can be multiple local servers - one from the system plus others
from launchers and active jobs. The PMIx tool connection search method is not
guaranteed to pick a particular server unless directed to do so. Tools can
obtain a list of servers available on their local node using the
:ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` APIs with the
:pmix:attr:`PMIX_QUERY_AVAIL_SERVERS` key.

Connecting to a remote server
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Connecting to remote servers is complicated due to the lack of access to the
previously-described rendezvous files. Two methods are required to be
supported, both based on the caller having explicit knowledge of either
connection information or a path to a local file that contains such
information:

* If :pmix:attr:`PMIX_TOOL_ATTACHMENT_FILE` is given, then the tool will
  attempt to read the specified file and connect to the server based on the
  information contained within it. The format of the attachment file is
  identical to the rendezvous files described in earlier in this section.

* If :pmix:attr:`PMIX_SERVER_URI` or :pmix:attr:`PMIX_TCP_URI` is given, then
  connection will be attempted to the server at the specified URI. Note that it
  is an error for both of these attributes to be specified.
  :pmix:attr:`PMIX_SERVER_URI` is the preferred method as it is more
  generalized — :pmix:attr:`PMIX_TCP_URI` is provided for those cases where the
  user specifically wants to use the TCP transport for the connection and wants
  to error out if it isn’t available or cannot be used.

Additional methods may be provided by particular PMIx implementations. For
example, the tool may use *ssh* to launch a *probe* process onto the remote
node so that the probe can search the ``PMIX_SYSTEM_TMPDIR`` and
``PMIX_SERVER_TMPDIR`` directories for rendezvous files, relaying the
discovered information back to the requesting tool. If sufficient information
is found to allow for remote connection, then the tool can use it to establish
the connection. Note that this method is not required to be supported - it is
provided here as an example and left to the discretion of PMIx implementors.

Attaching to running jobs
^^^^^^^^^^^^^^^^^^^^^^^^^

When attaching to a running job, the tool must connect to a PMIx server that is
associated with that job - e.g., a server residing in the host environment's
local daemon that spawned one or more of the job's processes, or the server
residing in the launcher that is overseeing the job. Identifying an appropriate
server can sometimes prove challenging, particularly in an environment where
multiple job launchers may be in operation, possibly under control of the same
user.

In cases where the user has only the one job of interest in operation on the
local node (e.g., when engaged in an interactive session on the node from which
the launcher was executed), the normal rendezvous file discovery method can
often be used to successfully connect to the target job, even in the presence
of jobs executed by other users. The permissions and security authorizations
can, in many cases, reliably ensure that only the one connection can be made.
However, this is not guaranteed in all cases.

The most common method, therefore, for attaching to a running job is to specify
either the PID of the job's launcher or the namespace of the launcher's job
(note that the launcher's namespace frequently differs from the namespace of
the job it has launched). Unless the application processes themselves act as
PMIx servers, connection must be to the servers in the daemons that oversee the
application. This is typically either daemons specifically started by the job's
launcher process, or daemons belonging to the host environment, that are
responsible for starting the application's processes and oversee their
execution.

Identifying the correct PID or namespace can be accomplished in a variety of
ways, including:

* Using typical OS or host environment tools to obtain a listing of active jobs
  and perusing those to find the target launcher.

* Using a PMIx-based tool attached to a system-level server to query the active
  jobs and their command lines, thereby identifying the application of interest
  and its associated launcher.

* Manually recording the PID of the launcher upon starting the job.

Once the namespace and/or PID of the target server has been identified, either
of the previous methods can be used to connect to it.


.. _std-api-tools-attributes-tool:

Tool initialization attributes
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The following attributes are passed to the :ref:`PMIx_tool_init(3)
<man3-PMIx_tool_init>` API for use when initializing the PMIx library.

* :pmix:attr:`PMIX_TOOL_NSPACE` (char\*) |mdash| Name of the namespace to use
  for this tool.

* :pmix:attr:`PMIX_TOOL_RANK` (uint32_t) |mdash| Rank of this tool.

* :pmix:attr:`PMIX_LAUNCHER` (bool) |mdash| Tool is a launcher and needs to
  create rendezvous files.


.. _std-api-tools-envars-tool:

Tool initialization environmental variables
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The following environmental variables are used during :ref:`PMIx_tool_init(3)
<man3-PMIx_tool_init>` and :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`
to control various rendezvous-related operations when the process is started
manually (e.g., on a command line) or by a fork/exec-like operation.

* ``PMIX_LAUNCHER_RNDZ_URI`` |mdash| The spawned tool is to be connected back
  to the spawning tool using the given URI so that the spawning tool can
  provide directives (e.g., a :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` command)
  to it.

* ``PMIX_LAUNCHER_RNDZ_FILE`` |mdash| If the specified file does not exist,
  this variable contains the absolute path of the file where the spawned tool
  is to store its connection information so that the spawning tool can connect
  to it. If the file does exist, it contains the information specifying the
  server to which the spawned tool is to connect.

* ``PMIX_KEEPALIVE_PIPE`` |mdash| An integer ``read``-end of a POSIX pipe that
  the tool should monitor for closure, thereby indicating that the parent tool
  has terminated. Used. for example, when a tool fork/exec's an intermediate
  launcher that should self-terminate if the originating tool exits. Note that
  these environmental variables should be cleared from the environment after
  use and prior to forking child processes to avoid potentially unexpected
  behavior by the child processes.


.. _std-api-struct-attributes-connection:

Tool connection attributes
^^^^^^^^^^^^^^^^^^^^^^^^^^

These attributes are defined to assist PMIx-enabled tools to connect with a
PMIx server by passing them into either the :ref:`PMIx_tool_init(3)
<man3-PMIx_tool_init>` or the :ref:`PMIx_tool_attach_to_server(3)
<man3-PMIx_tool_attach_to_server>` APIs - thus, they are not typically accessed
via the :ref:`PMIx_Get(3) <man3-PMIx_Get>` API.

* :pmix:attr:`PMIX_SERVER_PIDINFO` (pid_t) |mdash| PID of the target PMIx
  server for a tool.

* :pmix:attr:`PMIX_CONNECT_TO_SYSTEM` (bool) |mdash| The requester requires
  that a connection be made only to a local, system-level PMIx server.

* :pmix:attr:`PMIX_CONNECT_SYSTEM_FIRST` (bool) |mdash| Preferentially, look
  for a system-level PMIx server first.

* :pmix:attr:`PMIX_SERVER_URI` (char\*) |mdash| URI of the PMIx server to be
  contacted.

* :pmix:attr:`PMIX_SERVER_HOSTNAME` (char\*) |mdash| Host where target PMIx
  server is located.

* :pmix:attr:`PMIX_CONNECT_MAX_RETRIES` (uint32_t) |mdash| Maximum number of
  times to try to connect to PMIx server - the default value is implementation
  specific.

* :pmix:attr:`PMIX_CONNECT_RETRY_DELAY` (uint32_t) |mdash| Time in seconds
  between connection attempts to a PMIx server - the default value is
  implementation specific.

* :pmix:attr:`PMIX_TOOL_DO_NOT_CONNECT` (bool) |mdash| The tool wants to use
  internal PMIx support, but does not want to connect to a PMIx server.

* :pmix:attr:`PMIX_TOOL_CONNECT_OPTIONAL` (bool) |mdash| The tool shall connect
  to a server if available, but otherwise continue to operate unconnected.

* :pmix:attr:`PMIX_TOOL_ATTACHMENT_FILE` (char\*) |mdash| Pathname of file
  containing connection information to be used for attaching to a specific
  server.

* :pmix:attr:`PMIX_LAUNCHER_RENDEZVOUS_FILE` (char\*) |mdash| Pathname of file
  where the launcher is to store its connection information so that the
  spawning tool can connect to it.

* :pmix:attr:`PMIX_PRIMARY_SERVER` (bool) |mdash| The server to which the tool
  is connecting shall be designated the *primary* server once connection has
  been accomplished.

* :pmix:attr:`PMIX_WAIT_FOR_CONNECTION` (bool) |mdash| Wait until the specified
  process has connected to the requesting tool or server, or the operation
  times out (if the :pmix:attr:`PMIX_TIMEOUT` directive is included in the
  request).


.. _std-chap-api-tools-launch:

Launching Applications with Tools
---------------------------------

Tool-directed launches require that the tool include the
:pmix:attr:`PMIX_LAUNCHER` attribute when calling :ref:`PMIx_tool_init(3)
<man3-PMIx_tool_init>`. Two launch modes are supported:

* *Direct launch* where the tool itself is directly responsible for launching
  all processes, including debugger daemons, using either the RM or daemons
  launched by the tool – i.e., there is no *intermediate launcher* (IL) such as
  *mpiexec*. The case where the tool is self-contained (i.e., uses its own
  daemons without interacting with an external entity such as the RM) lies
  outside the scope of this Standard; and

* *Indirect launch* where all processes are started via an IL such as *mpiexec*
  and the tool itself is not directly involved in launching application
  processes or debugger daemons. Note that the IL may utilize the RM to launch
  processes and/or daemons under the tool's direction.

Either of these methods can be executed interactively or by a batch script.
Note that not all host environments may support the direct launch method.


.. _std-chap-api-tools-direct:

Direct launch
^^^^^^^^^^^^^

In the direct-launch use-case (Fig. :ref:`std-fig-dlaunch`), the tool itself
performs the role of the launcher. Once invoked, the tool connects to an
appropriate PMIx server - e.g., a system-level server hosted by the RM. The
tool is responsible for assembling the description of the application to be
launched (e.g., by parsing its command line) into a spawn request containing an
array of :ref:`pmix_app_t(5) <man5-pmix_app_t>` applications and
:ref:`pmix_info_t(5) <man5-pmix_info_t>` job-level information. An allocation
of resources may or may not have been made in advance – if not, then the spawn
request must include allocation request information.

.. _std-fig-dlaunch:

.. figure:: /images/concepts/directlaunch.png
   :align: center

   Direct Launch

In addition to the attributes described in :ref:`PMIx_Spawn(3)
<man3-PMIx_Spawn>`, the tool may optionally wish to include the following
tool-specific attributes in the *job_info* argument to that API (the
debugger-related attributes are discussed in more detail in Section
:ref:`std-chap-api-tools-debuggers`):

* :pmix:attr:`PMIX_FWD_STDIN` (pmix_rank_t) |mdash| The requester intends to
  push information from its ``stdin`` to the indicated process. The local spawn
  agent should, therefore, ensure that the ``stdin`` channel to that process
  remains available. A rank of ``PMIX_RANK_WILDCARD`` indicates that all
  processes in the spawned job are potential recipients. The requester will
  issue a call to :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>` to initiate the
  actual forwarding of information to specified targets - this attribute simply
  requests that the IL retain the ability to forward the information to the
  designated targets.

* :pmix:attr:`PMIX_FWD_STDOUT` (bool) |mdash| Requests that the ability to
  forward the ``stdout`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDERR` (bool) |mdash| Requests that the ability to
  forward the ``stderr`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDDIAG` (bool) |mdash| Requests that the ability to
  forward the diagnostic channel (if it exists) of the spawned processes be
  maintained. The requester will issue a call to :ref:`PMIx_IOF_pull(3)
  <man3-PMIx_IOF_pull>` to specify the callback function and other options for
  delivery of the forwarded output.

* :pmix:attr:`PMIX_IOF_CACHE_SIZE` (uint32_t) |mdash| The requested size of the
  PMIx server cache in bytes for each specified channel. By default, the server
  is allowed (but not required) to drop all bytes received beyond the max size.

* :pmix:attr:`PMIX_IOF_DROP_OLDEST` (bool) |mdash| In an overflow situation,
  the PMIx server is to drop the oldest bytes to make room in the cache.

* :pmix:attr:`PMIX_IOF_DROP_NEWEST` (bool) |mdash| In an overflow situation,
  the PMIx server is to drop any new bytes received until room becomes
  available in the cache (default).

* :pmix:attr:`PMIX_IOF_BUFFERING_SIZE` (uint32_t) |mdash| Requests that IO on
  the specified channel(s) be aggregated in the PMIx tool library until the
  specified number of bytes is collected to avoid being called every time a
  block of IO arrives. The PMIx tool library will execute the callback and
  reset the collection counter whenever the specified number of bytes becomes
  available. Any remaining buffered data will be *flushed* to the callback upon
  a call to deregister the respective channel.

* :pmix:attr:`PMIX_IOF_BUFFERING_TIME` (uint32_t) |mdash| Max time in seconds
  to buffer IO before delivering it. Used in conjunction with buffering size,
  this prevents IO from being held indefinitely while waiting for another
  payload to arrive.

* :pmix:attr:`PMIX_IOF_OUTPUT_RAW` (bool) |mdash| Do not buffer output to be
  written as complete lines - output characters as the stream delivers them

* :pmix:attr:`PMIX_IOF_TAG_OUTPUT` (bool) |mdash| Requests that output be
  prefixed with the nspace,rank of the source and a string identifying the
  channel (``stdout``, ``stderr``, etc.).

* :pmix:attr:`PMIX_IOF_TIMESTAMP_OUTPUT` (bool) |mdash| Requests that output be
  marked with the time at which the data was received by the tool - note that
  this will differ from the time at which the data was collected from the
  source.

* :pmix:attr:`PMIX_IOF_XML_OUTPUT` (bool) |mdash| Requests that output be
  formatted in XML.

* :pmix:attr:`PMIX_IOF_RANK_OUTPUT` (bool) |mdash| Tag output with the rank it
  came from

* :pmix:attr:`PMIX_IOF_OUTPUT_TO_FILE` (char\*) |mdash| Direct application
  output into files of form "<filename>.<nspace>.<rank>.stdout" (for
  ``stdout``) and "<filename>.<nspace>.<rank>.stderr" (for ``stderr``). If
  :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the ``stdout``
  file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_OUTPUT_TO_DIRECTORY` (char\*) |mdash| Direct application
  output into files of form "<directory>/<nspace>/rank.<rank>/stdout" (for
  ``stdout``) and "<directory>/<nspace>/rank.<rank>/stderr" (for ``stderr``).
  If :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the
  ``stdout`` file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_FILE_PATTERN` (bool) |mdash| Specified output file is to
  be treated as a pattern and not automatically annotated by nspace, rank, or
  other parameters. The pattern can use ``%n`` for the namespace, and ``%r``
  for the rank wherever those quantities are to be placed. The resulting
  filename will be appended with ".stdout" for the ``stdout`` stream and
  ".stderr" for the ``stderr`` stream. If
  :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the ``stdout``
  file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_FILE_ONLY` (bool) |mdash| Output only into designated
  files - do not also output a copy to the console's stdout/stderr

* :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` (bool) |mdash| Merge stdout and
  stderr streams from application procs

* :pmix:attr:`PMIX_NOHUP` (bool) |mdash| Any processes started on behalf of the
  calling tool (or the specified namespace, if such specification is included
  in the list of attributes) should continue after the tool disconnects from
  its server.

* :pmix:attr:`PMIX_NOTIFY_JOB_EVENTS` (bool) |mdash| Requests that the launcher
  generate the ``PMIX_EVENT_JOB_START``, ``PMIX_LAUNCH_COMPLETE``, and
  ``PMIX_EVENT_JOB_END`` events. Each event is to include at least the
  namespace of the corresponding job and a :pmix:attr:`PMIX_EVENT_TIMESTAMP`
  indicating the time the event occurred. Note that the requester must register
  for these individual events, or capture and process them by registering a
  default event handler instead of individual handlers and then process the
  events based on the returned status code. Another common method is to
  register one event handler for all job-related events, with a separate
  handler for non-job events - see :ref:`PMIx_Register_event_handler(3)
  <man3-PMIx_Register_event_handler>` for details.

* :pmix:attr:`PMIX_NOTIFY_COMPLETION` (bool) |mdash| Requests that the launcher
  generate the ``PMIX_EVENT_JOB_END`` event for normal or abnormal termination
  of the spawned job. The event shall include the returned status code
  (:pmix:attr:`PMIX_JOB_TERM_STATUS`) for the corresponding job; the identity
  (:pmix:attr:`PMIX_PROCID`) and exit status (:pmix:attr:`PMIX_EXIT_CODE`) of
  the first failed process, if applicable; and a
  :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the termination
  occurred. Note that the requester must register for the event or capture and
  process it within a default event handler.

* :pmix:attr:`PMIX_LOG_JOB_EVENTS` (bool) |mdash| Requests that the launcher
  log the ``PMIX_EVENT_JOB_START``, ``PMIX_LAUNCH_COMPLETE``, and
  ``PMIX_EVENT_JOB_END`` events using :ref:`PMIx_Log(3) <man3-PMIx_Log>`,
  subject to the logging attributes of Section
  :ref:`std-api-struct-attributes-log`.

* :pmix:attr:`PMIX_LOG_COMPLETION` (bool) |mdash| Requests that the launcher
  log the ``PMIX_EVENT_JOB_END`` event for normal or abnormal termination of
  the spawned job using :ref:`PMIx_Log(3) <man3-PMIx_Log>`, subject to the
  logging attributes of Section :ref:`std-api-struct-attributes-log`. The event
  shall include the returned status code (:pmix:attr:`PMIX_JOB_TERM_STATUS`)
  for the corresponding job; the identity (:pmix:attr:`PMIX_PROCID`) and exit
  status (:pmix:attr:`PMIX_EXIT_CODE`) of the first failed process, if
  applicable; and a :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the
  termination occurred.

* :pmix:attr:`PMIX_DEBUG_STOP_ON_EXEC` (bool) |mdash| Included in either the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array in a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>` description (if the directive applies only to that
  application) or in the *job_info* array if it applies to all applications in
  the given spawn request. Indicates that the application is being spawned
  under a debugger, and that the local launch agent is to pause the resulting
  application processes on first instruction for debugger attach. The launcher
  (RM or IL) is to generate the ``PMIX_LAUNCH_COMPLETE`` event when all
  processes are stopped at the exec point.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` (bool) |mdash| Included in either the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array in a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>` description (if the directive applies only to that
  application) or in the *job_info* array if it applies to all applications in
  the given spawn request. Indicates that the specified application is being
  spawned under a debugger. The PMIx client library in each resulting
  application process shall notify its PMIx server that it is pausing and then
  pause during :ref:`PMIx_Init(3) <man3-PMIx_Init>` of the spawned processes
  until either released by debugger modification of an appropriate variable or
  receipt of the ``PMIX_DEBUGGER_RELEASE`` event. The launcher (RM or IL) is
  responsible for generating the ``PMIX_READY_FOR_DEBUG`` event (stipulating a
  breakpoint of "pmix-init") when all processes have reached the pause point.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_APP` (varies) |mdash| Direct specified ranks
  to stop at application-specific point and notify they are ready-to-debug. The
  attribute's value can be any of three data types:

  * bool - true indicating all ranks

  * :ref:`pmix_rank_t(5) <man5-pmix_rank_t>` - the rank of one proc, or
    ``PMIX_RANK_WILDCARD`` for all

  * a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` if an array of
    individual processes are specified

  The resulting application processes are to notify their server (by generating
  the ``PMIX_READY_FOR_DEBUG`` event) when they reach some
  application-determined location - the event shall include the
  :pmix:attr:`PMIX_BREAKPOINT` attribute indicating where the application has
  stopped. The application shall pause at that point until released by debugger
  modification of an appropriate variable. The launcher (RM or IL) is
  responsible for generating the ``PMIX_READY_FOR_DEBUG`` event when all
  processes have indicated they are at the pause point.

.. admonition:: Advice to users

   The :pmix:attr:`PMIX_IOF_FILE_ONLY` indicates output is directed to files
   and no copy is sent back to the application. For example, this can be
   combined with :pmix:attr:`PMIX_IOF_OUTPUT_TO_FILE` or
   :pmix:attr:`PMIX_IOF_OUTPUT_TO_DIRECTORY` to only output to files.

The tool then calls the :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` API so that the
PMIx library can communicate the spawn request to the server.

Upon receipt, the PMIx server library passes the spawn request to its host RM
daemon for processing via the :ref:`pmix_server_spawn_fn_t
<man5-pmix_server_module_t>` server module function. If this callback was not
provided, then the PMIx server library will return the
``PMIX_ERR_NOT_SUPPORTED`` error status.

If an allocation must be made, then the host environment is responsible for
communicating the request to its associated scheduler. Once resources are
available, the host environment initiates the launch process to start the job.
The host environment must parse the spawn request for relevant directives,
returning an error if any required directive cannot be supported. Optional
directives may be ignored if they cannot be supported.

Any error while executing the spawn request must be returned by
:ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` to the requester. Once the spawn request
has succeeded in starting the specified processes, the request will return
``PMIX_SUCCESS`` back to the requester along with the namespace of the started
job. Upon termination of the spawned job, the host environment must generate a
``PMIX_EVENT_JOB_END`` event for normal or abnormal termination if requested to
do so. The event shall include:

* the returned status code (:pmix:attr:`PMIX_JOB_TERM_STATUS`) for the
  corresponding job;

* the identity (:pmix:attr:`PMIX_PROCID`) and exit status
  (:pmix:attr:`PMIX_EXIT_CODE`) of the first failed process, if applicable;

* a :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the termination
  occurred; plus

* any other info provided by the host environment.


.. _std-chap-api-tools-indirect:

Indirect launch
^^^^^^^^^^^^^^^

In the indirect launch use-case, the application processes are started via an
intermediate launcher (e.g., *mpiexec*) that is itself started by the tool (see
Fig :ref:`std-fig-indirlnch`). Thus, at a high level, this is a two-stage
launch procedure to start the application: the tool (henceforth referred to as
the *initiator*) starts the IL, which then starts the applications. In
practice, additional steps may be involved if, for example, the IL starts its
own daemons to shepherd the application processes.

A key aspect of this operational mode is the avoidance of any requirement that
the initiator parse and/or understand the command line of the IL. Instead, the
indirect launch procedure supports either of two methods: one where the
initiator assumes responsibility for parsing its command line to obtain the
application as well as the IL and its options, and another where the initiator
defers the command line parsing to the IL. Both of these methods are described
in the following sections.


.. _std-chap-api-tools-indirect-tool:

Initiator-based command line parsing
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

This method utilizes a first call to the :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`
API to start the IL itself, and then uses a second call to :ref:`PMIx_Spawn(3)
<man3-PMIx_Spawn>` to request that the IL spawn the actual job. The burden of
analyzing the initial command line to separately identify the IL's command line
from the application itself falls upon the initiator. An example is provided
below:

.. code-block:: text

   $ initiator --launcher "mpiexec --verbose" -n 3 ./app <appoptions>

The initiator spawns the IL using the same procedure for launching an
application - it begins by assembling the description of the IL into a spawn
request containing an array of :ref:`pmix_app_t(5) <man5-pmix_app_t>` and
:ref:`pmix_info_t(5) <man5-pmix_info_t>` job-level information. Note that this
step does not include any information regarding the application itself - only
the launcher is included. In addition, the initiator must include the
rendezvous URI in the environment so the IL knows how to connect back to it.

An allocation of resources for the IL itself may or may not be required – if it
is, then the allocation must be made in advance or the spawn request must
include allocation request information.

.. _std-fig-indirlnch:
.. _std-fig-indirlnch-start:

.. figure:: /images/concepts/indirlnch-start.png
   :align: center

   Indirect Launch - Start

.. _std-fig-indirlnch-end:

.. figure:: /images/concepts/indirlnch-end.png
   :align: center

   Indirect Launch - End

The initiator may optionally wish to include the following tool-specific
attributes in the *job_info* argument to :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`
- note that these attributes refer only to the behavior of the IL itself and
not the eventual job to be launched:

* :pmix:attr:`PMIX_FWD_STDIN` (pmix_rank_t) |mdash| The requester intends to
  push information from its ``stdin`` to the indicated process. The local spawn
  agent should, therefore, ensure that the ``stdin`` channel to that process
  remains available. A rank of ``PMIX_RANK_WILDCARD`` indicates that all
  processes in the spawned job are potential recipients. The requester will
  issue a call to :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>` to initiate the
  actual forwarding of information to specified targets - this attribute simply
  requests that the IL retain the ability to forward the information to the
  designated targets.

* :pmix:attr:`PMIX_FWD_STDOUT` (bool) |mdash| Requests that the ability to
  forward the ``stdout`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDERR` (bool) |mdash| Requests that the ability to
  forward the ``stderr`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDDIAG` (bool) |mdash| Requests that the ability to
  forward the diagnostic channel (if it exists) of the spawned processes be
  maintained. The requester will issue a call to :ref:`PMIx_IOF_pull(3)
  <man3-PMIx_IOF_pull>` to specify the callback function and other options for
  delivery of the forwarded output.

* :pmix:attr:`PMIX_IOF_CACHE_SIZE` (uint32_t) |mdash| The requested size of the
  PMIx server cache in bytes for each specified channel. By default, the server
  is allowed (but not required) to drop all bytes received beyond the max size.

* :pmix:attr:`PMIX_IOF_DROP_OLDEST` (bool) |mdash| In an overflow situation,
  the PMIx server is to drop the oldest bytes to make room in the cache.

* :pmix:attr:`PMIX_IOF_DROP_NEWEST` (bool) |mdash| In an overflow situation,
  the PMIx server is to drop any new bytes received until room becomes
  available in the cache (default).

* :pmix:attr:`PMIX_IOF_BUFFERING_SIZE` (uint32_t) |mdash| Requests that IO on
  the specified channel(s) be aggregated in the PMIx tool library until the
  specified number of bytes is collected to avoid being called every time a
  block of IO arrives. The PMIx tool library will execute the callback and
  reset the collection counter whenever the specified number of bytes becomes
  available. Any remaining buffered data will be *flushed* to the callback upon
  a call to deregister the respective channel.

* :pmix:attr:`PMIX_IOF_BUFFERING_TIME` (uint32_t) |mdash| Max time in seconds
  to buffer IO before delivering it. Used in conjunction with buffering size,
  this prevents IO from being held indefinitely while waiting for another
  payload to arrive.

* :pmix:attr:`PMIX_IOF_TAG_OUTPUT` (bool) |mdash| Requests that output be
  prefixed with the nspace,rank of the source and a string identifying the
  channel (``stdout``, ``stderr``, etc.).

* :pmix:attr:`PMIX_IOF_TIMESTAMP_OUTPUT` (bool) |mdash| Requests that output be
  marked with the time at which the data was received by the tool - note that
  this will differ from the time at which the data was collected from the
  source.

* :pmix:attr:`PMIX_IOF_XML_OUTPUT` (bool) |mdash| Requests that output be
  formatted in XML.

* :pmix:attr:`PMIX_NOHUP` (bool) |mdash| Any processes started on behalf of the
  calling tool (or the specified namespace, if such specification is included
  in the list of attributes) should continue after the tool disconnects from
  its server.

* :pmix:attr:`PMIX_LAUNCHER_DAEMON` (char\*) |mdash| Path to executable that is
  to be used as the backend daemon for the launcher. This replaces the
  launcher's own daemon with the specified executable. Note that the user is
  therefore responsible for ensuring compatibility of the specified executable
  and the host launcher.

* :pmix:attr:`PMIX_FORKEXEC_AGENT` (char\*) |mdash| Path to executable that the
  launcher's backend daemons are to fork/exec in place of the actual
  application processes. The fork/exec agent shall connect back (as a PMIx
  tool) to the launcher's daemon to receive its spawn instructions, and is
  responsible for starting the actual application process it replaced. See
  Section :ref:`std-api-tools-debugger-agent` for details.

* :pmix:attr:`PMIX_EXEC_AGENT` (char\*) |mdash| Path to executable that the
  launcher's backend daemons are to fork/exec in place of the actual
  application processes. The launcher's daemon shall pass the full command line
  of the application on the command line of the exec agent, which shall not
  connect back to the launcher's daemon. The exec agent is responsible for
  exec'ing the specified application process in its own place. See Section
  :ref:`std-api-tools-debugger-agent` for details.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` (bool) |mdash| In this context, the
  initiator is directing the IL to stop in :ref:`PMIx_tool_init(3)
  <man3-PMIx_tool_init>`. This gives the initiator a chance to connect to the
  IL and register for events prior to the IL launching the application job.

and the following optional variables in the environment of the IL:

* ``PMIX_KEEPALIVE_PIPE`` - an integer ``read``-end of a POSIX pipe that the IL
  should monitor for closure, thereby indicating that the initiator has
  terminated.

The initiator then calls the :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` API so that
the PMIx library can either communicate the spawn request to a server (if
connected to one), or locally spawn the IL itself if not connected to a server
and the PMIx implementation includes self-spawn support. :ref:`PMIx_Spawn(3)
<man3-PMIx_Spawn>` shall return an error if neither of these conditions is met.

When initialized by the IL, the :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`
function must perform two operations:

* check for the presence of the ``PMIX_KEEPALIVE_PIPE`` environmental variable
  - if provided, then the library shall monitor the pipe for closure, providing
  a ``PMIX_EVENT_JOB_END`` event when the pipe closes (thereby indicating the
  termination of the initiator). The IL should register for this event after
  completing :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` - the initiator's
  namespace can be obtained via a call to :ref:`PMIx_Get(3) <man3-PMIx_Get>`
  with the :pmix:attr:`PMIX_PARENT_ID` key. Note that this feature will only be
  available if the spawned IL is local to the initiator.

* check for the ``PMIX_LAUNCHER_RNDZ_URI`` environmental parameter - if found,
  the library shall connect back to the initiator using the
  :ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>` API,
  retaining its current server as its primary server.

Once the IL completes :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`, it must
register for the ``PMIX_EVENT_JOB_END`` termination event and then idle until
receiving that event - either directly from the initiator, or from the PMIx
library upon detecting closure of the keepalive pipe. The IL idles in the
intervening time as it is solely acting as a relay (if connected to a server
that is performing the actual application launch) or as a PMIx server
responding to spawn requests.

Upon return from the :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` API, the initiator
should set the spawned IL as its primary server using the
:ref:`PMIx_tool_set_server(3) <man3-PMIx_tool_set_server>` API with the nspace
returned by :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` and any valid rank (a rank
of zero would ordinarily be used as only one IL process is typically started).
It is advisable to set a connection timeout value when calling this function.
The initiator can then proceed to spawn the actual application according to the
procedure described in Section :ref:`std-chap-api-tools-direct`.


.. _std-chap-api-tools-indirect-tool-2:

IL-based command line parsing
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

In the case where the initiator cannot parse its command line, it must defer
that parsing to the IL. A common example is provided below:

.. code-block:: text

   $ initiator mpiexec --verbose -n 3 ./app <appoptions>

For this situation, the initiator proceeds as above with only one notable
exception: instead of calling :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` twice
(once to start the IL and again to start the actual application), the initiator
only calls that API one time:

* The ``app`` parameter passed to the spawn request contains only one
  :ref:`pmix_app_t(5) <man5-pmix_app_t>` that contains the entire command line,
  including both launcher and application(s).

* The launcher executable must be in the ``app.cmd`` field and in
  ``app.argv[0]``, with the rest of the command line appended to the
  ``app.argv`` array.

* Any job-level directives for the IL itself (e.g.,
  :pmix:attr:`PMIX_FORKEXEC_AGENT` or :pmix:attr:`PMIX_FWD_STDOUT`) are
  included in the ``job_info`` parameter of the call to :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>`.

* The job-level directives must include both the :pmix:attr:`PMIX_SPAWN_TOOL`
  attribute indicating that the initiator is spawning a tool, and the
  :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` attribute directing the IL to stop
  during the call to :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`. The latter
  directive allows the initiator to connect to the IL prior to launch of the
  application.

* The ``PMIX_LAUNCHER_RNDZ_URI`` and ``PMIX_KEEPALIVE_PIPE`` environmental
  variables are provided to the launcher in its environment via the ``app.env``
  field.

* The IL must use :ref:`PMIx_Get(3) <man3-PMIx_Get>` with the
  :pmix:attr:`PMIX_LAUNCH_DIRECTIVES` key to obtain any initiator-provided
  directives (e.g., :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` or
  :pmix:attr:`PMIX_DEBUG_STOP_ON_EXEC`) aimed at the application(s) it will
  spawn.

Upon return from :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`, the initiator must:

* use the :ref:`PMIx_tool_set_server(3) <man3-PMIx_tool_set_server>` API to set
  the spawned IL as its primary server

* register with that server to receive the ``PMIX_LAUNCH_COMPLETE`` event. This
  allows the initiator to know when the IL has completed launch of the
  application

* release the IL from its "hold" in :ref:`PMIx_tool_init(3)
  <man3-PMIx_tool_init>` by issuing the ``PMIX_DEBUGGER_RELEASE`` event,
  specifying the IL as the custom range. Upon receipt of the event, the IL is
  free to parse its command line, apply any provided directives, and execute
  the application.

Upon receipt of the ``PMIX_LAUNCH_COMPLETE`` event, the initiator should
register to receive notification of completion of the returned namespace of the
application. Receipt of the ``PMIX_EVENT_JOB_END`` event provides a signal that
the initiator may itself terminate.


.. _std-api-tools-attributes-spawn:

Tool spawn-related attributes
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Tools are free to utilize the spawn attributes available to applications (see
:ref:`std-api-struct-attributes-spawn`) when constructing a spawn request, but
can also utilize the following attributes that are specific to tool-based spawn
operations:

* :pmix:attr:`PMIX_FWD_STDIN` (pmix_rank_t) |mdash| The requester intends to
  push information from its ``stdin`` to the indicated process. The local spawn
  agent should, therefore, ensure that the ``stdin`` channel to that process
  remains available. A rank of ``PMIX_RANK_WILDCARD`` indicates that all
  processes in the spawned job are potential recipients. The requester will
  issue a call to :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>` to initiate the
  actual forwarding of information to specified targets - this attribute simply
  requests that the IL retain the ability to forward the information to the
  designated targets.

* :pmix:attr:`PMIX_FWD_STDOUT` (bool) |mdash| Requests that the ability to
  forward the ``stdout`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDERR` (bool) |mdash| Requests that the ability to
  forward the ``stderr`` of the spawned processes be maintained. The requester
  will issue a call to :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` to specify
  the callback function and other options for delivery of the forwarded output.

* :pmix:attr:`PMIX_FWD_STDDIAG` (bool) |mdash| Requests that the ability to
  forward the diagnostic channel (if it exists) of the spawned processes be
  maintained. The requester will issue a call to :ref:`PMIx_IOF_pull(3)
  <man3-PMIx_IOF_pull>` to specify the callback function and other options for
  delivery of the forwarded output.

* :pmix:attr:`PMIX_NOHUP` (bool) |mdash| Any processes started on behalf of the
  calling tool (or the specified namespace, if such specification is included
  in the list of attributes) should continue after the tool disconnects from
  its server.

* :pmix:attr:`PMIX_LAUNCHER_DAEMON` (char\*) |mdash| Path to executable that is
  to be used as the backend daemon for the launcher. This replaces the
  launcher's own daemon with the specified executable. Note that the user is
  therefore responsible for ensuring compatibility of the specified executable
  and the host launcher.

* :pmix:attr:`PMIX_FORKEXEC_AGENT` (char\*) |mdash| Path to executable that the
  launcher's backend daemons are to fork/exec in place of the actual
  application processes. The fork/exec agent shall connect back (as a PMIx
  tool) to the launcher's daemon to receive its spawn instructions, and is
  responsible for starting the actual application process it replaced. See
  Section :ref:`std-api-tools-debugger-agent` for details.

* :pmix:attr:`PMIX_EXEC_AGENT` (char\*) |mdash| Path to executable that the
  launcher's backend daemons are to fork/exec in place of the actual
  application processes. The launcher's daemon shall pass the full command line
  of the application on the command line of the exec agent, which shall not
  connect back to the launcher's daemon. The exec agent is responsible for
  exec'ing the specified application process in its own place. See Section
  :ref:`std-api-tools-debugger-agent` for details.

* :pmix:attr:`PMIX_LAUNCH_DIRECTIVES` (pmix_data_array_t\*) |mdash| Array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` containing directives for the
  launcher - a convenience attribute for retrieving all directives with a
  single call to :ref:`PMIx_Get(3) <man3-PMIx_Get>`.


.. _std-api-tools-attributes-spawnconst:

Tool rendezvous-related events
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The following constants refer to events relating to rendezvous of a tool and
launcher during spawn of the IL.

* ``PMIX_LAUNCHER_READY`` (-155) |mdash| An application launcher (e.g.,
  *mpiexec*) shall generate this event to signal a tool that started it that
  the launcher is ready to receive directives/commands (e.g.,
  :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`). This is only used when the initiator
  is able to parse the command line itself, or the launcher is started as a
  persistent DVM.


.. _std-chap-api-tools-iof:

IO Forwarding
-------------

Underlying the operation of many tools is a common need to forward ``stdin``
from the tool to targeted processes, and to return ``stdout``/``stderr`` from
those processes to the tool (e.g., for display on the user’s console).
Historically, each tool developer was responsible for creating their own IO
forwarding subsystem. However, the introduction of PMIx as a standard mechanism
for interacting between applications and the host environment has made it
possible to relieve tool developers of this burden.

This section defines functions by which tools can request forwarding of
input/output to/from other processes and serves as a design guide to:

* provide tool developers with an overview of the expected behavior of the PMIx
  IO forwarding support;

* guide RM vendors regarding roles and responsibilities expected of the RM to
  support IO forwarding; and

* provide insight into the thinking of the PMIx community behind the definition
  of the PMIx IO forwarding APIs.

Note that the forwarding of IO via PMIx requires that both the host environment
and the tool support PMIx, but does not impose any similar requirements on the
application itself.

The responsibility of the host environment in forwarding of IO falls into the
following areas:

* Capturing output from specified processes.

* Forwarding that output to the host of the PMIx server library that requested
  it.

* Delivering that payload to the PMIx server library via the
  :ref:`PMIx_server_IOF_deliver(3) <man3-PMIx_server_IOF_deliver>` API for
  final dispatch to the requesting tool.

It is the responsibility of the PMIx library to buffer, format, and deliver the
payload to the requesting client. This may require caching of output until a
forwarding registration is received, as governed by the corresponding IO
forwarding attributes of Section :ref:`std-api-tools-attributes-iof` that are
supported by the implementation.

Forwarding stdout/stderr
^^^^^^^^^^^^^^^^^^^^^^^^

At an appropriate point in its operation (usually during startup), a tool will
utilize the :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` function to connect
to a PMIx server. The PMIx server can be hosted by an RM daemon or could be
embedded in a library-provided starter program such as *mpiexec* - in terms of
IO forwarding, the operations remain the same either way. For purposes of this
discussion, we will assume the server is in an RM daemon and that the
application processes are directly launched by the RM, as shown in Fig
:ref:`std-fig-stdouterr`.

.. _std-fig-stdouterr:

.. figure:: /images/concepts/output.png
   :align: center

   Forwarding stdout/stderr

Once the tool has connected to the target server, it can request that processes
be spawned on its behalf or that output from a specified set of existing
processes in a given executing application be forwarded to it. Requests to
spawn processes should include the :pmix:attr:`PMIX_FWD_STDIN`,
:pmix:attr:`PMIX_FWD_STDOUT`, and/or :pmix:attr:`PMIX_FWD_STDERR` attributes if
the tool intends to request that the corresponding streams be forwarded at some
point during execution.

Note that requests to capture output from existing processes via the
:ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` API, and/or to forward input to
specified processes via the :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>` API,
can only succeed if the required attributes to retain that ability were passed
when the corresponding job was spawned. The host is required to return an error
for all such requests in cases where this condition is not met.

Two modes are supported when requesting that the host forward standard
output/error via the :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>` API - these
can be controlled by including one of the following attributes in the ``info``
array passed to that function:

* :pmix:attr:`PMIX_IOF_COPY` (bool) |mdash| Requests that the host environment
  deliver a copy of the specified output stream(s) to the tool, letting the
  stream(s) continue to also be delivered to the default location. This allows
  the tool to tap into the output stream(s) without redirecting it from its
  current final destination.

* :pmix:attr:`PMIX_IOF_REDIRECT` (bool) |mdash| This is the default mode of
  operation.

When requesting to forward ``stdout``/``stderr``, the tool can specify several
formatting options to be used on the resulting output stream. These include:

* :pmix:attr:`PMIX_IOF_TAG_OUTPUT` (bool) |mdash| Requests that output be
  prefixed with the nspace,rank of the source and a string identifying the
  channel (``stdout``, ``stderr``, etc.).

* :pmix:attr:`PMIX_IOF_TIMESTAMP_OUTPUT` (bool) |mdash| Requests that output be
  marked with the time at which the data was received by the tool - note that
  this will differ from the time at which the data was collected from the
  source.

* :pmix:attr:`PMIX_IOF_XML_OUTPUT` (bool) |mdash| Requests that output be
  formatted in XML.

* :pmix:attr:`PMIX_IOF_RANK_OUTPUT` (bool) |mdash| Tag output with the rank it
  came from

* :pmix:attr:`PMIX_IOF_OUTPUT_TO_FILE` (char\*) |mdash| Direct application
  output into files of form "<filename>.<nspace>.<rank>.stdout" (for
  ``stdout``) and "<filename>.<nspace>.<rank>.stderr" (for ``stderr``). If
  :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the ``stdout``
  file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_OUTPUT_TO_DIRECTORY` (char\*) |mdash| Direct application
  output into files of form "<directory>/<nspace>/rank.<rank>/stdout" (for
  ``stdout``) and "<directory>/<nspace>/rank.<rank>/stderr" (for ``stderr``).
  If :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the
  ``stdout`` file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_FILE_PATTERN` (bool) |mdash| Specified output file is to
  be treated as a pattern and not automatically annotated by nspace, rank, or
  other parameters. The pattern can use ``%n`` for the namespace, and ``%r``
  for the rank wherever those quantities are to be placed. The resulting
  filename will be appended with ".stdout" for the ``stdout`` stream and
  ".stderr" for the ``stderr`` stream. If
  :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the ``stdout``
  file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_FILE_ONLY` (bool) |mdash| Output only into designated
  files - do not also output a copy to the console's stdout/stderr

* :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` (bool) |mdash| Merge stdout and
  stderr streams from application procs

The PMIx client in the tool is responsible for formatting the output stream.
Note that output from multiple processes will often be interleaved due to
variations in arrival time - ordering of output is not guaranteed across
processes and/or nodes.

Forwarding stdin
^^^^^^^^^^^^^^^^

A tool is not necessarily a child of the RM as it may have been started
directly from the command line. Thus, provision must be made for the tool to
collect its ``stdin`` and pass it to the host RM (via the PMIx server) for
forwarding. Two methods of support for forwarding of ``stdin`` are defined:

.. _std-fig-stdin:

.. figure:: /images/concepts/stdin.png
   :align: center

   Forwarding stdin

* internal collection by the PMIx tool library itself. This is requested via
  the :pmix:attr:`PMIX_IOF_PUSH_STDIN` attribute in the :ref:`PMIx_IOF_push(3)
  <man3-PMIx_IOF_push>` call. When this mode is selected, the tool library
  begins collecting all ``stdin`` data and internally passing it to the local
  server for distribution to the specified target processes. All collected data
  is sent to the same targets until ``stdin`` is closed, or a subsequent call
  to :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>` is made that includes the
  :pmix:attr:`PMIX_IOF_COMPLETE` attribute indicating that forwarding of
  ``stdin`` is to be terminated.

* external collection directly by the tool. It is assumed that the tool will
  provide its own code/mechanism for collecting its ``stdin`` as the tool
  developers may choose to insert some filtering and/or editing of the stream
  prior to forwarding it. In addition, the tool can directly control the
  targets for the data on a per-call basis – i.e., each call to
  :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>` can specify its own set of
  target recipients for that particular *blob* of data. Thus, this method
  provides maximum flexibility, but requires that the tool developer provide
  their own code to capture ``stdin``.

Note that it is the responsibility of the RM to forward data to the host where
the target process(es) are executing, and for the host daemon on that node to
deliver the data to the ``stdin`` of target process(es). The PMIx server on the
remote node is not involved in this process. Systems that do not support
forwarding of ``stdin`` shall return ``PMIX_ERR_NOT_SUPPORTED`` in response to
a forwarding request.

.. admonition:: Advice to users

   Scalable forwarding of ``stdin`` represents a significant challenge. Most
   environments will at least handle a *send-to-1* model whereby ``stdin`` is
   forwarded to a single identified process, and occasionally an additional
   *send-to-all* model where ``stdin`` is forwarded to all processes in the
   application. Users are advised to check their host environment for available
   support as the distribution method lies outside the scope of PMIx.

   ``Stdin`` buffering by the RM and/or PMIx library can be problematic. If any
   targeted recipient is slow reading data (or decides never to read data),
   then the data must be buffered in some intermediate daemon or the PMIx tool
   library itself. Thus, piping a large amount of data into ``stdin`` can
   result in a very large memory footprint in the system management stack or
   the tool. Best practices, therefore, typically focus on reading of input
   files by application processes as opposed to forwarding of ``stdin``.

IO Forwarding Channels
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_iof_channel_t(5) <man5-pmix_iof_channel_t>`.

IO Forwarding constants
^^^^^^^^^^^^^^^^^^^^^^^

* ``PMIX_ERR_IOF_FAILURE`` (-172) |mdash| An IO forwarding operation failed -
  the affected channel will be included in the notification.

* ``PMIX_ERR_IOF_COMPLETE`` (-173) |mdash| IO forwarding of the standard input
  for this process has completed - i.e., the stdin file descriptor has closed.


.. _std-api-tools-attributes-iof:

IO Forwarding attributes
^^^^^^^^^^^^^^^^^^^^^^^^

The following attributes are used to control IO forwarding behavior at the
request of tools. Use of the attributes is optional - any option not provided
will revert to some implementation-specific value.

* :pmix:attr:`PMIX_IOF_LOCAL_OUTPUT` (bool) |mdash| Write output streams to
  local stdout/err

* :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` (bool) |mdash| Merge stdout and
  stderr streams from application procs

* :pmix:attr:`PMIX_IOF_CACHE_SIZE` (uint32_t) |mdash| The requested size of the
  PMIx server cache in bytes for each specified channel. By default, the server
  is allowed (but not required) to drop all bytes received beyond the max size.

* :pmix:attr:`PMIX_IOF_DROP_OLDEST` (bool) |mdash| In an overflow situation,
  the PMIx server is to drop the oldest bytes to make room in the cache.

* :pmix:attr:`PMIX_IOF_DROP_NEWEST` (bool) |mdash| In an overflow situation,
  the PMIx server is to drop any new bytes received until room becomes
  available in the cache (default).

* :pmix:attr:`PMIX_IOF_BUFFERING_SIZE` (uint32_t) |mdash| Requests that IO on
  the specified channel(s) be aggregated in the PMIx tool library until the
  specified number of bytes is collected to avoid being called every time a
  block of IO arrives. The PMIx tool library will execute the callback and
  reset the collection counter whenever the specified number of bytes becomes
  available. Any remaining buffered data will be *flushed* to the callback upon
  a call to deregister the respective channel.

* :pmix:attr:`PMIX_IOF_BUFFERING_TIME` (uint32_t) |mdash| Max time in seconds
  to buffer IO before delivering it. Used in conjunction with buffering size,
  this prevents IO from being held indefinitely while waiting for another
  payload to arrive.

* :pmix:attr:`PMIX_IOF_OUTPUT_RAW` (bool) |mdash| Do not buffer output to be
  written as complete lines - output characters as the stream delivers them

* :pmix:attr:`PMIX_IOF_COMPLETE` (bool) |mdash| Indicates that the specified IO
  channel has been closed by the source.

* :pmix:attr:`PMIX_IOF_TAG_OUTPUT` (bool) |mdash| Requests that output be
  prefixed with the nspace,rank of the source and a string identifying the
  channel (``stdout``, ``stderr``, etc.).

* :pmix:attr:`PMIX_IOF_TIMESTAMP_OUTPUT` (bool) |mdash| Requests that output be
  marked with the time at which the data was received by the tool - note that
  this will differ from the time at which the data was collected from the
  source.

* :pmix:attr:`PMIX_IOF_RANK_OUTPUT` (bool) |mdash| Tag output with the rank it
  came from

* :pmix:attr:`PMIX_IOF_XML_OUTPUT` (bool) |mdash| Requests that output be
  formatted in XML.

* :pmix:attr:`PMIX_IOF_PUSH_STDIN` (bool) |mdash| Requests that the PMIx
  library collect the ``stdin`` of the requester and forward it to the
  processes specified in the :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>` call.
  All collected data is sent to the same targets until ``stdin`` is closed, or
  a subsequent call to :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>` is made
  that includes the :pmix:attr:`PMIX_IOF_COMPLETE` attribute indicating that
  forwarding of ``stdin`` is to be terminated.

* :pmix:attr:`PMIX_IOF_COPY` (bool) |mdash| Requests that the host environment
  deliver a copy of the specified output stream(s) to the tool, letting the
  stream(s) continue to also be delivered to the default location. This allows
  the tool to tap into the output stream(s) without redirecting it from its
  current final destination.

* :pmix:attr:`PMIX_IOF_REDIRECT` (bool) |mdash| Requests that the host
  environment intercept the specified output stream(s) and deliver it to the
  requesting tool instead of its current final destination. This might be used,
  for example, during a debugging procedure to avoid injection of
  debugger-related output into the application’s results file. The original
  output stream(s) destination is restored upon termination of the tool.

* :pmix:attr:`PMIX_IOF_OUTPUT_TO_FILE` (char\*) |mdash| Direct application
  output into files of form "<filename>.<nspace>.<rank>.stdout" (for
  ``stdout``) and "<filename>.<nspace>.<rank>.stderr" (for ``stderr``). If
  :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the ``stdout``
  file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_OUTPUT_TO_DIRECTORY` (char\*) |mdash| Direct application
  output into files of form "<directory>/<nspace>/rank.<rank>/stdout" (for
  ``stdout``) and "<directory>/<nspace>/rank.<rank>/stderr" (for ``stderr``).
  If :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the
  ``stdout`` file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_FILE_PATTERN` (bool) |mdash| Specified output file is to
  be treated as a pattern and not automatically annotated by nspace, rank, or
  other parameters. The pattern can use ``%n`` for the namespace, and ``%r``
  for the rank wherever those quantities are to be placed. The resulting
  filename will be appended with ".stdout" for the ``stdout`` stream and
  ".stderr" for the ``stderr`` stream. If
  :pmix:attr:`PMIX_IOF_MERGE_STDERR_STDOUT` was given, then only the ``stdout``
  file will be created and both streams will be written into it.

* :pmix:attr:`PMIX_IOF_FILE_ONLY` (bool) |mdash| Output only into designated
  files - do not also output a copy to the console's stdout/stderr


.. _std-chap-api-tools-debuggers:

Debugger Support
----------------

Debuggers are a class of tool that merits special consideration due to their
particular requirements for access to job-related information and control over
process execution. The primary advantage of using PMIx for these purposes lies
in the resulting portability of the debugger as it can be used with any system
and/or programming model that supports PMIx. In addition to the general tool
support described above, debugger support includes:

* Co-location, co-spawn, and communication wireup of debugger daemons for
  scalable launch. This includes providing debugger daemons with endpoint
  connection information across the daemons themselves.

* Identification of the job that is to be debugged. This includes automatically
  providing debugger daemons with the job-level information for their target
  job.

Debuggers can also utilize the options in the :ref:`PMIx_Spawn(3)
<man3-PMIx_Spawn>` API to exercise a degree of control over spawned jobs for
debugging purposes. For example, a debugger can utilize the environmental
parameter attributes of Section :ref:`std-api-struct-attributes-spawn` to
request ``LD_PRELOAD`` of a memory interceptor library prior to spawning an
application process, or interject a custom fork/exec agent to shepherd the
application process.

A key element of the debugging process is the ability of the debugger to
require that processes *pause* at some well-defined point, thereby providing
the debugger with an opportunity to attach and control execution. The actual
implementation of the *pause* lies outside the scope of PMIx - it typically
requires either the launcher or the application itself to implement the
necessary operations. However, PMIx does provide several standard attributes by
which the debugger can specify the desired attach point:

* :pmix:attr:`PMIX_DEBUG_STOP_ON_EXEC` (bool) |mdash| Launchers that cannot
  support this operation shall return an error from the :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` API if this behavior is requested.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` (bool) |mdash| PMIx implementations that
  do not support this operation shall return an error from :ref:`PMIx_Init(3)
  <man3-PMIx_Init>` if this behavior is requested. Launchers that cannot
  support this operation shall return an error from the :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` API if this behavior is requested.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_APP` (varies) |mdash| Launchers that cannot
  support this operation shall return an error from the :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` API if this behavior is requested.

  Note that there is no mechanism by which the PMIx library or the launcher can
  verify that an application will recognize and support the
  :pmix:attr:`PMIX_DEBUG_STOP_IN_APP` request. Debuggers utilizing this
  attachment method must, therefore, be prepared to deal with the case where
  the application fails to recognize and/or honor the request.

If the PMIx implementation and/or the host environment support it, debuggers
can utilize the :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` API to
determine which features are available via the
:pmix:attr:`PMIX_QUERY_ATTRIBUTE_SUPPORT` attribute.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` by checking
  :pmix:attr:`PMIX_CLIENT_ATTRIBUTES` for the :ref:`PMIx_Init(3)
  <man3-PMIx_Init>` API.

* :pmix:attr:`PMIX_DEBUG_STOP_ON_EXEC` by checking
  :pmix:attr:`PMIX_HOST_ATTRIBUTES` for the :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` API.

The target namespace or process (as given by the debugger in the spawn request)
shall be provided to each daemon in its job-level information via the
:pmix:attr:`PMIX_DEBUG_TARGET` attribute. Debugger daemons are responsible for
self-determining their specific target process(es), and can then utilize the
:ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` API to obtain information
about them (see Fig :ref:`std-fig-dbgptable`) - e.g., to obtain the PIDs of the
local processes to which they need to attach. PMIx provides the
:ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>` structure for organizing
information about a process' PID, location, and state. Debuggers may request
information on a given job at two levels:

* :pmix:attr:`PMIX_QUERY_PROC_TABLE` (char\*) |mdash| Returns a
  (:ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`) array of
  :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`, one entry for each
  process in the specified namespace, ordered by process job rank. REQUIRED
  QUALIFIER: :pmix:attr:`PMIX_NSPACE` indicating the namespace whose process
  table is being queried.

* :pmix:attr:`PMIX_QUERY_LOCAL_PROC_TABLE` (char\*) |mdash| Returns a
  (:ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`) array of
  :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`, one entry for each
  process in the specified namespace executing on the same node as the
  requester, ordered by process job rank. REQUIRED QUALIFIER:
  :pmix:attr:`PMIX_NSPACE` indicating the namespace whose local process table
  is being queried. OPTIONAL QUALIFIER: :pmix:attr:`PMIX_HOSTNAME` indicating
  the host whose local process table is being queried. By default, the query
  assumes that the host upon which the request was made is to be used.

Note that the information provided in the returned proctable represents a
snapshot in time. Any process, regardless of role (tool, client, debugger,
etc.) can obtain the proctable of a given namespace so long as it has the
system-determined authorizations to do so. The list of namespaces available via
a given server can be obtained using the :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>` API with the :pmix:attr:`PMIX_QUERY_NAMESPACES` key.

.. _std-fig-dbgptable:

.. figure:: /images/concepts/dbgptable.png
   :align: center

   Obtaining proctables

Debugger daemons can be started in two ways - either at the same time the
application is spawned, or separately at a later time.


.. _std-chap-api-tools-colocate:

Co-Location of Debugger Daemons
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Debugging operations typically require the use of daemons that are located on
the same node as the processes they are attempting to debug. The debugger can,
of course, specify its own mapping method when issuing its spawn request or
utilize its own internal launcher to place the daemons. However, when attaching
to a running job, PMIx provides debuggers with a simplified method for
requesting that the launcher associated with the job *co-locate* the required
daemons. Debuggers can request *co-location* of their daemons by adding the
following attributes to the :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` used to
spawn them:

* :pmix:attr:`PMIX_DEBUGGER_DAEMONS` - indicating that the launcher is being
  asked to spawn debugger daemons.

* :pmix:attr:`PMIX_DEBUG_TARGET` - indicating the job or process that is to be
  debugged. This allows the launcher to identify the processes to be debugged
  and their location. Note that the debugger job shall be assigned its own
  namespace (different from that of the job it is being spawned to debug) and
  each daemon will be assigned a unique rank within that namespace.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` - specifies the number of debugger
  daemons to be co-located per target process.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` - specifies the number of debugger
  daemons to be co-located per node where at least one target process is
  executing.

Debugger daemons spawned in this manner shall be provided with the typical PMIx
information for their own job plus the target they are to debug via the
:pmix:attr:`PMIX_DEBUG_TARGET` attribute. The debugger daemons spawned on a
given node are responsible for self-determining their specific target
process(es) - e.g., by referencing their own :pmix:attr:`PMIX_LOCAL_RANK` in
the daemon debugger job versus the corresponding :pmix:attr:`PMIX_LOCAL_RANK`
of the target processes on the node. Note that the debugger will be attaching
to the application processes at some arbitrary point in the application's
execution unless some method for pausing the application (e.g., by providing a
PMIx directive at time of launch, or via a tool using the
:ref:`PMIx_Job_control(3) <man3-PMIx_Job_control>` API to direct that the
process be paused) has been employed.

.. admonition:: Advice to users

   Note that the tool calling :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` to request
   the launch of the debugger daemons is *not* included in the resulting job -
   i.e., the debugger daemons do not inherit the namespace of the tool. Thus,
   collective operations and notifications that target the debugger daemon job
   will not include the tool unless the namespace/rank of the tool is
   explicitly included.


.. _std-chap-api-tools-cospawn:

Co-Spawn of Debugger Daemons
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

In the case where a job is being spawned under the control of a debugger, PMIx
provides a shortcut method for spawning the debugger's daemons in parallel with
the job. This requires that the debugger be specified as one of the
:ref:`pmix_app_t(5) <man5-pmix_app_t>` in the same spawn command used to start
the job. The debugger application must include at least the
:pmix:attr:`PMIX_DEBUGGER_DAEMONS` attribute identifying itself as a debugger,
and may utilize either a mapping option to direct daemon placement, or one of
the :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` or
:pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` directives.

The launcher must not include information regarding the debugger daemons in the
job-level info provided to the rest of the :ref:`pmix_app_t(5)
<man5-pmix_app_t>`\ s, nor in any calculated rank values (e.g.,
:pmix:attr:`PMIX_NODE_RANK` or :pmix:attr:`PMIX_LOCAL_RANK`) in those
applications. The debugger job is to be assigned its own namespace and each
debugger daemon shall receive a unique rank - i.e., the debugger application is
to be treated as a completely separate PMIx job that is simply being started in
parallel with the user's applications. The launcher is free to implement the
launch as a single operation for both the applications and debugger daemons
(preferred), or may stage the launches as required. The launcher shall not
return from the :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` command until all
included applications and the debugger daemons have been started.

Attributes that apply to both the debugger daemons and the application
processes can be specified in the ``job_info`` array passed into the
:ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` API. Attributes that either (a) apply
solely to the debugger daemons or to one of the applications included in the
spawn request, or (b) have values that differ from those provided in the
``job_info`` array, should be specified in the ``info`` array in the
corresponding :ref:`pmix_app_t(5) <man5-pmix_app_t>`. Note that PMIx job
*pause* attributes (e.g., :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT`) do not apply to
applications (defined in :ref:`pmix_app_t(5) <man5-pmix_app_t>`) where the
:pmix:attr:`PMIX_DEBUGGER_DAEMONS` attribute is set to ``true``.

Debugger daemons spawned in this manner shall be provided with the typical PMIx
information for their own job plus the target they are to debug via the
:pmix:attr:`PMIX_DEBUG_TARGET` attribute. The debugger daemons spawned on a
given node are responsible for self-determining their specific target
process(es) - e.g., by referencing their own :pmix:attr:`PMIX_LOCAL_RANK` in
the daemon debugger job versus the corresponding :pmix:attr:`PMIX_LOCAL_RANK`
of the target processes on the node.

.. admonition:: Advice to users

   Note that the tool calling :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` to request
   the launch of the debugger daemons is *not* included in the resulting job -
   i.e., the debugger daemons do not inherit the namespace of the tool. Thus,
   collective operations and notifications that target the debugger daemon job
   will not include the tool unless the namespace/rank of the tool is
   explicitly included.

   The :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` API only supports the return of a
   single namespace resulting from the spawn request. In the case where the
   debugger job is co-spawned with the application, the spawn function shall
   return the namespace of the application and not the debugger job. Tools
   requiring access to the namespace of the debugger job must query the
   launcher for the spawned namespaces to find the one belonging to the
   debugger job.


.. _std-api-tools-debugger-agent:

Debugger Agents
^^^^^^^^^^^^^^^

Individual debuggers may, depending upon implementation, require varying
degrees of control over each application process when it is started beyond
those available via directives to :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`. PMIx
offers two mechanisms to help provide a means of meeting these needs.

The :pmix:attr:`PMIX_FORKEXEC_AGENT` attribute allows the debugger to specify
an intermediate process (the FEA) for spawning the actual application process
(see Fig. :ref:`std-fig-dbgfea`), thereby interposing the debugger daemon
between the application process and the launcher's daemon. Instead of spawning
the application process, the launcher will spawn the FEA, which will connect
back to the PMIx server as a tool to obtain the spawn description of the
application process it is to spawn. The PMIx server in the launcher's daemon
shall not register the fork/exec agent as a local client process, nor shall the
launcher include the agent in any of the job-level values (e.g.,
:pmix:attr:`PMIX_RANK` within the job or :pmix:attr:`PMIX_LOCAL_RANK` on the
node) provided to the application process. The launcher shall treat the
collection of FEAs as a debugger job equivalent to the co-spawn use-case
described in Section :ref:`std-chap-api-tools-cospawn`.

.. _std-fig-dbginta:
.. _std-fig-dbgfea:

.. figure:: /images/concepts/dbgfea.png
   :align: center

   Fork/exec agent

.. _std-fig-dbgea:

.. figure:: /images/concepts/dbgea.png
   :align: center

   Exec agent

In contrast, the :pmix:attr:`PMIX_EXEC_AGENT` attribute (Fig.
:ref:`std-fig-dbgea`) allows the debugger to specify an agent that will perform
some preparatory actions and then exec the eventual application process to
replace itself. In this scenario, the exec agent is provided with the
application process' command line as arguments on its command line (e.g.,
``"./agent appargv[0] appargv[1]"``) and does not connect back to the host's
PMIx server. It is the responsibility of the exec agent to properly separate
its own command line arguments (if any) from the application description.


.. _std-api-tools-trkjob:

Tracking the job lifecycle
^^^^^^^^^^^^^^^^^^^^^^^^^^

There are a wide range of events a debugger can register to receive, but three
are specifically defined for tracking a job's progress:

* ``PMIX_EVENT_JOB_START`` indicates when the first process in the job has been
  spawned.

* ``PMIX_LAUNCH_COMPLETE`` indicates when the last process in the job has been
  spawned.

* ``PMIX_EVENT_JOB_END`` indicates that all processes have terminated.

Each event is required to contain at least the namespace of the corresponding
job and a :pmix:attr:`PMIX_EVENT_TIMESTAMP` indicating the time the event
occurred. In addition, the ``PMIX_EVENT_JOB_END`` event shall contain the
returned status code (:pmix:attr:`PMIX_JOB_TERM_STATUS`) for the corresponding
job, plus the identity (:pmix:attr:`PMIX_PROCID`) and exit status
(:pmix:attr:`PMIX_EXIT_CODE`) of the first failed process, if applicable.
Generation of these events by the launcher can be requested by including the
:pmix:attr:`PMIX_NOTIFY_JOB_EVENTS` attributes in the spawn request. Note that
these events can be logged via the :ref:`PMIx_Log(3) <man3-PMIx_Log>` API by
including the :pmix:attr:`PMIX_LOG_JOB_EVENTS` attribute - this can be done
either in conjunction with generated events, or in place of them.

Alternatively, if the debugger or tool solely wants to be alerted to job
termination, then including the :pmix:attr:`PMIX_NOTIFY_COMPLETION` attribute
in the spawn request would suffice. This attribute directs the launcher to
provide just the ``PMIX_EVENT_JOB_END`` event. Note that this event can be
logged via the :ref:`PMIx_Log(3) <man3-PMIx_Log>` API by including the
:pmix:attr:`PMIX_LOG_COMPLETION` attribute - this can be done either in
conjunction with the generated event, or in place of it.

.. admonition:: Advice to users

   The PMIx server is required to cache events in order to avoid race
   conditions - e.g., when a tool is trying to register for the
   ``PMIX_EVENT_JOB_END`` event from a very short-lived job. Accordingly,
   registering for job-related events can result in receiving events relating
   to jobs other than the one of interest.

   Users are therefore advised to specify the job whose events are of interest
   by including the :pmix:attr:`PMIX_EVENT_AFFECTED_PROC` or
   :pmix:attr:`PMIX_EVENT_AFFECTED_PROCS` attribute in the ``info`` array
   passed to the :ref:`PMIx_Register_event_handler(3)
   <man3-PMIx_Register_event_handler>` API.

Job lifecycle events
~~~~~~~~~~~~~~~~~~~~

* ``PMIX_EVENT_JOB_START`` (-191) |mdash| The first process in the job has been
  spawned - includes :pmix:attr:`PMIX_EVENT_TIMESTAMP` as well as the
  :pmix:attr:`PMIX_JOBID` and/or :pmix:attr:`PMIX_NSPACE` of the job.

* ``PMIX_LAUNCH_COMPLETE`` (-174) |mdash| All processes in the job have been
  spawned - includes :pmix:attr:`PMIX_EVENT_TIMESTAMP` as well as the
  :pmix:attr:`PMIX_JOBID` and/or :pmix:attr:`PMIX_NSPACE` of the job.

* ``PMIX_EVENT_JOB_END`` (-145) |mdash| All processes in the job have
  terminated - includes :pmix:attr:`PMIX_EVENT_TIMESTAMP` when the last process
  terminated as well as the :pmix:attr:`PMIX_JOBID` and/or
  :pmix:attr:`PMIX_NSPACE` of the job.

* ``PMIX_EVENT_SESSION_START`` (-192) |mdash| The allocation has been
  instantiated and is ready for use - includes
  :pmix:attr:`PMIX_EVENT_TIMESTAMP` as well as the :pmix:attr:`PMIX_SESSION_ID`
  of the allocation. This event is issued after any system-controlled prologue
  has completed, but before any user-specified actions are taken.

* ``PMIX_EVENT_SESSION_END`` (-193) |mdash| The allocation has terminated -
  includes :pmix:attr:`PMIX_EVENT_TIMESTAMP` as well as the
  :pmix:attr:`PMIX_SESSION_ID` of the allocation. This event is issued after
  any user-specified actions have completed, but before any system-controlled
  epilogue is performed.

The following events relate to processes within a job:

* ``PMIX_EVENT_PROC_TERMINATED`` (-201) |mdash| The specified process(es)
  terminated - normal or abnormal termination will be indicated by the
  :pmix:attr:`PMIX_PROC_TERM_STATUS` in the ``info`` array of the notification.
  Note that a request for individual process events can generate a significant
  event volume from large-scale jobs.

* ``PMIX_ERR_PROC_TERM_WO_SYNC`` (-200) |mdash| Process terminated without
  calling :ref:`PMIx_Finalize(3) <man3-PMIx_Finalize>`, or was a member of an
  assemblage formed via :ref:`PMIx_Connect(3) <man3-PMIx_Connect>` and
  terminated or called :ref:`PMIx_Finalize(3) <man3-PMIx_Finalize>` without
  first calling :ref:`PMIx_Disconnect(3) <man3-PMIx_Disconnect>` (or its
  non-blocking form) from that assemblage.

The following constants may be included via the
:pmix:attr:`PMIX_JOB_TERM_STATUS` attributed in the ``info`` array in the
``PMIX_EVENT_JOB_END`` event notification to provide more detailed information
regarding the reason for job abnormal termination:

* ``PMIX_ERR_JOB_CANCELED`` (-180) |mdash| The job was canceled by the host
  environment.

* ``PMIX_ERR_JOB_ABORTED`` (-182) |mdash| One or more processes in the job
  called abort, causing the job to be terminated.

* ``PMIX_ERR_JOB_KILLED_BY_CMD`` (-183) |mdash| The job was killed by user
  command.

* ``PMIX_ERR_JOB_ABORTED_BY_SIG`` (-184) |mdash| The job was aborted due to
  receipt of an error signal (e.g., SIGKILL).

* ``PMIX_ERR_JOB_TERM_WO_SYNC`` (-185) |mdash| The job was terminated due to at
  least one process terminating without calling :ref:`PMIx_Finalize(3)
  <man3-PMIx_Finalize>`, or was a member of an assemblage formed via
  :ref:`PMIx_Connect(3) <man3-PMIx_Connect>` and terminated or called
  :ref:`PMIx_Finalize(3) <man3-PMIx_Finalize>` without first calling
  :ref:`PMIx_Disconnect(3) <man3-PMIx_Disconnect>` (or its non-blocking form)
  from that assemblage.

* ``PMIX_ERR_JOB_SENSOR_BOUND_EXCEEDED`` (-186) |mdash| The job was terminated
  due to one or more processes exceeding a specified sensor limit.

* ``PMIX_ERR_JOB_NON_ZERO_TERM`` (-187) |mdash| The job was terminated due to
  one or more processes exiting with a non-zero status.

* ``PMIX_ERR_JOB_ABORTED_BY_SYS_EVENT`` (-189) |mdash| The job was aborted due
  to receipt of a system event.

Job lifecycle attributes
~~~~~~~~~~~~~~~~~~~~~~~~

* :pmix:attr:`PMIX_JOB_TERM_STATUS` (pmix_status_t) |mdash| Status returned by
  job upon its termination. The status will be communicated as part of a PMIx
  event payload provided by the host environment upon termination of a job.
  Note that generation of the ``PMIX_EVENT_JOB_END`` event is optional and host
  environments may choose to provide it only upon request.

* :pmix:attr:`PMIX_PROC_STATE_STATUS` (pmix_proc_state_t) |mdash| State of the
  specified process as of the last report - may not be the actual current state
  based on update rate.

* :pmix:attr:`PMIX_PROC_TERM_STATUS` (pmix_status_t) |mdash| Status returned by
  a process upon its termination. The status will be communicated as part of a
  PMIx event payload provided by the host environment upon termination of a
  process. Note that generation of the ``PMIX_EVENT_PROC_TERMINATED`` event is
  optional and host environments may choose to provide it only upon request.


.. _std-api-tools-attributes-dbgconst:

Debugger-related constants
^^^^^^^^^^^^^^^^^^^^^^^^^^

The following constants are used in events used to coordinate applications and
the debuggers attaching to them.

* ``PMIX_READY_FOR_DEBUG`` (-58) |mdash| Event indicating a job (or specified
  set of processes) is ready for debug - includes identification of the target
  processes as well as the :pmix:attr:`PMIX_BREAKPOINT` indicating where the
  target is waiting

* ``PMIX_DEBUGGER_RELEASE`` (-3) |mdash| Release a tool that is paused during
  :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`.


.. _std-api-struct-attributes-debugger:

Debugger attributes
^^^^^^^^^^^^^^^^^^^

Attributes used to assist debuggers - these are values that can either be
passed to the :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` APIs or accessed by a
debugger itself using the :ref:`PMIx_Get(3) <man3-PMIx_Get>` API with the
``PMIX_RANK_WILDCARD`` rank.

* :pmix:attr:`PMIX_DEBUG_STOP_ON_EXEC` (bool) |mdash| Included in either the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array in a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>` description (if the directive applies only to that
  application) or in the *job_info* array if it applies to all applications in
  the given spawn request. Indicates that the application is being spawned
  under a debugger, and that the local launch agent is to pause the resulting
  application processes on first instruction for debugger attach. The launcher
  (RM or IL) is to generate the ``PMIX_LAUNCH_COMPLETE`` event when all
  processes are stopped at the exec point.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_INIT` (bool) |mdash| Included in either the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array in a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>` description (if the directive applies only to that
  application) or in the *job_info* array if it applies to all applications in
  the given spawn request. Indicates that the specified application is being
  spawned under a debugger. The PMIx client library in each resulting
  application process shall notify its PMIx server that it is pausing and then
  pause during :ref:`PMIx_Init(3) <man3-PMIx_Init>` of the spawned processes
  until either released by debugger modification of an appropriate variable or
  receipt of the ``PMIX_DEBUGGER_RELEASE`` event. The launcher (RM or IL) is
  responsible for generating the ``PMIX_READY_FOR_DEBUG`` event (stipulating a
  breakpoint of "pmix-init") when all processes have reached the pause point.

* :pmix:attr:`PMIX_DEBUG_STOP_IN_APP` (varies) |mdash| Direct specified ranks
  to stop at application-specific point and notify they are ready-to-debug. The
  attribute's value can be any of three data types:

  * bool - true indicating all ranks

  * :ref:`pmix_rank_t(5) <man5-pmix_rank_t>` - the rank of one proc, or
    ``PMIX_RANK_WILDCARD`` for all

  * a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` if an array of
    individual processes are specified

  The resulting application processes are to notify their server (by generating
  the ``PMIX_READY_FOR_DEBUG`` event) when they reach some
  application-determined location - the event shall include the
  :pmix:attr:`PMIX_BREAKPOINT` attribute indicating where the application has
  stopped. The application shall pause at that point until released by debugger
  modification of an appropriate variable. The launcher (RM or IL) is
  responsible for generating the ``PMIX_READY_FOR_DEBUG`` event when all
  processes have indicated they are at the pause point.

* :pmix:attr:`PMIX_BREAKPOINT` (char\*) |mdash| String ID of the breakpoint
  where the process(es) is(are) waiting.

* :pmix:attr:`PMIX_DEBUG_TARGET` (pmix_proc_t\*) |mdash| Identifier of
  process(es) to be debugged - a rank of ``PMIX_RANK_WILDCARD`` indicates that
  all processes in the specified namespace are to be included.

* :pmix:attr:`PMIX_DEBUGGER_DAEMONS` (bool) |mdash| Included in the
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` array of a :ref:`pmix_app_t(5)
  <man5-pmix_app_t>`, this attribute declares that the application consists of
  debugger daemons and shall be governed accordingly. If used as the sole
  :ref:`pmix_app_t(5) <man5-pmix_app_t>` in a :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>` request, then the :pmix:attr:`PMIX_DEBUG_TARGET` attribute
  must also be provided (in either the *job_info* or in the *info* array of the
  :ref:`pmix_app_t(5) <man5-pmix_app_t>`) to identify the namespace to be
  debugged so that the launcher can determine where to place the spawned
  daemons. If neither :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` nor
  :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` is specified, then the launcher
  shall default to a placement policy of one daemon per process in the target
  job.

* :pmix:attr:`PMIX_COSPAWN_APP` (bool) |mdash| Designated application is to be
  spawned as a disconnected job - i.e., the launcher shall not include the
  application in any of the job-level values (e.g., :pmix:attr:`PMIX_RANK`
  within the job) provided to any other application process generated by the
  same spawn request. Typically used to cospawn debugger daemons alongside an
  application.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_PROC` (uint16_t) |mdash| Number of
  debugger daemons to be spawned per application process. The launcher is to
  pass the identifier of the namespace to be debugged by including the
  :pmix:attr:`PMIX_DEBUG_TARGET` attribute in the daemon's job-level
  information. The debugger daemons spawned on a given node are responsible for
  self-determining their specific target process(es) - e.g., by referencing
  their own :pmix:attr:`PMIX_LOCAL_RANK` in the daemon debugger job versus the
  corresponding :pmix:attr:`PMIX_LOCAL_RANK` of the target processes on the
  node.

* :pmix:attr:`PMIX_DEBUG_DAEMONS_PER_NODE` (uint16_t) |mdash| Number of
  debugger daemons to be spawned on each node where the target job is
  executing. The launcher is to pass the identifier of the namespace to be
  debugged by including the :pmix:attr:`PMIX_DEBUG_TARGET` attribute in the
  daemon's job-level information. The debugger daemons spawned on a given node
  are responsible for self-determining their specific target process(es) -
  e.g., by referencing their own :pmix:attr:`PMIX_LOCAL_RANK` in the daemon
  debugger job versus the corresponding :pmix:attr:`PMIX_LOCAL_RANK` of the
  target processes on the node.

* :pmix:attr:`PMIX_QUERY_PROC_TABLE` (char\*) |mdash| Returns a
  (:ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`) array of
  :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`, one entry for each
  process in the specified namespace, ordered by process job rank. REQUIRED
  QUALIFIER: :pmix:attr:`PMIX_NSPACE` indicating the namespace whose process
  table is being queried.

* :pmix:attr:`PMIX_QUERY_LOCAL_PROC_TABLE` (char\*) |mdash| Returns a
  (:ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`) array of
  :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`, one entry for each
  process in the specified namespace executing on the same node as the
  requester, ordered by process job rank. REQUIRED QUALIFIER:
  :pmix:attr:`PMIX_NSPACE` indicating the namespace whose local process table
  is being queried. OPTIONAL QUALIFIER: :pmix:attr:`PMIX_HOSTNAME` indicating
  the host whose local process table is being queried. By default, the query
  assumes that the host upon which the request was made is to be used.


.. _std-chap-api-tools-apis:

Tool-Specific APIs
------------------

PMIx-based tools automatically have access to all PMIx client functions. Tools
designated as a *launcher* or a *server* will also have access to all PMIx
server functions. There are, however, an additional set of functions (described
in this section) that are specific to a PMIx tool. Access to those functions
require use of the tool initialization routine.

``PMIx_tool_init``
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`.

``PMIx_tool_finalize``
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_finalize(3) <man3-PMIx_tool_finalize>`.

``PMIx_tool_disconnect``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_disconnect(3) <man3-PMIx_tool_disconnect>`.

``PMIx_tool_attach_to_server``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>`.

``PMIx_tool_get_servers``
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_get_servers(3) <man3-PMIx_tool_get_servers>`.

``PMIx_tool_set_server``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_set_server(3) <man3-PMIx_tool_set_server>`.

``PMIx_IOF_pull``
^^^^^^^^^^^^^^^^^

See :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>`.

``PMIx_IOF_deregister``
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_IOF_deregister(3) <man3-PMIx_IOF_deregister>`.

``PMIx_IOF_push``
^^^^^^^^^^^^^^^^^

See :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>`.
