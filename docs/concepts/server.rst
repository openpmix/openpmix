.. _std-chap-api-server:

Server-Specific Interfaces
==========================

The process that hosts the PMIx server library interacts with that library in
two distinct manners. First, PMIx provides a set of APIs by which the host can
request specific services from its library. This includes:

* collecting inventory to support scheduling algorithms,

* providing subsystems with an opportunity to precondition their resources for
  optimized application support,

* generating regular expressions,

* registering information to be passed to client processes, and

* requesting information on behalf of a remote process.

Note that the host always has access to all PMIx client APIs - the functions
listed below are in addition to those available to a PMIx client.

Second, the host can provide a set of callback functions by which the PMIx
server library can pass requests upward for servicing by the host. These
include notifications of client connection and finalize, as well as requests by
clients for information and/or services that the PMIx server library does not
itself provide.


.. _std-chap-api-init-server:

Server Initialization and Finalization
--------------------------------------

Initialization and finalization routines for PMIx servers.

``PMIx_server_init``
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`.

``PMIx_server_finalize``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_finalize(3) <man3-PMIx_server_finalize>`.


.. _std-chap-api-init-serverattrs:

Server Initialization Attributes
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

These attributes are used to direct the configuration and operation of the PMIx
server library by passing them into :ref:`PMIx_server_init(3)
<man3-PMIx_server_init>`.

* :pmix:attr:`PMIX_TOPOLOGY2` (pmix_topology_t) |mdash| Provide a pointer to an
  implementation-specific description of the local node topology.

* :pmix:attr:`PMIX_SERVER_SHARE_TOPOLOGY` (bool) |mdash| The PMIx server is to
  share its copy of the local node topology (whether given to it or
  self-discovered) with any clients.

* :pmix:attr:`PMIX_USOCK_DISABLE` (bool) (deprecated) |mdash| Disable legacy
  UNIX socket (usock) support.

* :pmix:attr:`PMIX_SOCKET_MODE` (uint32_t) |mdash| POSIX *mode_t* (9 bits
  valid).

* :pmix:attr:`PMIX_SINGLE_LISTENER` (bool) (deprecated) |mdash| Use only one
  rendezvous socket, letting priorities and/or environment parameters select
  the active transport.

* :pmix:attr:`PMIX_SERVER_TOOL_SUPPORT` (bool) |mdash| The host RM wants to
  declare itself as willing to accept tool connection requests.

* :pmix:attr:`PMIX_SERVER_REMOTE_CONNECTIONS` (bool) (deprecated) |mdash| Allow
  connections from remote tools. Forces the PMIx server to not exclusively use
  loopback device.

* :pmix:attr:`PMIX_SERVER_SYSTEM_SUPPORT` (bool) |mdash| The host RM wants to
  declare itself as being the local system server for PMIx connection requests.

* :pmix:attr:`PMIX_SERVER_SESSION_SUPPORT` (bool) |mdash| The host RM wants to
  declare itself as being the local session server for PMIx connection
  requests.

* :pmix:attr:`PMIX_SERVER_START_TIME` (char\*) |mdash| Time when the server
  started - i.e., when the server created it's rendezvous file (given in ctime
  string format).

* :pmix:attr:`PMIX_SERVER_TMPDIR` (char\*) |mdash| Top-level temporary
  directory for all client processes connected to this server, and where the
  PMIx server will place its tool rendezvous point and contact information.

* :pmix:attr:`PMIX_SYSTEM_TMPDIR` (char\*) |mdash| Temporary directory for this
  system, and where a PMIx server that declares itself to be a system-level
  server will place a tool rendezvous point and contact information.

* :pmix:attr:`PMIX_SERVER_ENABLE_MONITORING` (bool) |mdash| Enable PMIx
  internal monitoring by the PMIx server.

* :pmix:attr:`PMIX_SERVER_NSPACE` (char\*) |mdash| Name of the namespace to use
  for this PMIx server.

* :pmix:attr:`PMIX_SERVER_RANK` (pmix_rank_t) |mdash| Rank of this PMIx server.

* :pmix:attr:`PMIX_SERVER_GATEWAY` (bool) |mdash| Server is acting as a gateway
  for PMIx requests that cannot be serviced on backend nodes (e.g., logging to
  email).

