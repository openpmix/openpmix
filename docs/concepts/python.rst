.. _std-app-python:

Python Bindings
===============

While the PMIx Standard is defined in terms of C-based APIs, there is no intent
to limit the use of PMIx to that specific language. Support for other languages
is captured in the Standard by describing their equivalent syntax for the PMIx
APIs and native forms for the PMIx datatypes. This Appendix specifically deals
with Python interfaces, beginning with a review of the PMIx datatypes. Support
is restricted to Python 3 and above - i.e., the Python bindings do not support
Python 2.

Note: the PMIx APIs have been loosely collected into three Python classes based
on their PMIx “class” (i.e., client, server, and tool). All processes have
access to a basic set of the APIs, and therefore those have been included in
the “client” class. Servers can utilize any of those functions plus a set
focused on operations not commonly executed by an application process. Finally,
tools can also act as servers but have their own initialization function.


.. _std-app-python-design:

Design Considerations
---------------------

Several issues arose during design of the Python bindings:


.. _std-app-python-exceptions:

Error Codes vs Python Exceptions
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

The C programming language reports errors through the return of the
corresponding integer status codes. PMIx has defined a range of negative values
for this purpose. However, Python has the option of raising *exceptions* that
effectively operate as interrupts that can be trapped if the program
appropriately tests for them. The PMIx Python bindings opted to follow the
C-based standard and return PMIx status codes in lieu of raising exceptions as
this method was considered more consistent for those working in both domains.


.. _std-app-python-rep:

Representation of Structured Data
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

PMIx utilizes a number of C-language structures to efficiently bundle related
information. For example, the PMIx process identifier is represented as a
struct containing a character array for the namespace and a 32-bit unsigned
integer for the process rank. There are several options for translating such
objects to Python – e.g., the PMIx process identifier could be represented as a
two-element tuple (nspace, rank) or as a dictionary ‘nspace’: name, ‘rank’: 0.
Exploration found no discernible benefit to either representation, nor was any
clearly identifiable rationale developed that would lead a user to expect one
versus the other for a given PMIx data type. Consistency in the translation
(i.e., exclusively using tuple or dictionary) appeared to be the most important
criterion. Hence, the decision was made to express all complex datatypes as
Python dictionaries.


.. _std-app-python-types:

Datatype Definitions
--------------------

PMIx defines a number of datatypes comprised of fixed-size character arrays,
restricted range integers (e.g., uint32_t), and structures. Each datatype is
represented by a named unsigned 16-bit integer (``uint16_t``) constant. Users
are advised to use the named PMIx constants for indicating datatypes instead of
integer values to ensure compatibility with future PMIx versions.

With only a few exceptions, the C-based PMIx datatypes defined in
:ref:`std-chap-struct` directly translate to Python. However, Python lacks the
size-specific value definitions of C (e.g., ``uint8_t``) and thus some care
must be taken to protect against overflow/underflow situations when moving
between the languages. Python bindings that accept values including PMIx
datatypes shall therefore have the datatype and associated value checked for
compatibility with their PMIx-defined equivalents, returning an error if:

* datatypes not defined by PMIx are encountered

* provided values fall outside the range of the C-equivalent definition - e.g.,
  if a value identified as ``PMIX_UINT8`` lies outside the ``uint8_t``\ range

Note that explicit labeling of PMIx data type, even when Python itself doesn’t
care, is often required for the Python bindings to know how to properly
interpret and label the provided value when passing it to the PMIx library.

Table :ref:`std-app-python-ctopy` lists the correspondence between data types
in the two languages.

.. _std-app-python-ctopy:

