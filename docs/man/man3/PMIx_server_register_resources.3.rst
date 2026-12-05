.. _man3-PMIx_server_register_resources:

PMIx_server_register_resources
==============================

.. include_body

``PMIx_server_register_resources`` |mdash| Register non-namespace-related
information with the local PMIx server library.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix_server.h>

   pmix_status_t PMIx_server_register_resources(pmix_info_t info[], size_t ninfo,
                                                pmix_op_cbfunc_t cbfunc,
                                                void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxServer()
  # ... after a successful foo.init() ...
  # directives is a list of pmix_info_t dictionaries describing the
  # resources to register (this binding is blocking)
  directives = [{'key': PMIX_CLUSTER_ID,
                 'value': "cluster-a", 'val_type': PMIX_STRING}]
  rc = foo.register_resources(directives)

  # the non-blocking form returns as soon as the request has been accepted,
  # and cbfunc(status, cbdata) runs on the PMIx progress thread if and only
  # if the call returned PMIX_SUCCESS. It is the form to use on that
  # thread - in a server-module upcall, an event handler or another
  # callback - where a blocking PMIx call must not be made
  def donecb(status, cbdata):
      print("register_resources completed:", foo.error_string(status))
  rc = foo.register_resources(directives, donecb, "mycbdata")


INPUT PARAMETERS
----------------

* ``info``: Array of :ref:`pmix_info_t(5) <man5-pmix_info_t>` structures carrying
  the information to be registered (see `DIRECTIVES`_).
* ``ninfo``: Number of elements in the ``info`` array.
* ``cbfunc``: Callback function of type :ref:`pmix_op_cbfunc_t <man5-pmix_op_cbfunc_t>` invoked when the
  operation completes. A ``NULL`` value makes the call **blocking** (see
  `DESCRIPTION`_).
* ``cbdata``: Opaque pointer passed, unmodified, to ``cbfunc``.


DESCRIPTION
-----------

Register information about resources that are **not** associated with any
particular namespace with the local PMIx server library, for distribution to
local client processes. This includes information about the physical cluster
(such as its identifier, hostname, or resource-manager name), fabric devices,
GPUs, and similar resources. All information provided through this API is made
available to every job as part of its job-level information. Duplicate
information provided through
:ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>` overrides
what was registered here, but only for that specific namespace.

This API can also be used to store data collected during operations that have no
natural namespace callback |mdash| for example, the group and endpoint
information returned during a
:ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>` bootstrap, where a
local server may host only "add-member" participants and thus has no registered
callback in which to store the returned endpoint, group, and job data.

Information registered as non-namespace resources is considered **static** and is
provided here as a logical alternative to including it in every
``PMIx_server_register_nspace`` call |mdash| useful for code clarity and to avoid
repeatedly registering the same static resource information where a single server
instance supports multiple jobs.

``PMIx_server_register_resources`` supports both calling conventions. When
``cbfunc`` is non-``NULL`` the function is **non-blocking**: the request is
thread-shifted onto the progress thread, the function returns ``PMIX_SUCCESS``,
and ``cbfunc`` is invoked with the completion status. When ``cbfunc`` is ``NULL``
the function is **blocking**: it does not return until the operation completes,
returning ``PMIX_OPERATION_SUCCEEDED`` on success.

As with all non-blocking PMIx APIs, when a callback is supplied the caller
**must** keep the ``info`` array valid until ``cbfunc`` is invoked.


DIRECTIVES
----------

Any attribute conveying non-namespace resource information may be registered; the
values are cached and returned to jobs as job-level data. Commonly used
attributes include:

* :pmix:attr:`PMIX_CLUSTER_ID` (char*) |mdash| a string name for the cluster this
  allocation is on.
* :pmix:attr:`PMIX_RM_NAME` (char*) |mdash| the name of the resource manager.
* :pmix:attr:`PMIX_RM_VERSION` (char*) |mdash| the resource-manager version.
* :pmix:attr:`PMIX_SERVER_HOSTNAME` (char*) |mdash| the host where the target server is
  located.
* :pmix:attr:`PMIX_NODE_INFO_ARRAY` (pmix_data_array_t\*) |mdash| an array describing a
  node and the resources it hosts (for example, its ``PMIX_HOSTNAME``,
  ``PMIX_HOSTNAME_ALIASES``, ``PMIX_NODEID``, ``PMIX_AVAIL_PHYS_MEMORY``, and
  fabric-device descriptions).

In addition, this API is used internally to convey group bootstrap data via the
following attributes, which receive special handling:

* :pmix:attr:`PMIX_GROUP_INFO_ARRAY` / :pmix:attr:`PMIX_GROUP_INFO` (pmix_data_array_t\*) |mdash|
  group information to be stored in the server's hash table. Requires a
  ``PMIX_GROUP_CONTEXT_ID`` to also be provided.
* :pmix:attr:`PMIX_GROUP_ENDPT_DATA` (pmix_data_array_t\*) |mdash| an array of
  ``pmix_info_t`` carrying the endpoint data contributed by one member of the
  group during construction. The first element must be that process'
  ``PMIX_PROCID`` and the second the ``PMIX_DATA_SCOPE`` at which the remaining
  elements are to be stored. This is the shape the PMIx client library builds
  when it contributes endpoint data to a group construct, where it is keyed as
  ``PMIX_PROC_INFO_ARRAY``; the host relabels each contribution with this
  attribute when handing it back to the server.
* :pmix:attr:`PMIX_GROUP_CONTEXT_ID` (size_t) |mdash| the context identifier associated
  with the group information being stored.
* :pmix:attr:`PMIX_GROUP_JOB_INFO` (pmix_byte_object_t) |mdash| packed job-level
  information associated with the group.
* :pmix:attr:`PMIX_USERID` (uint32_t, or a user name as a string) |mdash| a user the
  server is to know when deciding access to a job by user and group, with the
  groups it belongs to:

  * :pmix:attr:`PMIX_USER_GRPIDS` (``pmix_data_array_t`` of group ids or names) |mdash|
    every group the user belongs to, primary and supplementary;
  * or a single ``PMIX_GRPID`` |mdash| the user belongs to that group alone.
    A ``PMIX_GRPID`` array is refused with ``PMIX_ERR_BAD_PARAM``: the groups
    are ``PMIX_USER_GRPIDS``.

  The server keeps the groups given, replacing any it had for the user, and
  never looks them up. A ``PMIX_USERID`` given with neither records nothing: the
  user is then judged by the one group each of its requests is made under. This
  is an identity, not information about the resources, and is not passed to any
  job. The record is kept until the user is deregistered with
  :ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`.


CALLBACK FUNCTION
-----------------

When ``cbfunc`` is provided, it has the signature ``pmix_op_cbfunc_t``:

.. code-block:: c

   typedef void (*pmix_op_cbfunc_t)(pmix_status_t status, void *cbdata);

It is invoked with the completion ``status`` of the registration and the
``cbdata`` originally passed to ``PMIx_server_register_resources``.


RETURN VALUE
------------

For the non-blocking form (``cbfunc`` non-``NULL``), a return of ``PMIX_SUCCESS``
indicates only that the request was accepted for processing; the final status is
delivered to ``cbfunc``.

For the blocking form (``cbfunc`` is ``NULL``), a return of
``PMIX_OPERATION_SUCCEEDED`` indicates that the registration completed
successfully and no callback is invoked. Other returns include:

* ``PMIX_ERR_INIT`` |mdash| the PMIx server library has not been initialized.
* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| the operation cannot be serviced because the
  library's progress engine has been stopped.
* ``PMIX_ERR_BAD_PARAM`` |mdash| an invalid argument was supplied (for example,
  group information provided without an accompanying context identifier).

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


.. note::

   **This is not the recommended way to revise a running job's data.** The API
   does not forbid it |mdash| values registered here are pushed into every
   namespace the server already holds, so a call carrying only changed values
   does reach jobs that are already running |mdash| but what it expresses is
   "these resources exist", not "this job's description has changed". A host
   that means the latter should say so with
   :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`,
   with ``PMIX_NSPACE_UPDATE`` set to ``true``; that call names the namespace it
   revises, whereas this one applies to all of them.


NOTES
-----

This is a server-role API, available only after
:ref:`PMIx_server_init(3) <man3-PMIx_server_init>`. Because the registered
information is static, there is no requirement to deregister it before finalizing
the library; the library cleans it up as part of normal finalization. Use
:ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`
only when client processes should no longer have access to the information.


AVAILABILITY
------------

.. pmix:availability::

   PMIx_server_register_resources


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`,
   :ref:`PMIx_server_deregister_resources(3) <man3-PMIx_server_deregister_resources>`,
   :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`,
   :ref:`pmix_info_t(5) <man5-pmix_info_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`