* :pmix:attr:`PMIX_SERVER_SCHEDULER` (bool) |mdash| Server is supporting system
  scheduler and desires access to appropriate WLM-supporting features.
  Indicates that the library is to be initialized for scheduler support.

* :pmix:attr:`PMIX_EXTERNAL_PROGRESS` (bool) |mdash| The host shall progress
  the PMIx library via calls to :ref:`PMIx_Progress(3) <man3-PMIx_Progress>`

* :pmix:attr:`PMIX_HOMOGENEOUS_SYSTEM` (bool) |mdash| The nodes comprising the
  session are homogeneous - i.e., they each contain the same number of
  identical packages, fabric interfaces, GPUs, and other devices.

* :pmix:attr:`PMIX_SINGLETON` (char\*) |mdash| String representation
  (nspace.rank) of proc ID for the singleton the server was started to support

Server Support Functions
------------------------

The following APIs allow the RM daemon that hosts the PMIx server library to
request specific services from the PMIx library.

``PMIx_generate_regex``
^^^^^^^^^^^^^^^^^^^^^^^

See ``PMIx_generate_regex``.

``PMIx_generate_ppn``
^^^^^^^^^^^^^^^^^^^^^

See ``PMIx_generate_ppn``.

``PMIx_server_register_nspace``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`.

``PMIx_server_deregister_nspace``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deregister_nspace(3) <man3-PMIx_server_deregister_nspace>`.

``PMIx_server_register_resources``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_register_resources(3) <man3-PMIx_server_register_resources>`.

``PMIx_server_deregister_resources``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`.

``PMIx_server_register_client``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_register_client(3) <man3-PMIx_server_register_client>`.

``PMIx_server_deregister_client``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deregister_client(3) <man3-PMIx_server_deregister_client>`.

``PMIx_server_setup_fork``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_setup_fork(3) <man3-PMIx_server_setup_fork>`.

``PMIx_server_dmodex_request``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_dmodex_request(3) <man3-PMIx_server_dmodex_request>`.

``PMIx_server_setup_application``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_setup_application(3) <man3-PMIx_server_setup_application>`.

``PMIx_Register_attributes``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Register_attributes(3) <man3-PMIx_Register_attributes>`.

``PMIx_server_setup_local_support``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_setup_local_support(3) <man3-PMIx_server_setup_local_support>`.

``PMIx_server_IOF_deliver``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_IOF_deliver(3) <man3-PMIx_server_IOF_deliver>`.

``PMIx_server_collect_inventory``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_collect_inventory(3) <man3-PMIx_server_collect_inventory>`.

``PMIx_server_deliver_inventory``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_deliver_inventory(3) <man3-PMIx_server_deliver_inventory>`.

``PMIx_server_generate_locality_string``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_generate_locality_string(3) <man3-PMIx_server_generate_locality_string>`.

``PMIx_server_generate_cpuset_string``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_generate_cpuset_string(3) <man3-PMIx_server_generate_cpuset_string>`.

``PMIx_server_define_process_set``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_define_process_set(3) <man3-PMIx_server_define_process_set>`.

``PMIx_server_delete_process_set``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_server_delete_process_set(3) <man3-PMIx_server_delete_process_set>`.


.. _std-chap-server-func-pointers:

Server Function Pointers
------------------------

PMIx utilizes a "function-shipping" approach to support for implementing the
server-side of the protocol. This method allows RMs to implement the server
without being burdened with PMIx internal details. When a request is received
from the client, the corresponding server function will be called with the
information.

Any functions not supported by the RM can be indicated by a ``NULL`` for the
function pointer. PMIx implementations are required to return a
``PMIX_ERR_NOT_SUPPORTED`` status to all calls to functions that require host
environment support and are not backed by a corresponding server module entry.
Host environments may, if they choose, include a function pointer for
operations they have not yet implemented and simply return
``PMIX_ERR_NOT_SUPPORTED``.