.. list-table:: C-to-Python Datatype Correspondence
   :header-rows: 1

   * - C-Definition
     - PMIx Name
     - Python Definition
     - Notes
   * - ``bool``
     - ``PMIX_BOOL``
     - boolean
     -
   * - ``byte``
     - ``PMIX_BYTE``
     - A single element byte array (i.e., a byte array of length one)
     -
   * - ``char*``
     - ``PMIX_STRING``
     - string
     -
   * - ``size_t``
     - ``PMIX_SIZE``
     - integer
     -
   * - ``pid_t``
     - ``PMIX_PID``
     - integer
     - value shall be limited to the ``uint32_t`` range
   * - ``int, int8_t, int16_t, int32_t, int64_t``
     - ``PMIX_INT``, ``PMIX_INT8``, ``PMIX_INT16``, ``PMIX_INT32``, ``PMIX_INT64``
     - integer
     - value shall be limited to its corresponding range
   * - ``uint, uint8_t, uint16_t, uint32_t, uint64_t``
     - ``PMIX_UINT``, ``PMIX_UINT8``, ``PMIX_UINT16``, ``PMIX_UINT32``, ``PMIX_UINT64``
     - integer
     - value shall be limited to its corresponding range
   * - ``float, double``
     - ``PMIX_FLOAT``, ``PMIX_DOUBLE``
     - float
     - value shall be limited to its corresponding range
   * - ``struct timeval``
     - ``PMIX_TIMEVAL``
     - {'sec': sec, 'usec': microsec}
     - each field is an integer value
   * - ``time_t``
     - ``PMIX_TIME``
     - integer
     - limited to positive values
   * - :ref:`pmix_data_type_t(5) <man5-pmix_data_type_t>`
     - ``PMIX_DATA_TYPE``
     - integer
     - value shall be limited to the ``uint16_t`` range
   * - :ref:`pmix_status_t(5) <man5-pmix_status_t>`
     - ``PMIX_STATUS``
     - integer
     -
   * - :ref:`pmix_key_t(5) <man5-pmix_key_t>`
     - N/A
     - string
     - The string's length shall be limited to one less than the size of the :ref:`pmix_key_t(5) <man5-pmix_key_t>` array (to reserve space for the terminating ``NULL``)
   * - :ref:`pmix_nspace_t(5) <man5-pmix_nspace_t>`
     - N/A
     - string
     - The string's length shall be limited to one less than the size of the :ref:`pmix_nspace_t(5) <man5-pmix_nspace_t>` array (to reserve space for the terminating ``NULL``)
   * - :ref:`pmix_rank_t(5) <man5-pmix_rank_t>`
     - ``PMIX_PROC_RANK``
     - integer
     - value shall be limited to the ``uint32_t`` range excepting the reserved values near ``UINT32_MAX``
   * - :ref:`pmix_proc_t(5) <man5-pmix_proc_t>`
     - ``PMIX_PROC``
     - {'nspace': nspace, 'rank': rank}
     - ``nspace`` is a Python string and ``rank`` is an integer value. The ``nspace`` string's length shall be limited to one less than the size of the :ref:`pmix_nspace_t(5) <man5-pmix_nspace_t>` array (to reserve space for the terminating ``NULL``), and the ``rank`` value shall conform to the constraints associated with :ref:`pmix_rank_t(5) <man5-pmix_rank_t>`
   * - :ref:`pmix_byte_object_t(5) <man5-pmix_byte_object_t>`
     - ``PMIX_BYTE_OBJECT``
     - {'bytes': bytes, 'size': size}
     - ``bytes`` is a Python byte array and ``size`` is the integer number of bytes in that array.
   * - :ref:`pmix_persistence_t(5) <man5-pmix_persistence_t>`
     - :pmix:attr:`PMIX_PERSISTENCE`
     - integer
     - value shall be limited to the ``uint8_t`` range
   * - :ref:`pmix_scope_t(5) <man5-pmix_scope_t>`
     - ``PMIX_SCOPE``
     - integer
     - value shall be limited to the ``uint8_t`` range
   * - :ref:`pmix_data_range_t(5) <man5-pmix_data_range_t>`
     - :pmix:attr:`PMIX_RANGE`
     - integer
     - value shall be limited to the ``uint8_t`` range
   * - :ref:`pmix_proc_state_t(5) <man5-pmix_proc_state_t>`
     - ``PMIX_PROC_STATE``
     - integer
     - value shall be limited to the ``uint8_t`` range
   * - :ref:`pmix_proc_info_t(5) <man5-pmix_proc_info_t>`
     - ``PMIX_PROC_INFO``
     - {'proc': {'nspace': nspace, 'rank': rank}, 'hostname': hostname, 'executable': executable, 'pid': pid, 'exitcode': exitcode, 'state': state}
     - ``proc`` is a Python :ref:```proc`` <std-app-python-types>` dictionary; ``hostname`` and ``executable`` are Python strings; and ``pid``, ``exitcode``, and ``state`` are Python integers
   * - :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>`
     - ``PMIX_DATA_ARRAY``
     - {'type': type, 'array': array}
     - ``type`` is the PMIx type of object in the array and ``array`` is a Python *list* containing the individual array elements. Note that ``array`` can consist of *any* PMIx types, including (for example) a Python :ref:```info`` <std-app-python-types>` object that itself contains an :ref:```array`` <std-app-python-types>` value
   * - :ref:`pmix_info_directives_t(5) <man5-pmix_info_directives_t>`
     - ``PMIX_INFO_DIRECTIVES``
     - list
     - list of integer values (defined in Section :ref:`pmix_info_directives_t(5) <man5-pmix_info_directives_t>`)
   * - :ref:`pmix_alloc_directive_t(5) <man5-pmix_alloc_directive_t>`
     - ``PMIX_ALLOC_DIRECTIVE``
     - integer
     - value shall be limited to the ``uint8_t`` range
   * - :ref:`pmix_iof_channel_t(5) <man5-pmix_iof_channel_t>`
     - ``PMIX_IOF_CHANNEL``
     - list
     - list of integer values (defined in Section :ref:`pmix_iof_channel_t(5) <man5-pmix_iof_channel_t>`)
   * - :ref:`pmix_envar_t(5) <man5-pmix_envar_t>`
     - ``PMIX_ENVAR``
     - {'envar': envar, 'value': value, 'separator': separator}
     - ``envar`` and ``value`` are Python strings, and ``separator`` a single-character Python string
   * - :ref:`pmix_value_t(5) <man5-pmix_value_t>`
     - ``PMIX_VALUE``
     - {'value': value, 'val_type': type}
     - ``type`` is the PMIx datatype of ``value``, and ``value`` is the associated value expressed in the appropriate Python form for the specified datatype
   * - :ref:`pmix_info_t(5) <man5-pmix_info_t>`
     - ``PMIX_INFO``
     - {'key': key, 'flags': flags, value': value, 'val_type': type}
     - ``key`` is a Python string :ref:```key`` <std-app-python-types>`, ``flags`` is an :ref:```info directives`` <std-app-python-types>` value, ``type`` is the PMIx datatype of ``value``, and ``value`` is the associated value expressed in the appropriate Python form for the specified datatype
   * - :ref:`pmix_pdata_t(5) <man5-pmix_pdata_t>`
     - ``PMIX_PDATA``
     - {'proc': {'nspace': nspace, 'rank': rank}, 'key': key, 'value': value, 'val_type': type}
     - ``proc`` is a Python :ref:```proc`` <std-app-python-types>` dictionary; ``key`` is a Python string :ref:```key`` <std-app-python-types>`; ``type`` is the PMIx datatype of ``value``; and ``value`` is the associated value expressed in the appropriate Python form for the specified datatype
   * - :ref:`pmix_app_t(5) <man5-pmix_app_t>`
     - ``PMIX_APP``
     - {'cmd': cmd, 'argv': [argv], 'env': [env], 'maxprocs': maxprocs, 'info': [info]}
     - ``cmd`` is a Python string; ``argv`` and ``env`` are Python *lists* containing Python strings; ``maxprocs`` is an integer; and ``info`` is a Python *list* of :ref:```info`` <std-app-python-types>` values
   * - :ref:`pmix_query_t(5) <man5-pmix_query_t>`
     - ``PMIX_QUERY``
     - {'keys': [keys], 'qualifiers': [info]}
     - ``keys`` is a Python *list* of Python strings, and ``qualifiers`` is a Python *list* of :ref:```info`` <std-app-python-types>` values
   * - :ref:`pmix_regattr_t(5) <man5-pmix_regattr_t>`
     - ``PMIX_REGATTR``
     - {'name': name, 'key': key, 'type': type, 'info': [info], 'description': [desc]}
     - ``name`` and ``string`` are Python strings; ``type`` is the PMIx datatype for the attribute's value; ``info`` is a Python *list* of :ref:```info`` <std-app-python-types>` values; and ``description`` is a list of Python strings describing the attribute
   * - :ref:`pmix_job_state_t(5) <man5-pmix_job_state_t>`
     - ``PMIX_JOB_STATE``
     - integer
     - value shall be limited to the ``uint8_t`` range
   * - :ref:`pmix_link_state_t(5) <man5-pmix_link_state_t>`
     - ``PMIX_LINK_STATE``
     - integer
     - value shall be limited to the ``uint8_t`` range
   * - :ref:`pmix_cpuset_t(5) <man5-pmix_cpuset_t>`
     - ``PMIX_PROC_CPUSET``
     - {'source': source, 'cpus': bitmap}
     - ``source`` is a string name of the library that created the cpuset; and ``cpus`` is a list of string ranges identifying the PUs to which the process is bound (e.g., [1, 3-5, 7])
   * - :ref:`pmix_locality_t(5) <man5-pmix_locality_t>`
     - ``PMIX_LOCTYPE``
     - list
     - list of integer values (defined in Section :ref:`PMIx_Get_relative_locality(3) <man3-PMIx_Get_relative_locality>`) describing the relative locality of the specified local process
   * - :ref:`pmix_fabric_t(5) <man5-pmix_fabric_t>`
     - N/A
     - {'name': name, 'index': idx, 'info': [info]}
     - ``name`` is the string name assigned to the fabric; ``index`` is the integer ID assigned to the fabric; ``info`` is a list of :ref:```info`` <std-app-python-types>` describing the fabric
   * - :ref:`pmix_endpoint_t(5) <man5-pmix_endpoint_t>`
     - ``PMIX_ENDPOINT``
     - {'uuid': uuid, 'osname': osname, endpt': endpt}
     - ``uuid`` is the string system-unique identifier assigned to the device; ``osname`` is the operating system name assigned to the device; ``endpt`` is a :ref:```byteobject`` <std-app-python-types>` containing the endpoint information
   * - :ref:`pmix_device_distance_t(5) <man5-pmix_device_distance_t>`
     - ``PMIX_DEVICE_DIST``
     - {'uuid': uuid, 'osname': osname, mindist': mindist, 'maxdist': maxdist}
     - ``uuid`` is the string system-unique identifier assigned to the device; ``osname`` is the operating system name assigned to the device; and ``mindist`` and ``maxdist`` are Python integers
   * - :ref:`pmix_coord_t(5) <man5-pmix_coord_t>`
     - ``PMIX_COORD``
     - {'view': view, 'coord': [coords]}
     - ``view`` is the :ref:`pmix_coord_view_t(5) <man5-pmix_coord_view_t>` of the coordinate; and ``coord`` is a list of integer coordinates, one for each dimension of the fabric
   * - :ref:`pmix_geometry_t(5) <man5-pmix_geometry_t>`
     - ``PMIX_GEOMETRY``
     - {'fabric': idx, 'uuid': uuid, 'osname': osname, coordinates': [coords]}
     - ``fabric`` is the Python integer index of the fabric; ``uuid`` is the string system-unique identifier assigned to the device; ``osname`` is the operating system name assigned to the device; and ``coordinates`` is a list of :ref:```coord`` <std-app-python-types>` containing the coordinates for the device across all views
   * - :ref:`pmix_device_type_t(5) <man5-pmix_device_type_t>`
     - ``PMIX_DEVTYPE``
     - list
     - list of integer values (defined in Section :ref:`pmix_device_type_t(5) <man5-pmix_device_type_t>`)
   * - :ref:`pmix_bind_envelope_t(5) <man5-pmix_bind_envelope_t>`
     - N/A
     - integer
     - one of the values defined in Section :ref:`PMIx_Get_cpuset(3) <man3-PMIx_Get_cpuset>`

Example
^^^^^^^

Converting a C-based program to its Python equivalent requires translation of
the relevant datatypes as well as use of the appropriate API form. An example
small program may help illustrate the changes. Consider the following C-based
program snippet:

.. code-block:: c


   #include <pmix.h>
   ...

   pmix_info_t info[2];

   PMIx_Info_load(&info[0], PMIX_PROGRAMMING_MODEL, "TEST", PMIX_STRING)
   PMIx_Info_load(&info[1], PMIX_MODEL_LIBRARY_NAME, "PMIX", PMIX_STRING)

   rc = PMIx_Init(&myproc, info, 2);

   PMIX_INFO_DESTRUCT(&info[0]);  // free the copied string
   PMIX_INFO_DESTRUCT(&info[1]);  // free the copied string

Moving to the Python version requires that the :ref:`pmix_info_t(5)
<man5-pmix_info_t>` be translated to the Python :ref:```info``
<std-app-python-types>` equivalent, and that the returned information be
captured in the return parameters as opposed to a pointer parameter in the
function call, as shown below:

.. code-block:: python

   import pmix
   ...

   myclient = PMIxClient()
   info = [{'key':PMIX_PROGRAMMING_MODEL,
             'value':'TEST', 'val_type':PMIX_STRING},
           {'key':PMIX_MODEL_LIBRARY_NAME,
             'value':'PMIX', 'val_type':PMIX_STRING}]
   (rc,myproc) = myclient.init(info)

Note the use of the ``PMIX_STRING`` identifier to ensure the Python bindings
interpret the provided string value as a PMIx "string" and not an array of
bytes.


.. _std-app-python-fns:

Callback Function Definitions
-----------------------------

IOF Delivery Function
^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_iof_cbfunc_t(5) <man5-pmix_callback_functions>`.

