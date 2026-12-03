.. _std-chap-api-proc-mgmt-query:

Query Operations
================

This chapter presents mechanisms for generalized queries that access
information about the host environment and the system in general. The chapter
presents the concept of a query followed by a detailed explanation of the query
APIs provided. The chapter compares the use of these APIs with
:ref:`PMIx_Get(3) <man3-PMIx_Get>`. The chapter concludes with detailed
information about how to use the query interface to access information about
what PMIx APIs an implementation supports as well as what attributes each
supported API supports.

PMIx_Query_info
---------------

As the level of interaction between applications and the host SMS grows, so too
does the need for the application to query the SMS regarding its capabilities
and state information. PMIx provides a generalized query interface for this
purpose, along with a set of standardized attribute keys to support a range of
requests. This includes requests to determine the status of scheduling queues
and active allocations, the scope of API and attribute support offered by the
SMS, namespaces of active jobs, location and information about a job's
processes, and information regarding available resources.

An example use-case for the :ref:`PMIx_Query_info_nb(3) <man3-PMIx_Query_info>`
API is to ensure clean job completion. Time-shared systems frequently impose
maximum run times when assigning jobs to resource allocations. To shut down
gracefully (e.g., to write a checkpoint before termination) it is necessary for
an application to periodically query the resource manager for the time
remaining in its allocation. This is especially true on systems for which
allocation times may be shortened or lengthened from the original time limit.
Many resource managers provide APIs to dynamically obtain this information, but
each API is specific to the resource manager. PMIx supports this use-case by
defining an attribute key (:pmix:attr:`PMIX_TIME_REMAINING`) that can be used
with the :ref:`PMIx_Query_info_nb(3) <man3-PMIx_Query_info>` interface to
obtain the number of seconds remaining in the current job allocation.

PMIx sometimes provides multiple methods by which an application can obtain
information or services. For this example, note that one could alternatively
use the :ref:`PMIx_Register_event_handler(3)
<man3-PMIx_Register_event_handler>` API to register for an event indicating
incipient job termination, and then use the :ref:`PMIx_Job_control_nb(3)
<man3-PMIx_Job_control>` API to request that the host SMS generate an event a
specified amount of time prior to reaching the maximum run time.

Query Structure
^^^^^^^^^^^^^^^

See :ref:`pmix_query_t(5) <man5-pmix_query_t>`.

``PMIx_Query_info``
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>`.

``PMIx_Query_info_nb``
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Query_info_nb(3) <man3-PMIx_Query_info>`.


.. _std-api-struct-key-query:

Query keys
^^^^^^^^^^

The following keys may be queried using the :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>` and :ref:`PMIx_Query_info_nb(3) <man3-PMIx_Query_info>`
APIs:

* :pmix:attr:`PMIX_QUERY_SUPPORTED_KEYS` (char\*) |mdash| Returns
  comma-delimited list of keys supported by the query function. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_SUPPORTED_QUALIFIERS` (char\*) |mdash| Return
  comma-delimited list of qualifiers supported by a query on the provided key,
  instead of actually performing the query on the key. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_NAMESPACES` (char\*) |mdash| Request a comma-delimited
  list of active namespaces. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_NAMESPACE_INFO` (pmix_data_array_t\*) |mdash| Return
  an array of active namespace information - each element will itself contain
  an array including the namespace plus the command line of the application
  executing within it. OPTIONAL QUALIFIERS: :pmix:attr:`PMIX_NSPACE` of
  specific namespace whose info is being requested.

* :pmix:attr:`PMIX_QUERY_JOB_STATUS` (pmix_status_t) |mdash| Status of a
  specified, currently executing job. REQUIRED QUALIFIER:
  :pmix:attr:`PMIX_NSPACE` indicating the namespace whose status is being
  queried.

