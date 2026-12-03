.. _std-chap-api-rsvd-keys:

Reserved Keys
=============

*Reserved* keys are keys whose string representation begin with a prefix of
``"pmix"``. By definition, reserved keys are provided by the host environment
and the PMIx server, and are required to be available at client start of
execution. PMIx clients and tools are therefore prohibited from posting
reserved keys.

Host environments may opt to define non-standardized reserved keys. All
reserved keys, whether standardized or non-standardized, follow the same
retrieval rules. Users are advised to check both the local PMIx implementation
and host environment documentation for a list of any non-standardized reserved
keys they must avoid, and to learn of any non-standard keys that may require
special handling.


.. _std-api-struct-attributes-retrieval:

Data realms
-----------

PMIx information spans a wide range of sources. In some cases, there are
multiple overlapping sources for the same type of data - e.g., the session,
job, and application can each provide information on the number of nodes
involved in their respective area. In order to resolve the ambiguity, a *data
realm* is used to identify the scope to which the referenced data applies.
Thus, a reference to an attribute that isn't specific to a realm (e.g., the
:pmix:attr:`PMIX_NUM_NODES` attribute) must be accompanied by a corresponding
attribute identifying the realm to which the request pertains if it differs
from the default.

PMIx defines five *data realms* to resolve the ambiguities, as captured in the
following attributes used in :ref:`PMIx_Get(3) <man3-PMIx_Get>` for retrieving
information from each of the realms:

* :pmix:attr:`PMIX_SESSION_INFO` (bool) |mdash| Return information regarding
  the session realm of the target process.

* :pmix:attr:`PMIX_JOB_INFO` (bool) |mdash| Return information regarding the
  job realm corresponding to the namespace in the target process' identifier.

* :pmix:attr:`PMIX_APP_INFO` (bool) |mdash| Return information regarding the
  application realm to which the target process belongs - the namespace of the
  target process serves to identify the job containing the target application.
  If information about an application other than the one containing the target
  process is desired, then the attribute array must contain a
  :pmix:attr:`PMIX_APPNUM` attribute identifying the desired target
  application. This is useful in cases where there are multiple applications
  and the mapping of processes to applications is unclear.

* ``PMIX_PROC_INFO`` (bool) |mdash| Return information regarding the target
  process. This attribute is technically not required as the :ref:`PMIx_Get(3)
  <man3-PMIx_Get>` API specifically identifies the target process in its
  parameters. However, it is included here for completeness.

* :pmix:attr:`PMIX_NODE_INFO` (bool) |mdash| Return information from the node
  realm regarding the node upon which the specified process is executing. If
  information about a node other than the one containing the specified process
  is desired, then the attribute array must also contain either the
  :pmix:attr:`PMIX_NODEID` or :pmix:attr:`PMIX_HOSTNAME` attribute identifying
  the desired target. This is useful for requesting information about a
  specific node even if the identity of processes running on that node are not
  known.

.. admonition:: Advice to users

   If information about a session other than the one containing the requesting
   process is desired, then the attribute array must contain a
   :pmix:attr:`PMIX_SESSION_ID` attribute identifying the desired target
   session. This is required as many environments only guarantee unique
   namespaces within a session, and not across sessions.

Determining the target within a realm varies between realms and is explained in
detail in the realm descriptions below. Note that several attributes can be
either queried as a key or set as an attribute to specify the target within a
realm. The attributes :pmix:attr:`PMIX_SESSION_ID`, :pmix:attr:`PMIX_NSPACE`
and :pmix:attr:`PMIX_APPNUM` can be used in both ways.

Session realm attributes
^^^^^^^^^^^^^^^^^^^^^^^^

If information about a session other than the one containing the requesting
process is desired, then the ``info`` array passed to :ref:`PMIx_Get(3)
<man3-PMIx_Get>` must contain a :pmix:attr:`PMIX_SESSION_ID` attribute
identifying the desired target session. This is required as many environments
only guarantee unique namespaces within a session, and not across sessions.

Note that the ``proc`` argument of :ref:`PMIx_Get(3) <man3-PMIx_Get>` is
ignored when referencing session-related information.

The following keys, by default, request session-level information. They will
return information about the caller's session unless a
:pmix:attr:`PMIX_SESSION_ID` attribute is specified in the ``info`` array
passed to :ref:`PMIx_Get(3) <man3-PMIx_Get>`:

* :pmix:attr:`PMIX_CLUSTER_ID` (char\*) |mdash| A string name for the cluster
  this allocation is on.

* :pmix:attr:`PMIX_UNIV_SIZE` (uint32_t) |mdash| Maximum number of process that
  can be simultaneously executing in a session. Note that this attribute is
  equivalent to the :pmix:attr:`PMIX_MAX_PROCS` attribute for the
  :term:`session` realm - it is included in the PMIx Standard for historical
  reasons.

* :pmix:attr:`PMIX_TMPDIR` (char\*) |mdash| Full path to the top-level
  temporary directory assigned to the session.

* :pmix:attr:`PMIX_TDIR_RMCLEAN` (bool) |mdash| The Resource Manager will
  remove any directories or files it creates in :pmix:attr:`PMIX_TMPDIR`.

* :pmix:attr:`PMIX_HOSTNAME_KEEP_FQDN` (bool) |mdash| FQDNs are being retained
  by the PMIx library.

* :pmix:attr:`PMIX_RM_NAME` (char\*) |mdash| String name of the RM.

* :pmix:attr:`PMIX_RM_VERSION` (char\*) |mdash| RM version string.

The following session-related keys default to the realms described in their
descriptions but can be retrieved from the session realm by setting the
:pmix:attr:`PMIX_SESSION_INFO` attribute in the ``info`` array passed to
:ref:`PMIx_Get(3) <man3-PMIx_Get>`:

* :pmix:attr:`PMIX_ALLOCATED_NODELIST` (char\*) |mdash| Comma-delimited list or
  regular expression of all nodes in the specified realm regardless of whether
  or not they currently host processes. Defaults to the :term:`job` realm.

* :pmix:attr:`PMIX_NUM_ALLOCATED_NODES` (uint32_t) |mdash| Number of nodes in
  the specified realm regardless of whether or not they currently host
  processes. Defaults to the :term:`job` realm.

* :pmix:attr:`PMIX_MAX_PROCS` (uint32_t) |mdash| Maximum number of processes
  that can be simultaneously executed in the specified realm. Typically, this
  is a constraint imposed by a scheduler or by user settings in a hostfile or
  other resource description. Defaults to the :term:`job` realm.

* :pmix:attr:`PMIX_NODE_LIST` (char\*) |mdash| Comma-delimited list of nodes
  currently hosting processes in the specified realm. Defaults to the
  :term:`job` realm.

* :pmix:attr:`PMIX_NUM_SLOTS` (uint32_t) |mdash| Maximum number of processes
  that can simultaneously be executing in the specified realm. Note that this
  attribute is the equivalent to :pmix:attr:`PMIX_MAX_PROCS` - it is included
  in the PMIx Standard for historical reasons. Defaults to the :term:`job`
  realm.

* :pmix:attr:`PMIX_NUM_NODES` (uint32_t) |mdash| Number of nodes currently
  hosting processes in the specified realm. Defaults to the :term:`job` realm.

* :pmix:attr:`PMIX_NODE_MAP` (char\*) |mdash| Regular expression of nodes
  currently hosting processes in the specified realm - see
  :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>` for
  an explanation of its generation. Defaults to the :term:`job` realm.

* :pmix:attr:`PMIX_NODE_MAP_RAW` (char\*) |mdash| Comma-delimited list of nodes
  containing procs within the specified realm. Defaults to the :term:`job`
  realm.

* :pmix:attr:`PMIX_PROC_MAP` (char\*) |mdash| Regular expression describing
  processes on each node in the specified realm - see
  :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>` for
  an explanation of its generation. Defaults to the :term:`job` realm.

* :pmix:attr:`PMIX_PROC_MAP_RAW` (char\*) |mdash| Semi-colon delimited list of
  strings, each string containing a comma-delimited list of ranks on the
  corresponding node within the specified realm. Defaults to the :term:`job`
  realm.

* :pmix:attr:`PMIX_ANL_MAP` (char\*) |mdash| Process map equivalent to
  :pmix:attr:`PMIX_PROC_MAP` expressed in Argonne National Laboratory's
  PMI-1/PMI-2 notation. Defaults to the :term:`job` realm.


.. _std-chap-api-rsvd-keys-jrealm:

Job realm attributes
^^^^^^^^^^^^^^^^^^^^