Event Handler
^^^^^^^^^^^^^

See :ref:`pmix_notification_fn_t(5) <man5-pmix_callback_functions>`.


.. _std-appb-server-module:

Server Module Functions
^^^^^^^^^^^^^^^^^^^^^^^

The following definitions represent functions that may be provided to the PMIx
server library at time of initialization for servicing of client requests.
Module functions that are not provided default to returning "not supported" to
the caller.

Client Connected
~~~~~~~~~~~~~~~~

See :ref:`pmix_server_client_connected2_fn_t <man5-pmix_server_module_t>`.

Client Finalized
~~~~~~~~~~~~~~~~

See :ref:`pmix_server_client_finalized_fn_t <man5-pmix_server_module_t>`.

Client Aborted
~~~~~~~~~~~~~~

See :ref:`pmix_server_abort_fn_t <man5-pmix_server_module_t>`.

Fence
~~~~~

See :ref:`pmix_server_fencenb_fn_t <man5-pmix_server_module_t>`.

Direct Modex
~~~~~~~~~~~~

See :ref:`pmix_server_dmodex_req_fn_t <man5-pmix_server_module_t>`.

Publish
~~~~~~~

See :ref:`pmix_server_publish_fn_t <man5-pmix_server_module_t>`.

Lookup
~~~~~~