* :pmix:attr:`PMIX_QUERY_QUEUE_LIST` (char\*) |mdash| Request a comma-delimited
  list of scheduler queues. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_QUEUE_STATUS` (char\*) |mdash| Returns status of a
  specified scheduler queue, expressed as a string. OPTIONAL QUALIFIERS:
  :pmix:attr:`PMIX_ALLOC_QUEUE` naming specific queue whose status is being
  requested.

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

* :pmix:attr:`PMIX_QUERY_AUTHORIZATIONS` (bool) |mdash| Return operations the
  PMIx tool is authorized to perform. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_SPAWN_SUPPORT` (bool) |mdash| Return a comma-delimited
  list of supported spawn attributes. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_DEBUG_SUPPORT` (bool) |mdash| Return a comma-delimited
  list of supported debug attributes. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_MEMORY_USAGE` (bool) |mdash| Return information on
  memory usage for the processes indicated in the qualifiers. OPTIONAL
  QUALIFIERS: :pmix:attr:`PMIX_NSPACE` and :pmix:attr:`PMIX_RANK`, or
  :pmix:attr:`PMIX_PROCID` of specific process(es) whose memory usage is being
  requested.

* :pmix:attr:`PMIX_TIME_REMAINING` (char\*) |mdash| Query number of seconds
  (``uint32_t``) remaining in allocation for the specified namespace. OPTIONAL
  QUALIFIERS: :pmix:attr:`PMIX_NSPACE` of the namespace whose info is being
  requested (defaults to allocation containing the caller).

* :pmix:attr:`PMIX_QUERY_ATTRIBUTE_SUPPORT` (bool) |mdash| Query list of
  supported attributes for specified APIs. REQUIRED QUALIFIERS: one or more of
  :pmix:attr:`PMIX_CLIENT_FUNCTIONS`, :pmix:attr:`PMIX_SERVER_FUNCTIONS`,
  :pmix:attr:`PMIX_TOOL_FUNCTIONS`, and :pmix:attr:`PMIX_HOST_FUNCTIONS`.

* :pmix:attr:`PMIX_QUERY_NUM_PSETS` (size_t) |mdash| Return the number of
  process sets defined in the specified range (defaults to
  ``PMIX_RANGE_SESSION``).

* :pmix:attr:`PMIX_QUERY_PSET_NAMES` (pmix_data_array_t\*) |mdash| Return a
  :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` containing an array of
  strings of the process set names defined in the specified range (defaults to
  ``PMIX_RANGE_SESSION``).

* :pmix:attr:`PMIX_QUERY_PSET_MEMBERSHIP` (pmix_data_array_t\*) |mdash| Return
  an array of :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` containing the members
  of the specified process set.

* :pmix:attr:`PMIX_QUERY_PROC_RESOURCE_USAGE` (pmix_proc_t\*) |mdash| Return
  the resource usage statistics for the specified process in a
  :pmix:attr:`PMIX_PROC_RESOURCE_USAGE` assembly. If a namespace is combined
  with ``PMIX_RANK_WILDCARD``, then results for all processes in the given job
  shall be returned in a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`,
  each element containing a :pmix:attr:`PMIX_PROC_RESOURCE_USAGE` assembly for
  one of the processes. If the process ID is not known, the
  :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` can be loaded with ``NULL``
  namespace and ``PMIX_RANK_UNDEF`` along with a :pmix:attr:`PMIX_PROC_PID`
  qualifier to specify the process. OPTIONAL QUALIFIERS:
  :pmix:attr:`PMIX_SESSION_ID` to identify the session of the namespace whose
  statistics are being requested; :pmix:attr:`PMIX_NODEID` or
  :pmix:attr:`PMIX_HOSTNAME` to restrict a wildcard request to processes on a
  given node.