Job-related information can be retrieved by requesting a key which defaults to
the job realm or by including the :pmix:attr:`PMIX_JOB_INFO` attribute in the
``info`` array passed to :ref:`PMIx_Get(3) <man3-PMIx_Get>`. For job-related
keys the target job is specified by setting the namespace of the target job in
the ``proc`` argument and specifying a rank of ``PMIX_RANK_WILDCARD`` in the
``proc`` argument passed to :ref:`PMIx_Get(3) <man3-PMIx_Get>`.

If information is requested about a namespace in a session other than the one
containing the requesting process, then the ``info`` array must contain a
:pmix:attr:`PMIX_SESSION_ID` attribute identifying the desired target session.
This is required as many environments only guarantee unique namespaces within a
session, and not across sessions.

The following keys, by default, request job-level information: They will return
information about the job indicated in ``proc``:

* :pmix:attr:`PMIX_JOBID` (char\*) |mdash| Job identifier assigned by the
  scheduler to the specified job - may be identical to the namespace, but is
  often a numerical value expressed as a string (e.g., ``"12345.3"``).

* :pmix:attr:`PMIX_NPROC_OFFSET` (pmix_rank_t) |mdash| Starting global rank of
  the specified job. The returned value is the same as the value of
  :pmix:attr:`PMIX_GLOBAL_RANK` of rank 0 of the specified job.

* :pmix:attr:`PMIX_MAX_PROCS` (uint32_t) |mdash| In this context, this is the
  maximum number of processes that can be simultaneously executed in the
  specified job, which may be a subset of the number allocated to the overall
  session.

* :pmix:attr:`PMIX_NUM_SLOTS` (uint32_t) |mdash| In this context, this is the
  maximum number of process that can be simultaneously executing within the
  specified job, which may be a subset of the number allocated to the overall
  session. Jobs may reserve a subset of their assigned maximum processes for
  dynamic operations such as :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`.

* :pmix:attr:`PMIX_NUM_NODES` (uint32_t) |mdash| In this context, this is the
  number of nodes currently hosting processes in the specified job, which may
  be a subset of the nodes allocated to the overall session. Jobs may reserve a
  subset of their assigned nodes for dynamic operations such as
  :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` - i.e., not all nodes may have
  executing processes from this job at a given point in time.

* :pmix:attr:`PMIX_NODE_MAP` (char\*) |mdash| In this context, this is the
  regular expression of nodes currently hosting processes in the specified job.

* :pmix:attr:`PMIX_NODE_LIST` (char\*) |mdash| In this context, this is the
  comma-delimited list of nodes currently hosting processes in the specified
  job.

* :pmix:attr:`PMIX_PROC_MAP` (char\*) |mdash| In this context, this is the
  regular expression describing processes on each node in the specified job.

* :pmix:attr:`PMIX_ANL_MAP` (char\*) |mdash| In this context, this is the
  process mapping in Argonne National Laboratory's PMI-1/PMI-2 notation of the
  processes in the specified job.

* :pmix:attr:`PMIX_CMD_LINE` (char\*) |mdash| Command line used to execute the
  specified job (e.g., "mpirun -n 2 –map-by foo ./myapp : -n 4 ./myapp2"). If
  the job was created by a call to :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`, the
  string is an inorder concatenation of the values of
  :pmix:attr:`PMIX_APP_ARGV` for each application in the job using the
  character ':' as a separator.

* :pmix:attr:`PMIX_NSDIR` (char\*) |mdash| Full path to the temporary directory
  assigned to the specified job, under :pmix:attr:`PMIX_TMPDIR`.

* :pmix:attr:`PMIX_JOB_SIZE` (uint32_t) |mdash| Total number of processes in
  the specified job across all contained applications. Note that this value can
  be different from :pmix:attr:`PMIX_MAX_PROCS`. For example, users may choose
  to subdivide an allocation (running several jobs in parallel within it), and
  dynamic programming models may support adding and removing processes from a
  running :term:`job` on-the-fly. In the latter case, PMIx events may be used
  to notify processes within the job that the job size has changed.

* :pmix:attr:`PMIX_JOB_NUM_APPS` (uint32_t) |mdash| Number of applications in
  the specified job.

* :pmix:attr:`PMIX_LOCAL_PEERS` (char\*) |mdash| Comma-delimited list of ranks
  that are executing on the local node within the specified namespace –
  shortcut for :ref:`PMIx_Resolve_peers(3) <man3-PMIx_Resolve_peers>` for the
  local node.

* :pmix:attr:`PMIX_LOCALLDR` (pmix_rank_t) |mdash| Lowest rank within the
  specified job on the node (defaults to current node in absence of
  :pmix:attr:`PMIX_HOSTNAME` or :pmix:attr:`PMIX_NODEID` qualifier).

* :pmix:attr:`PMIX_LOCAL_CPUSETS` (pmix_data_array_t) |mdash| A
  :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` array of string
  representations of the PU binding bitmaps applied to each local :term:`peer`
  on the caller's node upon launch. Each string shall begin with the name of
  the library that generated it (e.g., "hwloc") followed by a colon and the
  bitmap string itself. The array shall be in the same order as the processes
  returned by :pmix:attr:`PMIX_LOCAL_PEERS` for that namespace.