See :ref:`pmix_server_lookup_fn_t <man5-pmix_server_module_t>`.

Unpublish
~~~~~~~~~

See :ref:`pmix_server_unpublish_fn_t <man5-pmix_server_module_t>`.

Spawn
~~~~~

See :ref:`pmix_server_spawn_fn_t <man5-pmix_server_module_t>`.

Connect
~~~~~~~

See :ref:`pmix_server_connect_fn_t <man5-pmix_server_module_t>`.

Disconnect
~~~~~~~~~~

See :ref:`pmix_server_disconnect_fn_t <man5-pmix_server_module_t>`.

Register Events
~~~~~~~~~~~~~~~

See :ref:`pmix_server_register_events_fn_t <man5-pmix_server_module_t>`.

Deregister Events
~~~~~~~~~~~~~~~~~

See :ref:`pmix_server_deregister_events_fn_t <man5-pmix_server_module_t>`.

Notify Event
~~~~~~~~~~~~

See :ref:`pmix_server_notify_event_fn_t <man5-pmix_server_module_t>`.

Query
~~~~~

See :ref:`pmix_server_query_fn_t <man5-pmix_server_module_t>`.

Tool Connected
~~~~~~~~~~~~~~

See :ref:`pmix_server_tool_connection_fn_t <man5-pmix_server_module_t>`.