* :pmix:attr:`PMIX_QUERY_NODE_RESOURCE_USAGE` (char\*) |mdash| Return the
  resource usage statistics for the specified node in a
  :pmix:attr:`PMIX_NODE_RESOURCE_USAGE` assembly. If no node is specified, then
  results for all nodes hosting processes with the job of the requestor will be
  returned in a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` , each
  element containing a :pmix:attr:`PMIX_NODE_RESOURCE_USAGE` assembly for one
  of the nodes. OPTIONAL QUALIFIERS: :pmix:attr:`PMIX_SESSION_ID` to identify
  the session of the job whose node statistics are being requested;
  :pmix:attr:`PMIX_NSPACE` or :pmix:attr:`PMIX_JOBID` to identify the job whose
  node usage is being requested (if other than the job of the requestor).

* :pmix:attr:`PMIX_QUERY_AVAIL_SERVERS` (pmix_data_array_t\*) |mdash| Return an
  array of :ref:`pmix_info_t(5) <man5-pmix_info_t>`, each element itself
  containing a :pmix:attr:`PMIX_SERVER_INFO_ARRAY` entry holding all available
  data for a server on this node to which the caller might be able to connect.

* :pmix:attr:`PMIX_QUERY_STABLE_ABI_VERSION` (char \*) |mdash| Query the PMIx
  Standard Stable ABI version(s) supported by the PMIx library. The version
  returned will be of the form ``"MAJOR.MINOR"``. If multiple versions are
  supported then a comma-separated list of version numbers will be returned.
  See Section :ref:`std-chap-intro-abi-versioning` for versioning advice. NO
  QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_PROVISIONAL_ABI_VERSION` (char \*) |mdash| Query the
  PMIx Standard Provisional ABI version(s) supported by the PMIx library. The
  version returned will be of the form ``"MAJOR.MINOR"``. If multiple versions
  are supported then a comma-separated list of version numbers will be
  returned. See Section :ref:`std-chap-intro-abi-versioning` for versioning
  advice. NO QUALIFIERS.

These keys are used to query memory available and used in the system.

* :pmix:attr:`PMIX_AVAIL_PHYS_MEMORY` (uint64_t) |mdash| OPTIONAL QUALIFERS:
  :pmix:attr:`PMIX_HOSTNAME` or :pmix:attr:`PMIX_NODEID` (defaults to caller's
  node).

* :pmix:attr:`PMIX_DAEMON_MEMORY` (float) |mdash| Megabytes of memory currently
  used by the RM daemon on the node. OPTIONAL QUALIFERS:
  :pmix:attr:`PMIX_HOSTNAME` or :pmix:attr:`PMIX_NODEID` (defaults to caller's
  node).

* :pmix:attr:`PMIX_CLIENT_AVG_MEMORY` (float) |mdash| Average Megabytes of
  memory used by client processes on node. OPTIONAL QUALIFERS:
  :pmix:attr:`PMIX_HOSTNAME` or :pmix:attr:`PMIX_NODEID` (defaults to caller's
  node).


.. _std-api-struct-attributes-query:

Query attributes
^^^^^^^^^^^^^^^^

Attributes used to direct behavior of the :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>` and :ref:`PMIx_Query_info_nb(3) <man3-PMIx_Query_info>`
APIs:

* :pmix:attr:`PMIX_QUERY_RESULTS` (pmix_data_array_t) |mdash| Contains an array
  of query results for a given :ref:`pmix_query_t(5) <man5-pmix_query_t>`
  passed to the :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` APIs. If
  qualifiers were included in the query, then the first element of the array
  shall be the :pmix:attr:`PMIX_QUERY_QUALIFIERS` attribute containing those
  qualifiers. Each of the remaining elements of the array is a
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` containing the query key and the
  corresponding value returned by the query. This attribute is solely for
  reporting purposes and cannot be used in :ref:`PMIx_Get(3) <man3-PMIx_Get>`
  or other query operations.

* :pmix:attr:`PMIX_QUERY_QUALIFIERS` (pmix_data_array_t) |mdash| Contains an
  array of qualifiers that were included in the query that produced the
  provided results. This attribute is solely for reporting purposes and cannot
  be used in :ref:`PMIx_Get(3) <man3-PMIx_Get>` or other query operations.

* :pmix:attr:`PMIX_QUERY_REFRESH_CACHE` (bool) |mdash| Retrieve updated
  information from server. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_LOCAL_ONLY` (bool) |mdash| Constrain the query to
  local information only. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_REPORT_AVG` (bool) |mdash| Report only average values
  for sampled information. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_REPORT_MINMAX` (bool) |mdash| Report minimum and
  maximum values. NO QUALIFIERS.

* :pmix:attr:`PMIX_QUERY_ALLOC_STATUS` (char\*) |mdash| String identifier of
  the allocation whose status is being requested. NO QUALIFIERS.