* :pmix:attr:`PMIX_LOCAL_SIZE` (uint32_t) |mdash| Number of processes in the
  specified job or application on the caller's node. Defaults to job unless the
  :pmix:attr:`PMIX_APP_INFO` and the :pmix:attr:`PMIX_APPNUM` qualifiers are
  given.


.. _std-chap-api-rsvd-keys-aprealm:

Application realm attributes
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Application-related information can be retrieved by requesting a key which
defaults to the application realm or by including the
:pmix:attr:`PMIX_APP_INFO` attribute in the ``info`` array passed to
:ref:`PMIx_Get(3) <man3-PMIx_Get>`. If the :pmix:attr:`PMIX_APPNUM` qualifier
is given, then the query shall return the corresponding value for the given
application within the namespace specified in the ``proc`` argument of the
query (a ``NULL`` value for the ``proc`` argument equates to the namespace of
the caller). If the :pmix:attr:`PMIX_APPNUM` qualifier is not included, then
the retrieval shall default to the application containing the process specified
by ``proc``. If the rank specified in ``proc`` is ``PMIX_RANK_WILDCARD``, then
the application number shall default to that of the calling process if the
namespace is its own job, or a value of zero if the namespace is that of a
different job.

The following keys, by default, request application-level information. They
will return information about the application indicated in ``proc``:

* :pmix:attr:`PMIX_APPLDR` (pmix_rank_t) |mdash| Lowest rank in the specified
  application.

* :pmix:attr:`PMIX_APP_SIZE` (uint32_t) |mdash| Number of processes in the
  specified application, regardless of their execution state - i.e., this
  number may include processes that either failed to start or have already
  terminated.

* :pmix:attr:`PMIX_APP_ARGV` (char\*) |mdash| Consolidated argv passed to the
  spawn command for the given application (e.g., "./myapp arg1 arg2 arg3").

* :pmix:attr:`PMIX_APP_MAP_TYPE` (char\*) |mdash| Type of mapping used to
  layout the application (e.g., ``cyclic``).

* :pmix:attr:`PMIX_APP_MAP_REGEX` (char\*) |mdash| Regular expression
  describing the result of the process mapping.

The following application-related keys default to the realms described in their
descriptions but can be retrieved from the application realm by setting the
:pmix:attr:`PMIX_APP_INFO` attribute in the ``info`` array passed to
:ref:`PMIx_Get(3) <man3-PMIx_Get>`:

* :pmix:attr:`PMIX_NUM_NODES` (uint32_t) |mdash| In this context, this is the
  number of nodes currently hosting processes in the specified application,
  which may be a subset of the nodes allocated to the overall session.

* :pmix:attr:`PMIX_MAX_PROCS` (uint32_t) |mdash| In this context, this is the
  maximum number of processes that can be executed in the specified
  application, which may be a subset of the number allocated to the overall
  session and job.

* :pmix:attr:`PMIX_NUM_SLOTS` (uint32_t) |mdash| In this context, this is the
  number of slots assigned to the specified application, which may be a subset
  of the slots allocated to the overall session and job.

* :pmix:attr:`PMIX_NODE_MAP` (char\*) |mdash| In this context, this is the
  regular expression of nodes currently hosting processes in the specified
  application.

* :pmix:attr:`PMIX_NODE_LIST` (char\*) |mdash| In this context, this is the
  comma-delimited list of nodes currently hosting processes in the specified
  application.

* :pmix:attr:`PMIX_PROC_MAP` (char\*) |mdash| In this context, this is the
  regular expression describing processes on each node in the specified
  application.


.. _std-chap-api-rsvd-keys-prealm:

Process realm attributes
^^^^^^^^^^^^^^^^^^^^^^^^