Log
~~~

See :ref:`pmix_server_log_fn_t <man5-pmix_server_module_t>`.

Allocate Resources
~~~~~~~~~~~~~~~~~~

See :ref:`pmix_server_alloc_fn_t <man5-pmix_server_module_t>`.

Job Control
~~~~~~~~~~~

See :ref:`pmix_server_job_control_fn_t <man5-pmix_server_module_t>`.

Monitor
~~~~~~~

See :ref:`pmix_server_monitor_fn_t <man5-pmix_server_module_t>`.

Get Credential
~~~~~~~~~~~~~~

See :ref:`pmix_server_get_cred_fn_t <man5-pmix_server_module_t>`.

Validate Credential
~~~~~~~~~~~~~~~~~~~

See :ref:`pmix_server_validate_cred_fn_t <man5-pmix_server_module_t>`.

IO Forward
~~~~~~~~~~

See :ref:`pmix_server_iof_fn_t <man5-pmix_server_module_t>`.

IO Push
~~~~~~~

See :ref:`pmix_server_stdin_fn_t <man5-pmix_server_module_t>`.

Group Operations
~~~~~~~~~~~~~~~~

See :ref:`pmix_server_grp_fn_t <man5-pmix_server_module_t>`.

Fabric Operations
~~~~~~~~~~~~~~~~~

See :ref:`pmix_server_fabric_fn_t <man5-pmix_server_module_t>`.


.. _std-app-python-client:

PMIxClient
----------

The client Python class is by far the richest in terms of APIs as it houses all
the APIs that an application might utilize. Due to the datatype translation
requirements of the C-Python interface, only the blocking form of each API is
supported – providing a Python callback function directly to the C interface
underlying the bindings was not a supportable option.

Client.init
^^^^^^^^^^^

See :ref:`PMIx_Init(3) <man3-PMIx_Init>`.

Client.initialized
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Initialized(3) <man3-PMIx_Initialized>`.

Client.get_version
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_version(3) <man3-PMIx_Get_version>`.

Client.finalize
^^^^^^^^^^^^^^^

See :ref:`PMIx_Finalize(3) <man3-PMIx_Finalize>`.

Client.abort
^^^^^^^^^^^^

See :ref:`PMIx_Abort(3) <man3-PMIx_Abort>`.

Client.store_internal
^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Store_internal(3) <man3-PMIx_Store_internal>`.

Client.put
^^^^^^^^^^

See :ref:`PMIx_Put(3) <man3-PMIx_Put>`.

Client.commit
^^^^^^^^^^^^^

See :ref:`PMIx_Commit(3) <man3-PMIx_Commit>`.

Client.fence
^^^^^^^^^^^^

See :ref:`PMIx_Fence(3) <man3-PMIx_Fence>`.

Client.get
^^^^^^^^^^

See :ref:`PMIx_Get(3) <man3-PMIx_Get>`.

Client.publish
^^^^^^^^^^^^^^

See :ref:`PMIx_Publish(3) <man3-PMIx_Publish>`.

Client.lookup
^^^^^^^^^^^^^

See :ref:`PMIx_Lookup(3) <man3-PMIx_Lookup>`.

Client.unpublish
^^^^^^^^^^^^^^^^

See :ref:`PMIx_Unpublish(3) <man3-PMIx_Unpublish>`.

Client.spawn
^^^^^^^^^^^^

See :ref:`PMIx_Spawn(3) <man3-PMIx_Spawn>`.

Client.connect
^^^^^^^^^^^^^^

See :ref:`PMIx_Connect(3) <man3-PMIx_Connect>`.

Client.disconnect
^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Disconnect(3) <man3-PMIx_Disconnect>`.

Client.resolve_peers
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Resolve_peers(3) <man3-PMIx_Resolve_peers>`.

Client.resolve_nodes
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Resolve_nodes(3) <man3-PMIx_Resolve_nodes>`.

Client.query
^^^^^^^^^^^^