* :pmix:attr:`PMIX_SERVER_INFO_ARRAY` (pmix_data_array_t) |mdash| Array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` about a given server, starting with
  its :pmix:attr:`PMIX_NSPACE` and including at least one of the
  rendezvous-required pieces of information.

The following attributes are used as qualifiers in queries regarding attribute
support within the PMIx implementation and/or the host environment:

* :pmix:attr:`PMIX_CLIENT_FUNCTIONS` (bool) |mdash| Request a list of functions
  supported by the PMIx client library.

* :pmix:attr:`PMIX_CLIENT_ATTRIBUTES` (bool) |mdash| Request attributes
  supported by the PMIx client library.

* :pmix:attr:`PMIX_SERVER_FUNCTIONS` (bool) |mdash| Request a list of functions
  supported by the PMIx server library.

* :pmix:attr:`PMIX_SERVER_ATTRIBUTES` (bool) |mdash| Request attributes
  supported by the PMIx server library.

* :pmix:attr:`PMIX_HOST_FUNCTIONS` (bool) |mdash| Request a list of functions
  supported by the host environment.

* :pmix:attr:`PMIX_HOST_ATTRIBUTES` (bool) |mdash| Request attributes supported
  by the host environment.

* :pmix:attr:`PMIX_TOOL_FUNCTIONS` (bool) |mdash| Request a list of functions
  supported by the PMIx tool library.

* :pmix:attr:`PMIX_TOOL_ATTRIBUTES` (bool) |mdash| Request attributes supported
  by the PMIx tool library functions.

Query structure support macros
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

See :ref:`PMIX_QUERY_STATIC_INIT <man5-pmix_query_t>`.

Query structure support functions
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

See :ref:`PMIx_Query_construct(3) <man3-PMIx_Query_construct>`, :ref:`PMIx_Query_destruct(3) <man3-PMIx_Query_destruct>`, :ref:`PMIx_Query_create(3) <man3-PMIx_Query_create>`, :ref:`PMIx_Query_release(3) <man3-PMIx_Query_release>`, :ref:`PMIx_Query_free(3) <man3-PMIx_Query_free>`, :ref:`PMIx_Query_qualifiers_create(3) <man3-PMIx_Query_qualifiers_create>`.

``PMIx_Resolve_peers``
----------------------

See :ref:`PMIx_Resolve_peers(3) <man3-PMIx_Resolve_peers>`.


.. _std-chap-api-job-mgmt-query:

Using Get vs Query
------------------

Both :ref:`PMIx_Get(3) <man3-PMIx_Get>` and :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>` can be used to retrieve information about the system.
In general, the *get* operation should be used to retrieve:

* information provided by the host environment at time of job start. This
  includes information on the number of processes in the job, their location,
  and possibly their communication endpoints.

* information posted by processes via the :ref:`PMIx_Put(3) <man3-PMIx_Put>`
  function.

This information is largely considered to be *static*, although this will not
necessarily be true for environments supporting dynamic programming models or
fault tolerance. Note that the :ref:`PMIx_Get(3) <man3-PMIx_Get>` function only
accesses information about execution environments - i.e., its scope is limited
to values pertaining to a specific :term:`session`, :term:`job`,
:term:`application`, :term:`process`, or :term:`node`. It cannot be used to
obtain information about areas such as the status of queues in the WLM.

In contrast, the *query* option should be used to access:

* system-level information (such as the available WLM queues) that would
  generally not be included in job-level information provided at job start.

* dynamic information such as application and queue status, and resource
  utilization statistics. Note that the :pmix:attr:`PMIX_QUERY_REFRESH_CACHE`
  attribute must be provided on each query to ensure current data is returned.

* information created post job start, such as process tables.

* information requiring more complex search criteria than supported by the
  simpler :ref:`PMIx_Get(3) <man3-PMIx_Get>` API.

* queries focused on retrieving multi-attribute blocks of data with a single
  request, thus bypassing the single-key limitation of the :ref:`PMIx_Get(3)
  <man3-PMIx_Get>` API.