Process-related information can be retrieved by requesting a key which defaults
to the process realm or by including the ``PMIX_PROC_INFO`` attribute in the
``info`` array passed to :ref:`PMIx_Get(3) <man3-PMIx_Get>`. The target process
is specified by the namespace and rank of the ``proc`` argument to
:ref:`PMIx_Get(3) <man3-PMIx_Get>`. For process-related keys (other than
:pmix:attr:`PMIX_PROCID` and :pmix:attr:`PMIX_NSPACE`) the target process is
specified by setting the namespace and rank of the target process in the
``proc`` argument passed to :ref:`PMIx_Get(3) <man3-PMIx_Get>`. If information
is requested about a process in a session other than the one containing the
requesting process, then an attribute identifying the target session must be
provided. This is required as many environments only guarantee unique
namespaces within a session, and not across sessions.

The following keys, by default, request process-level information: They will
return information about the process indicated in ``proc``:

* :pmix:attr:`PMIX_APPNUM` (uint32_t) |mdash| The application number within the
  job in which the specified process is a member.

* :pmix:attr:`PMIX_RANK` (pmix_rank_t) |mdash| Process rank within the job,
  starting from zero.

* :pmix:attr:`PMIX_NSPACE` (char\*) |mdash| Namespace of the job - may be a
  numerical value expressed as a string, but is often an alphanumeric string
  carrying information solely of use to the system. Required to be unique
  within the scope of the host environment. One cannot retrieve the namespace
  of an arbitrary process since that would require already knowing the
  namespace of that process. However, a process' own namespace can be retrieved
  by passing a NULL value of ``proc`` to :ref:`PMIx_Get(3) <man3-PMIx_Get>`.

* :pmix:attr:`PMIX_SESSION_ID` (uint32_t) |mdash| Session identifier assigned
  by the scheduler.

* :pmix:attr:`PMIX_GLOBAL_RANK` (pmix_rank_t) |mdash| Rank of the specified
  process spanning across all jobs in this session, starting with zero. Note
  that no ordering of the jobs is implied when computing this value. As jobs
  can start and end at random times, this is defined as a continually growing
  number - i.e., it is not dynamically adjusted as individual jobs and
  processes are started or terminated.

* :pmix:attr:`PMIX_APP_RANK` (pmix_rank_t) |mdash| Rank of the specified
  process within its application.

* :pmix:attr:`PMIX_PARENT_ID` (pmix_proc_t) |mdash| Process identifier of the
  parent process of the specified process - typically used to identify the
  application process that caused the job containing the specified process to
  be spawned (e.g., the process that called :ref:`PMIx_Spawn(3)
  <man3-PMIx_Spawn>`). This attribute is only provided for a process if it was
  created by a call to :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>` or
  :ref:`PMIx_Spawn_nb(3) <man3-PMIx_Spawn>`.

* :pmix:attr:`PMIX_EXIT_CODE` (int) |mdash| Exit code returned when the
  specified process terminated.

* :pmix:attr:`PMIX_PROCID` (pmix_proc_t) |mdash| The caller's process
  identifier. The value returned is identical to what :ref:`PMIx_Init(3)
  <man3-PMIx_Init>` or :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>` provides.
  The process identifier in the :ref:`PMIx_Get(3) <man3-PMIx_Get>` call is
  ignored when requesting this key.

* :pmix:attr:`PMIX_LOCAL_RANK` (uint16_t) |mdash| Rank of the specified process
  on its node - refers to the numerical location (starting from zero) of the
  process on its node when counting only those processes from the same job that
  share the node, ordered by their overall rank within that job.

* :pmix:attr:`PMIX_NODE_RANK` (uint16_t) |mdash| Rank of the specified process
  on its node spanning all jobs- refers to the numerical location (starting
  from zero) of the process on its node when counting all processes (regardless
  of job) that share the node, ordered by their overall rank within the job.
  The value represents a snapshot in time when the specified process was
  started on its node and is not dynamically adjusted as processes from other
  jobs are started or terminated on the node.

* :pmix:attr:`PMIX_PACKAGE_RANK` (uint16_t) |mdash| Rank of the specified
  process on the :term:`package` where this process resides - refers to the
  numerical location (starting from zero) of the process on its package when
  counting only those processes from the same job that share the package,
  ordered by their overall rank within that job. Note that processes that are
  not bound to PUs within a single specific package cannot have a package rank.

* :pmix:attr:`PMIX_PROC_PID` (pid_t) |mdash| Operating system PID of specified
  process.