See :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>`.

Client.log
^^^^^^^^^^

See :ref:`PMIx_Log(3) <man3-PMIx_Log>`.

Client.allocation_request
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Allocation_request(3) <man3-PMIx_Allocation_request>`.

Client.job_ctrl
^^^^^^^^^^^^^^^

See :ref:`PMIx_Job_control(3) <man3-PMIx_Job_control>`.

Client.monitor
^^^^^^^^^^^^^^

See :ref:`PMIx_Process_monitor(3) <man3-PMIx_Process_monitor>`.

Client.get_credential
^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_credential(3) <man3-PMIx_Get_credential>`.

Client.validate_credential
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Validate_credential(3) <man3-PMIx_Validate_credential>`.

Client.group_construct
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>`.

Client.group_invite
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_invite(3) <man3-PMIx_Group_invite>`.

Client.group_join
^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_join(3) <man3-PMIx_Group_join>`.

Client.group_leave
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_leave(3) <man3-PMIx_Group_leave>`.

Client.group_destruct
^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_destruct(3) <man3-PMIx_Group_destruct>`.

Client.register_event_handler
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Register_event_handler(3) <man3-PMIx_Register_event_handler>`.

Client.deregister_event_handler
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Deregister_event_handler(3) <man3-PMIx_Deregister_event_handler>`.

Client.notify_event
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Notify_event(3) <man3-PMIx_Notify_event>`.

Client.fabric_register
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_register(3) <man3-PMIx_Fabric_register>`.

Client.fabric_update
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_update(3) <man3-PMIx_Fabric_update>`.

Client.fabric_deregister
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Fabric_deregister(3) <man3-PMIx_Fabric_deregister>`.

Client.load_topology
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Load_topology(3) <man3-PMIx_Load_topology>`.

Client.get_relative_locality
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_relative_locality(3) <man3-PMIx_Get_relative_locality>`.

Client.get_cpuset
^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_cpuset(3) <man3-PMIx_Get_cpuset>`.

Client.parse_cpuset_string
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Parse_cpuset_string(3) <man3-PMIx_Parse_cpuset_string>`.

Client.compute_distances
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Compute_distances(3) <man3-PMIx_Compute_distances>`.

Client.error_string
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Error_string(3) <man3-PMIx_Error_string>`.

Client.proc_state_string
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Proc_state_string(3) <man3-PMIx_Proc_state_string>`.

Client.scope_string
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Scope_string(3) <man3-PMIx_Scope_string>`.

Client.persistence_string
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Persistence_string(3) <man3-PMIx_Persistence_string>`.

Client.data_range_string
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_range_string(3) <man3-PMIx_Data_range_string>`.

Client.info_directives_string
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Info_directives_string(3) <man3-PMIx_Info_directives_string>`.

Client.data_type_string
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_type_string(3) <man3-PMIx_Data_type_string>`.

Client.alloc_directive_string
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Alloc_directive_string(3) <man3-PMIx_Alloc_directive_string>`.

Client.iof_channel_string
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_IOF_channel_string(3) <man3-PMIx_IOF_channel_string>`.

Client.job_state_string
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Job_state_string(3) <man3-PMIx_Job_state_string>`.

Client.get_attribute_string
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_attribute_string(3) <man3-PMIx_Get_attribute_string>`.

Client.get_attribute_name
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Get_attribute_name(3) <man3-PMIx_Get_attribute_name>`.

Client.link_state_string
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Link_state_string(3) <man3-PMIx_Link_state_string>`.

Client.device_type_string
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Device_type_string(3) <man3-PMIx_Device_type_string>`.

Client.progress
^^^^^^^^^^^^^^^

See :ref:`PMIx_Progress(3) <man3-PMIx_Progress>`.


.. _std-app-python-server:

PMIxServer
----------

The server Python class inherits the Python "client" class as its parent. Thus,
it includes all client functions in addition to the ones defined in this
section.

Server.init
^^^^^^^^^^^

See :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`.

Server.finalize
^^^^^^^^^^^^^^^

See :ref:`PMIx_server_finalize(3) <man3-PMIx_server_finalize>`.

Server.generate_regex
^^^^^^^^^^^^^^^^^^^^^

See ``PMIx_generate_regex``.

Server.generate_ppn
^^^^^^^^^^^^^^^^^^^

See ``PMIx_generate_ppn``.

Server.generate_locality_string
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_generate_locality_string(3) <man3-PMIx_server_generate_locality_string>`.

Server.generate_cpuset_string
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_generate_cpuset_string(3) <man3-PMIx_server_generate_cpuset_string>`.

Server.register_nspace
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`.

Server.deregister_nspace
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deregister_nspace(3) <man3-PMIx_server_deregister_nspace>`.

Server.register_resources
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_register_resources(3) <man3-PMIx_server_register_resources>`.

Server.deregister_resources
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`.

Server.register_client
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>`.

Server.deregister_client
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deregister_client(3) <man3-PMIx_server_deregister_client>`.

Server.setup_fork
^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_setup_fork(3) <man3-PMIx_server_setup_fork>`.