Functions that accept directives (i.e., arrays of :ref:`pmix_info_t(5)
<man5-pmix_info_t>` structures) must check any provided directives for those
marked as *required* via the ``PMIX_INFO_REQD`` flag. PMIx client and server
libraries are required to mark any such directives with the
``PMIX_INFO_REQD_PROCESSED`` flag should they have handled the request. Any
required directive that has not been marked therefore becomes the
responsibility of the host environment. If a required directive that hasn't
been processed by a lower level cannot be supported by the host, then the
``PMIX_ERR_NOT_SUPPORTED`` error constant must be returned. If the directive
can be processed by the host, then the host shall do so and mark the attribute
with the ``PMIX_INFO_REQD_PROCESSED`` flag.

The host RM will provide the function pointers in a
:ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>` structure passed to
:ref:`PMIx_server_init(3) <man3-PMIx_server_init>`. The module structure and
associated function references are defined in this section.

.. admonition:: Advice to host environments

   For performance purposes, the host server is required to return as quickly
   as possible from all functions. Execution of the function is thus to be done
   asynchronously so as to allow the PMIx server support library to handle
   multiple client requests as quickly and scalably as possible.

   All data passed to the host server functions is "owned" by the PMIX server
   support library and must not be free'd. Data returned by the host server via
   callback function is owned by the host server, which is free to release it
   upon return from the callback

``pmix_server_module_t`` Module
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>`.

``pmix_server_client_connected_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_client_connected_fn_t <man5-pmix_server_module_t>`.

``pmix_server_client_connected2_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_client_connected2_fn_t <man5-pmix_server_module_t>`.

``pmix_server_client_finalized_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_client_finalized_fn_t <man5-pmix_server_module_t>`.

``pmix_server_abort_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_abort_fn_t <man5-pmix_server_module_t>`.

``pmix_server_fencenb_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_fencenb_fn_t <man5-pmix_server_module_t>`.

``pmix_server_dmodex_req_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_dmodex_req_fn_t <man5-pmix_server_module_t>`.

``pmix_server_publish_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_publish_fn_t <man5-pmix_server_module_t>`.

``pmix_server_lookup_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_lookup_fn_t <man5-pmix_server_module_t>`.

``pmix_server_unpublish_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_unpublish_fn_t <man5-pmix_server_module_t>`.

``pmix_server_spawn_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_spawn_fn_t <man5-pmix_server_module_t>`.

``pmix_server_connect_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_connect_fn_t <man5-pmix_server_module_t>`.

``pmix_server_disconnect_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_disconnect_fn_t <man5-pmix_server_module_t>`.

``pmix_server_register_events_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_register_events_fn_t <man5-pmix_server_module_t>`.

``pmix_server_deregister_events_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_deregister_events_fn_t <man5-pmix_server_module_t>`.

``pmix_server_notify_event_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_notify_event_fn_t <man5-pmix_server_module_t>`.

``pmix_server_listener_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_listener_fn_t <man5-pmix_server_module_t>`.

``pmix_server_query_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_query_fn_t <man5-pmix_server_module_t>`.

``pmix_server_tool_connection2_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_tool_connection2_fn_t <man5-pmix_server_module_t>`.

``pmix_server_tool_connection_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_tool_connection_fn_t <man5-pmix_server_module_t>`.

``pmix_server_log2_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_log2_fn_t <man5-pmix_server_module_t>`.

``pmix_server_log_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_log_fn_t <man5-pmix_server_module_t>`.

``pmix_server_alloc_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_alloc_fn_t <man5-pmix_server_module_t>`.

``pmix_server_job_control_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_job_control_fn_t <man5-pmix_server_module_t>`.

``pmix_server_monitor_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_monitor_fn_t <man5-pmix_server_module_t>`.

``pmix_server_get_cred_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_get_cred_fn_t <man5-pmix_server_module_t>`.

``pmix_server_validate_cred_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_validate_cred_fn_t <man5-pmix_server_module_t>`.

Credential validation callback function
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_validation_cbfunc_t(5) <man5-pmix_callback_functions>`.

``pmix_server_iof_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_iof_fn_t <man5-pmix_server_module_t>`.

``pmix_server_stdin_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_stdin_fn_t <man5-pmix_server_module_t>`.

``pmix_server_grp_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_grp_fn_t <man5-pmix_server_module_t>`.

``pmix_server_fabric_fn_t``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_server_fabric_fn_t <man5-pmix_server_module_t>`.