* :pmix:attr:`PMIX_PROCDIR` (char\*) |mdash| Full path to the subdirectory
  under :pmix:attr:`PMIX_NSDIR` assigned to the specified process.

* :pmix:attr:`PMIX_CPUSET` (char\*) |mdash| A string representation of the PU
  binding bitmap applied to the process upon launch. The string shall begin
  with the name of the library that generated it (e.g., "hwloc") followed by a
  colon and the bitmap string itself.

* :pmix:attr:`PMIX_CPUSET_BITMAP` (pmix_cpuset_t\*) |mdash| Bitmap applied to
  the process upon launch.

* :pmix:attr:`PMIX_CREDENTIAL` (char\*) |mdash| Security credential assigned to
  the process.

* :pmix:attr:`PMIX_SPAWNED` (bool) |mdash| ``true`` if this process resulted
  from a call to :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`. Lack of inclusion
  (i.e., a return status of ``PMIX_ERR_NOT_FOUND``) corresponds to a value of
  ``false`` for this attribute.

* :pmix:attr:`PMIX_REINCARNATION` (uint32_t) |mdash| Number of times this
  process has been re-instantiated - i.e, a value of zero indicates that the
  process has never been restarted.

In addition, process-level information includes functional attributes directly
associated with a process - for example, the process-related fabric attributes
included in Section :ref:`std-api-fabric-attrs` or the distance attributes of
Section :ref:`std-api-netenddist-attrs`.


.. _std-chap-api-rsvd-keys-nrealm:

Node realm keys
^^^^^^^^^^^^^^^

Node-related information can be retrieved by requesting a key which defaults to
the node realm or by including the :pmix:attr:`PMIX_NODE_INFO` attribute in the
``info`` array passed to :ref:`PMIx_Get(3) <man3-PMIx_Get>`. The target node
defaults to the local node unless a different node is specified in the ``info``
array using either the :pmix:attr:`PMIX_HOSTNAME` or :pmix:attr:`PMIX_NODEID`.
Some node related keys are an exception to this rule and are listed separately
at the end of this section. These special keys can only target the local node
and also require that a namespace be specified using the ``proc`` argument to
:ref:`PMIx_Get(3) <man3-PMIx_Get>`.

The following keys, by default, request node-level information. They will
return information about either the local node or the node specified by
:pmix:attr:`PMIX_HOSTNAME` or :pmix:attr:`PMIX_NODEID`:

* :pmix:attr:`PMIX_HOSTNAME` (char\*) |mdash| Name of the host, as returned by
  the ``gethostname`` utility or its equivalent.

* :pmix:attr:`PMIX_HOSTNAME_ALIASES` (char\*) |mdash| Comma-delimited list of
  names by which the target node is known.

* :pmix:attr:`PMIX_NODEID` (uint32_t) |mdash| Node identifier expressed as the
  node's index (beginning at zero) in an array of nodes within the active
  session. The value must be unique and directly correlate to the
  :pmix:attr:`PMIX_HOSTNAME` of the node - i.e., users can interchangeably
  reference the same location using either the :pmix:attr:`PMIX_HOSTNAME` or
  corresponding :pmix:attr:`PMIX_NODEID`.

* :pmix:attr:`PMIX_NODE_SIZE` (uint32_t) |mdash| Number of processes across all
  jobs executing upon the node, independent of whether the process has or will
  use PMIx.

* :pmix:attr:`PMIX_AVAIL_PHYS_MEMORY` (uint64_t) |mdash| Total available
  physical memory on a node.

* :pmix:attr:`PMIX_LOCAL_PROCS` (pmix_proc_t array) |mdash| Array of
  :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` of all processes executing on the
  local node – shortcut for :ref:`PMIx_Resolve_peers(3)
  <man3-PMIx_Resolve_peers>` for the local node and a ``NULL`` namespace
  argument. The process identifier is ignored for this attribute.

* :pmix:attr:`PMIX_NODE_OVERSUBSCRIBED` (bool) |mdash| True if the number of
  processes from this job on this node exceeds the number of slots allocated to
  it

In addition, node-level information includes functional attributes directly
associated with a node - for example, the node-related fabric attributes
included in Section :ref:`std-api-fabric-attrs`.


.. _std-chap-api-rsvd-keys-retrules:

Retrieval rules for reserved keys
---------------------------------