Server.dmodex_request
^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_dmodex_request(3) <man3-PMIx_server_dmodex_request>`.

Server.setup_application
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_setup_application(3) <man3-PMIx_server_setup_application>`.

Server.register_attributes
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Register_attributes(3) <man3-PMIx_Register_attributes>`.

Server.setup_local_support
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_setup_local_support(3) <man3-PMIx_server_setup_local_support>`.

Server.iof_deliver
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_IOF_deliver(3) <man3-PMIx_server_IOF_deliver>`.

Server.collect_inventory
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_collect_inventory(3) <man3-PMIx_server_collect_inventory>`.

Server.deliver_inventory
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deliver_inventory(3) <man3-PMIx_server_deliver_inventory>`.

Server.define_process_set
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_define_process_set(3) <man3-PMIx_server_define_process_set>`.

Server.delete_process_set
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_delete_process_set(3) <man3-PMIx_server_delete_process_set>`.

Server.register_resources
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_register_resources(3) <man3-PMIx_server_register_resources>`.

Server.deregister_resources
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`.


.. _std-app-python-tool:

PMIxTool
--------

The tool Python class inherits the Python "server" class as its parent. Thus,
it includes all client and server functions in addition to the ones defined in
this section.

Tool.init
^^^^^^^^^

See :ref:`PMIx_tool_init(3) <man3-PMIx_tool_init>`.

Tool.finalize
^^^^^^^^^^^^^

See :ref:`PMIx_tool_finalize(3) <man3-PMIx_tool_finalize>`.

Tool.disconnect
^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_disconnect(3) <man3-PMIx_tool_disconnect>`.

Tool.attach_to_server
^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_attach_to_server(3) <man3-PMIx_tool_attach_to_server>`.

Tool.get_servers
^^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_get_servers(3) <man3-PMIx_tool_get_servers>`.

Tool.set_server
^^^^^^^^^^^^^^^

See :ref:`PMIx_tool_set_server(3) <man3-PMIx_tool_set_server>`.

Tool.iof_pull
^^^^^^^^^^^^^

See :ref:`PMIx_IOF_pull(3) <man3-PMIx_IOF_pull>`.