In theory, all information can be accessed via :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>` as the local cache is typically the same datastore
searched by :ref:`PMIx_Get(3) <man3-PMIx_Get>`. However, in practice, the
overhead associated with the *query* operation may (depending upon
implementation) be higher than the simpler *get* operation due to the need to
construct and process the more complex :ref:`pmix_query_t(5)
<man5-pmix_query_t>` structure. Thus, requests for a single key value are
likely to be accomplished faster with :ref:`PMIx_Get(3) <man3-PMIx_Get>` versus
the *query* operation.


.. _std-chap-api-job-mgmt-queryattrs:

Accessing attribute support information
---------------------------------------

Information as to which attributes are supported by either the PMIx
implementation or its host environment can be obtained via the
:ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` APIs. The
:pmix:attr:`PMIX_QUERY_ATTRIBUTE_SUPPORT` attribute must be listed as the first
entry in the ``keys`` field of the :ref:`pmix_query_t(5) <man5-pmix_query_t>`
structure, followed by the name of the function whose attribute support is
being requested - support for multiple functions can be requested
simultaneously by simply adding the function names to the array of ``keys``.
Function names *must* be given as user-level API names - e.g., "PMIx_Get",
"PMIx_server_setup_application", or "PMIx_tool_attach_to_server".

The desired levels of attribute support are provided as qualifiers. Multiple
levels can be requested simultaneously by simply adding elements to the
``qualifiers`` array. Each qualifier should contain the desired level attribute
with the boolean value set to indicate whether or not that level is to be
included in the returned information. Failure to provide any levels is
equivalent to a request for all levels. Supported levels include:

* :pmix:attr:`PMIX_CLIENT_FUNCTIONS` (bool) |mdash| Request a list of functions
  supported by the PMIx client library.

* :pmix:attr:`PMIX_CLIENT_ATTRIBUTES` (bool) |mdash| Request attributes
  supported by the PMIx client library.

* :pmix:attr:`PMIX_SERVER_FUNCTIONS` (bool) |mdash| Request a list of functions
  supported by the PMIx server library.

* :pmix:attr:`PMIX_SERVER_ATTRIBUTES` (bool) |mdash| Request attributes
  supported by the PMIx server library.

* :pmix:attr:`PMIX_HOST_FUNCTIONS` (bool) |mdash| Request a list of functions
  supported by the host environment.

* :pmix:attr:`PMIX_HOST_ATTRIBUTES` (bool) |mdash| Request attributes supported
  by the host environment.

* :pmix:attr:`PMIX_TOOL_FUNCTIONS` (bool) |mdash| Request a list of functions
  supported by the PMIx tool library.

* :pmix:attr:`PMIX_TOOL_ATTRIBUTES` (bool) |mdash| Request attributes supported
  by the PMIx tool library functions.

Unlike other queries, queries for attribute support can result in the number of
returned :ref:`pmix_info_t(5) <man5-pmix_info_t>` structures being different
from the number of queries. Each element in the returned array will correspond
to a pair of specified attribute level and function in the query, where the
``key`` is the function and the ``value`` contains a :ref:`pmix_data_array_t(5)
<man5-pmix_data_array_t>` of :ref:`pmix_info_t(5) <man5-pmix_info_t>`. Each
element of the array is marked by a ``key`` indicating the requested attribute
*level* with a ``value`` composed of a :ref:`pmix_data_array_t(5)
<man5-pmix_data_array_t>` of :ref:`pmix_regattr_t(5) <man5-pmix_regattr_t>`,
each describing a supported attribute for that function, as illustrated in Fig.
:ref:`std-fig-attrquery` below where the requestor asked for supported
attributes of :ref:`PMIx_Get(3) <man3-PMIx_Get>` at the ``client`` and
``server`` levels, plus attributes of :ref:`PMIx_Allocation_request(3)
<man3-PMIx_Allocation_request>` at all levels.

.. _std-fig-attrquery:

.. figure:: /images/concepts/attrquery.png
   :align: center

   Returned information hierarchy for attribute support request

The array of returned structures, and their child arrays, are subject to the
return rules for the :ref:`PMIx_Query_info_nb(3) <man3-PMIx_Query_info>` API.
For example, a request for supported attributes of the :ref:`PMIx_Get(3)
<man3-PMIx_Get>` function that includes the ``host`` level will return values
for the ``client`` and ``server`` levels, plus an array element with a ``key``
of :pmix:attr:`PMIX_HOST_ATTRIBUTES` and a value type of ``PMIX_UNDEF``
indicating that no attributes are supported at that level.