The retrieval rules for reserved keys are relatively simple as the keys, if
provided by an implementation, are required, by definition, to be available
when the client begins execution. Accordingly, :ref:`PMIx_Get(3)
<man3-PMIx_Get>` for a reserved key first checks the local PMIx Client cache
(per the data realm rules of the prior section) for the target key. If the
information is not found, then the ``PMIX_ERR_NOT_FOUND`` error constant is
returned unless the target process belongs to a different namespace from that
of the requester.

In the case where the target and requester's namespaces differ, then the
request is forwarded to the local PMIx server. Upon receiving the request, the
server shall check its data storage for the specified namespace. If it already
knows about this namespace, then it shall attempt to lookup the specified key,
returning the value if it is found or the ``PMIX_ERR_NOT_FOUND`` error
constant.

If the server does not have a copy of the information for the specified
namespace, then the server shall take one of the following actions:

#. If the request included the :pmix:attr:`PMIX_IMMEDIATE` attribute, then the
   server will respond to the client with the ``PMIX_ERR_NOT_FOUND`` status.

#. If the host has provided the DBCX module function interface
   (:ref:`pmix_server_dmodex_req_fn_t <man5-pmix_server_module_t>`), then the
   server shall pass the request to its host for servicing. The host is
   responsible for identifying a source of information on the specified
   namespace and retrieving it. The host is required to retrieve *all* of the
   information regarding the target namespace and return it to the requesting
   server in anticipation of follow-on requests. If the host cannot retrieve
   the namespace information, then it must respond with the
   ``PMIX_ERR_NOT_FOUND`` error constant unless the :pmix:attr:`PMIX_TIMEOUT`
   is given and reached (in which case, the host must respond with the
   ``PMIX_ERR_TIMEOUT`` constant).

   Once the the PMIx server receives the namespace information, the server
   shall search it (again adhering to the prior data realm rules) for the
   requested key, returning the value if it is found or the
   ``PMIX_ERR_NOT_FOUND`` error constant.

#. If the host does not support the DBCX interface, then the server will
   respond to the client with the ``PMIX_ERR_NOT_FOUND`` status


.. _std-chap-api-rsvd-keys-getex:

Accessing information: examples
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

This section provides examples illustrating methods for accessing information
from the various realms. The intent of the examples is not to provide
comprehensive coding guidance, but rather to further illustrate the use of
:ref:`PMIx_Get(3) <man3-PMIx_Get>` for obtaining information on a
:term:`session`, :term:`job`, :term:`application`, :term:`process`, and
:term:`node`.

Session-level information
~~~~~~~~~~~~~~~~~~~~~~~~~

The :ref:`PMIx_Get(3) <man3-PMIx_Get>` API does not include an argument for
specifying the :term:`session` associated with the information being requested.
Thus, requests for keys that are not specifically for session-level information
must be accompanied by the :pmix:attr:`PMIX_SESSION_INFO` qualifier.

Example requests are shown below:

.. code-block:: c

   pmix_info_t info;
   pmix_value_t *value;
   pmix_status_t rc;
   pmix_proc_t myproc, wildcard;

   /* initialize the client library */
   PMIx_Init(&myproc, NULL, 0);

   /* get the #slots in our session */
   PMIX_PROC_LOAD(&wildcard, myproc.nspace, PMIX_RANK_WILDCARD);
   rc = PMIx_Get(&wildcard, PMIX_UNIV_SIZE, NULL, 0, &value);

   /* get the #nodes in our session */
   PMIx_Info_load(&info, PMIX_SESSION_INFO, NULL, PMIX_BOOL);
   rc = PMIx_Get(&wildcard, PMIX_NUM_NODES, &info, 1, &value);

Information regarding a different session can be requested by adding the
:pmix:attr:`PMIX_SESSION_ID` attribute identifying the target session. In this
case, the ``proc`` argument to :ref:`PMIx_Get(3) <man3-PMIx_Get>` will be
ignored:

.. code-block:: c

   pmix_info_t info[2];
   pmix_value_t *value;
   pmix_status_t rc;
   pmix_proc_t myproc;
   uint32_t sid;

   /* initialize the client library */
   PMIx_Init(&myproc, NULL, 0);

   /* get the #nodes in a different session */
   sid = 12345;
   PMIx_Info_load(&info[0], PMIX_SESSION_INFO, NULL, PMIX_BOOL);
   PMIx_Info_load(&info[1], PMIX_SESSION_ID, &sid, PMIX_UINT32);
   rc = PMIx_Get(NULL, PMIX_NUM_NODES, info, 2, &value);