Tool.iof_deregister
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_IOF_deregister(3) <man3-PMIx_IOF_deregister>`.

Tool.iof_push
^^^^^^^^^^^^^

See :ref:`PMIx_IOF_push(3) <man3-PMIx_IOF_push>`.


.. _std-app-python-examples:

Example Usage
-------------

The following examples are provided to illustrate the use of the Python
bindings.

Python Client
^^^^^^^^^^^^^

The following example contains a client program that illustrates a fairly
common usage pattern. The program instantiates and initializes the PMIxClient
class, posts some data that is to be shared across all processes in the job,
executes a “fence” that circulates the data, and then retrieves a value posted
by one of its peers. Note that the example has been formatted to fit the
document layout.

.. code-block:: python

   from pmix import *

   def main():
       # Instantiate a client object
       myclient = PMIxClient()
       print("Testing PMIx ", myclient.get_version())

       # Initialize the PMIx client library, declaring the programming model
       # as “TEST” and the library name as “PMIX”, just for the example
       info = [{'key':PMIX_PROGRAMMING_MODEL,
                'value':'TEST', 'val_type':PMIX_STRING},
               {'key':PMIX_MODEL_LIBRARY_NAME,
                'value':'PMIX', 'val_type':PMIX_STRING}]
       rc,myname = myclient.init(info)
       if PMIX_SUCCESS != rc:
           print("FAILED TO INIT WITH ERROR", myclient.error_string(rc))
           exit(1)

       # try posting a value
       rc = myclient.put(PMIX_GLOBAL, "mykey",
                         {'value':1, 'val_type':PMIX_INT32})
       if PMIX_SUCCESS != rc:
           print("PMIx_Put FAILED WITH ERROR", myclient.error_string(rc))
           # cleanly finalize
           myclient.finalize()
           exit(1)

       # commit it
       rc = myclient.commit()
       if PMIX_SUCCESS != rc:
           print("PMIx_Commit FAILED WITH ERROR",
                 myclient.error_string(rc))
           # cleanly finalize
           myclient.finalize()
           exit(1)

       # execute fence across all processes in my job
       procs = []
       info = []
       rc = myclient.fence(procs, info)
       if PMIX_SUCCESS != rc:
           print("PMIx_Fence FAILED WITH ERROR", myclient.error_string(rc))
           # cleanly finalize
           myclient.finalize()
           exit(1)

       # Get a value from a peer
       if 0 != myname['rank']:
           info = []
           rc, get_val = myclient.get({'nspace':"testnspace", 'rank': 0},
                                      "mykey", info)
           if PMIX_SUCCESS != rc:
               print("PMIx_Commit FAILED WITH ERROR",
                     myclient.error_string(rc))
               # cleanly finalize
               myclient.finalize()
               exit(1)
           print("Get value returned: ", get_val)

       # test a fence that should return not_supported because
       # we pass a required attribute that the server is known
       # not to support
       procs = []
       info = [{'key': 'ARBIT', 'flags': PMIX_INFO_REQD,
                'value':10, 'val_type':PMIX_INT}]
       rc = myclient.fence(procs, info)
       if PMIX_SUCCESS == rc:
           print("PMIx_Fence SUCCEEDED BUT SHOULD HAVE FAILED")
           # cleanly finalize
           myclient.finalize()
           exit(1)

       # Publish something
       info = [{'key': 'ARBITRARY', 'value':10, 'val_type':PMIX_INT}]
       rc = myclient.publish(info)
       if PMIX_SUCCESS != rc:
           print("PMIx_Publish FAILED WITH ERROR",
                 myclient.error_string(rc))
           # cleanly finalize
           myclient.finalize()
           exit(1)

       # finalize
       info = []
       myclient.finalize(info)
       print("Client finalize complete")

   # Python main program entry point
   if __name__ == '__main__':
       main()

Python Server
^^^^^^^^^^^^^

The following example contains a minimum-level server host program that
instantiates and initializes the PMIxServer class. The program illustrates
passing several server module functions to the bindings and includes code to
setup and spawn a simple client application, waiting until the spawned client
terminates before finalizing and exiting itself. Note that the example has been
formatted to fit the document layout.

.. code-block:: python

   from pmix import *
   import signal, time
   import os
   import select
   import subprocess

   def clientconnected(proc:tuple is not None):
       print("CLIENT CONNECTED", proc)
       return PMIX_OPERATION_SUCCEEDED

   def clientfinalized(proc:tuple is not None):
       print("CLIENT FINALIZED", proc)
       return PMIX_OPERATION_SUCCEEDED

   def clientfence(procs:list, directives:list, data:bytearray):
       # check directives
       if directives is not None:
           for d in directives:
               # these are each an info dict
               if "pmix" not in d['key']:
                   # we do not support such directives - see if
                   # it is required
                   try:
                       if d['flags'] & PMIX_INFO_REQD:
                           # return an error
                           return PMIX_ERR_NOT_SUPPORTED
                   except:
                       #it can be ignored
                       pass
       return PMIX_OPERATION_SUCCEEDED

   def main():
       try:
           myserver = PMIxServer()
       except:
           print("FAILED TO CREATE SERVER")
           exit(1)
       print("Testing server version ", myserver.get_version())

       args = [{'key':PMIX_SERVER_SCHEDULER,
                'value':'T', 'val_type':PMIX_BOOL}]
       map = {'clientconnected': clientconnected,
              'clientfinalized': clientfinalized,
              'fencenb': clientfence}
       my_result = myserver.init(args, map)

       # get our environment as a base
       env = os.environ.copy()

       # register an nspace for the client app
       (rc, regex) = myserver.generate_regex("test000,test001,test002")
       (rc, ppn) = myserver.generate_ppn("0")
       kvals = [{'key':PMIX_NODE_MAP,
                 'value':regex, 'val_type':PMIX_STRING},
                {'key':PMIX_PROC_MAP,
                 'value':ppn, 'val_type':PMIX_STRING},
                {'key':PMIX_UNIV_SIZE,
                 'value':1, 'val_type':PMIX_UINT32},
                {'key':PMIX_JOB_SIZE,
                 'value':1, 'val_type':PMIX_UINT32}]
       rc = foo.register_nspace("testnspace", 1, kvals)
       print("RegNspace ", rc)

       # register a client
       uid = os.getuid()
       gid = os.getgid()
       rc = myserver.register_client({'nspace':"testnspace", 'rank':0},
                                     uid, gid)
       print("RegClient ", rc)
       # setup the fork
       rc = myserver.setup_fork({'nspace':"testnspace", 'rank':0}, env)
       print("SetupFrk", rc)

       # setup the client argv
       args = ["./client.py"]
       # open a subprocess with stdout and stderr
       # as distinct pipes so we can capture their
       # output as the process runs
       p = subprocess.Popen(args, env=env,
           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
       # define storage to catch the output
       stdout = []
       stderr = []
       # loop until the pipes close
       while True:
           reads = [p.stdout.fileno(), p.stderr.fileno()]
           ret = select.select(reads, [], [])

           stdout_done = True
           stderr_done = True

           for fd in ret[0]:
               # if the data
               if fd == p.stdout.fileno():
                   read = p.stdout.readline()
                   if read:
                       read = read.decode('utf-8').rstrip()
                       print('stdout: ' + read)
                       stdout_done = False
               elif fd == p.stderr.fileno():
                   read = p.stderr.readline()
                   if read:
                       read = read.decode('utf-8').rstrip()
                       print('stderr: ' + read)
                       stderr_done = False

           if stdout_done and stderr_done:
               break
       print("FINALIZING")
       myserver.finalize()


   if __name__ == '__main__':
       main()