Job-level information
~~~~~~~~~~~~~~~~~~~~~

Information regarding a job can be obtained by the methods detailed in Section
:ref:`std-chap-api-rsvd-keys-jrealm`. Example requests are shown below:

.. code-block:: c

   pmix_info_t info;
   pmix_value_t *value;
   pmix_status_t rc;
   pmix_proc_t myproc, wildcard;

   /* initialize the client library */
   PMIx_Init(&myproc, NULL, 0);

   /* get the #apps in our job */
   PMIX_PROC_LOAD(&wildcard, myproc.nspace, PMIX_RANK_WILDCARD);
   rc = PMIx_Get(&wildcard, PMIX_JOB_NUM_APPS, NULL, 0, &value);

   /* get the #nodes in our job */
   PMIx_Info_load(&info, PMIX_JOB_INFO, NULL, PMIX_BOOL);
   rc = PMIx_Get(&wildcard, PMIX_NUM_NODES, &info, 1, &value);

Application-level information
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Information regarding an application can be obtained by the methods described
in Section :ref:`std-chap-api-rsvd-keys-aprealm`. Example requests are shown
below:

.. code-block:: c

   pmix_info_t info;
   pmix_value_t *value;
   pmix_status_t rc;
   pmix_proc_t myproc, otherproc;
   uint32_t appsize, appnum;

   /* initialize the client library */
   PMIx_Init(&myproc, NULL, 0);

   /* get the #processes in our application */
   rc = PMIx_Get(&myproc, PMIX_APP_SIZE, NULL, 0, &value);
   appsize = value->data.uint32;

   /* get the #nodes in an application containing "otherproc".
    * For this use-case, assume that we are in the first application
    * and we want the #nodes in the second application - use the
    * rank of the first process in that application, remembering
    * that ranks start at zero */
   PMIX_PROC_LOAD(&otherproc, myproc.nspace, appsize);

   /* Since "otherproc" refers to a process in the second application,
    * we can simply mark that we want the info for this key from the
    * application realm */
   PMIx_Info_load(&info, PMIX_APP_INFO, NULL, PMIX_BOOL);
   rc = PMIx_Get(&otherproc, PMIX_NUM_NODES, &info, 1, &value);

   /* alternatively, we can directly ask for the #nodes in
    * the second application in our job, again remembering that
    * application numbers start with zero. Since we are asking
    * for application realm information about a specific appnum
    * within our own namespace, the process identifier can be NULL */
   appnum = 1;
   PMIx_Info_load(&appinfo[0], PMIX_APP_INFO, NULL, PMIX_BOOL);
   PMIx_Info_load(&appinfo[1], PMIX_APPNUM, &appnum, PMIX_UINT32);
   rc = PMIx_Get(NULL, PMIX_NUM_NODES, appinfo, 2, &value);

Process-level information
~~~~~~~~~~~~~~~~~~~~~~~~~

Process-level information is accessed by providing the namespace and rank of
the target process. In the absence of any directive as to the level of
information being requested, the PMIx library will always return the
process-level value. See Section :ref:`std-chap-api-rsvd-keys-prealm` for
details.

Node-level information
~~~~~~~~~~~~~~~~~~~~~~

Information regarding a node within the system can be obtained by the methods
described in Section :ref:`std-chap-api-rsvd-keys-nrealm`. Example requests are
shown below:

.. code-block:: c

   pmix_info_t info[2];
   pmix_value_t *value;
   pmix_status_t rc;
   pmix_proc_t myproc, otherproc;
   uint32_t nodeid;

   /* initialize the client library */
   PMIx_Init(&myproc, NULL, 0);

   /* get the #procs on our node */
   rc = PMIx_Get(&myproc, PMIX_NODE_SIZE, NULL, 0, &value);

   /* get the #slots on another node */
   PMIx_Info_load(&info[0], PMIX_NODE_INFO, NULL, PMIX_BOOL);
   PMIx_Info_load(&info[1], PMIX_HOSTNAME, "remotehost", PMIX_STRING);
   rc = PMIx_Get(NULL, PMIX_MAX_PROCS, info, 2, &value);

   /* get the total #procs on the remote node - note that we don't
    * actually need to include the "PMIX_NODE_INFO" attribute here,
    * but (a) it does no harm and (b) it allowed us to simply reuse
    * the prior info array
   rc = PMIx_Get(NULL, PMIX_NODE_SIZE, info, 2, &value);
