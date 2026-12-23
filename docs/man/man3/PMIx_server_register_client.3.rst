.. _man3-PMIx_server_register_client:

PMIx_server_register_client
===========================

.. include_body

``PMIx_server_register_client`` |mdash| Register a local client process with
the PMIx server library.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix_server.h>

   pmix_status_t PMIx_server_register_client(const pmix_proc_t *proc,
                                             uid_t uid, gid_t gid,
                                             void *server_object,
                                             pmix_op_cbfunc_t cbfunc, void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxServer()
  # ... after registering the namespace ...
  rc = foo.register_client({'nspace': "myjob", 'rank': 0}, 1000, 1000)

  # the non-blocking form returns as soon as the request has been accepted,
  # and cbfunc(status, cbdata) runs on the PMIx progress thread if and only
  # if the call returned PMIX_SUCCESS. It is the form to use on that
  # thread - in a server-module upcall, an event handler or another
  # callback - where a blocking PMIx call must not be made
  def donecb(status, cbdata):
      print("register_client completed:", foo.error_string(status))
  rc = foo.register_client({'nspace': "myjob", 'rank': 0}, 1000, 1000,
                           donecb, "mycbdata")


INPUT PARAMETERS
----------------

* ``proc``: Pointer to a :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` structure
  identifying the client by namespace and rank.
* ``uid``: The expected user ID of the child process.
* ``gid``: The expected group ID of the child process.
* ``server_object``: An optional opaque pointer the host wishes to associate
  with this client. If provided, the library returns it to the host whenever a
  server-module function is invoked in relation to this specific process,
  letting the host access its tracking object without a namespace/rank lookup.
  May be ``NULL``.
* ``cbfunc``: Callback function of type :ref:`pmix_op_cbfunc_t <man5-pmix_op_cbfunc_t>` invoked when the
  registration completes. A ``NULL`` value makes the call *blocking* (see
  `DESCRIPTION`_).
* ``cbdata``: Opaque pointer that is passed, unmodified, to ``cbfunc``.


DESCRIPTION
-----------

Register a local client process with the PMIx server library. The host resource
manager is required to execute this operation *prior to starting the client
process*, so that the library is prepared for the connection the client will
make when it calls :ref:`PMIx_Init(3) <man3-PMIx_Init>`.

The expected ``uid`` and ``gid`` allow the server library to authenticate a
client as it connects by requiring the detected user and group IDs of the
connecting process to match the registered values. Because this check is
performed at registration time, the detected user and group IDs are not passed
to the host again in the ``pmix_server_client_connected2_fn_t`` server module
function.

The optional ``server_object`` provides a convenience for the host: any object
passed here is handed back to the host in subsequent server-module callbacks
that pertain to this client (for example, ``client_connected2`` or
``client_finalized``), allowing the host to track per-client state without an
internal lookup.

Like other server registration APIs, this call thread-shifts the request onto
the library's internal progress thread and supports both a non-blocking and a
blocking mode, selected by the ``cbfunc`` argument:

* When ``cbfunc`` is **non-**\ ``NULL``, the call is *non-blocking*: the
  request is posted to the progress thread and the function returns
  ``PMIX_SUCCESS`` immediately, with ``cbfunc`` invoked once the client has
  been registered.
* When ``cbfunc`` is ``NULL``, the call is *blocking*: the function does not
  return until registration is complete, and on success returns
  ``PMIX_OPERATION_SUCCEEDED``.


CALLBACK FUNCTION
-----------------

When ``cbfunc`` is provided, it has the signature ``pmix_op_cbfunc_t``:

.. code-block:: c

   typedef void (*pmix_op_cbfunc_t)(pmix_status_t status, void *cbdata);

The library invokes ``cbfunc`` from its progress thread once the client has
been registered. ``status`` is ``PMIX_SUCCESS`` on success, ``PMIX_UPDATED``
when the rank was already registered and has been updated (also a success), or
a negative PMIx error constant otherwise. ``cbdata`` is the opaque pointer passed to
``PMIx_server_register_client``.


RETURN VALUE
------------

For the non-blocking form (``cbfunc`` is non-``NULL``), a return of
``PMIX_SUCCESS`` indicates only that the request was accepted for processing;
the final status is delivered to ``cbfunc``.

For the blocking form (``cbfunc`` is ``NULL``), the return value carries the
result directly:

* ``PMIX_OPERATION_SUCCEEDED`` |mdash| the client was registered successfully
  inline; no callback is or will be invoked.
* ``PMIX_ERR_INIT`` |mdash| the PMIx server library has not been initialized.
* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| the operation cannot be serviced because
  the library's progress engine has been stopped.
* ``PMIX_ERR_NOMEM`` |mdash| the library was unable to allocate memory for the
  registration.
* ``PMIX_ERR_BAD_PARAM`` |mdash| ``proc`` is ``NULL`` or names an empty
  namespace; or ``uid`` or ``gid`` is not the job's (see `NOTES`_), and a
  message says so. Nothing is changed.
* ``PMIX_UPDATED`` |mdash| the host had already registered the rank, and it
  has been updated: the ``server_object`` given here replaces the one it had.
  Its ``uid`` and ``gid`` are the job's, as they were. This is a success, not
  an error. The first registration of a rank the library made an entry for
  itself - the singleton named by ``PMIX_SINGLETON`` - returns
  ``PMIX_SUCCESS``.
* ``PMIX_ERR_NOT_SUPPORTED`` |mdash| the namespace belongs to a self-started
  tool. A namespace holds either processes the host started (clients and
  tool-clients) or self-started tools, never both. Registering the namespace in
  full with
  :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`
  first takes the name back.
* ``PMIX_ERR_WOULD_BLOCK`` |mdash| the blocking form was called from the
  library's own progress thread. See `PROGRESS THREAD RESTRICTION`_.

``PMIX_ERR_INIT``, ``PMIX_ERR_NOT_AVAILABLE``, ``PMIX_ERR_NOMEM``, and
``PMIX_ERR_BAD_PARAM`` for ``proc``, are returned directly by both forms, since
they are detected before the request is accepted. A ``uid`` or ``gid`` that is
not the job's is reported to ``cbfunc`` by the non-blocking form.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


NOTES
-----

**Every client of a job runs as one user and one group**, which are the
job's owner's: the ``PMIX_USERID`` and ``PMIX_GRPID`` the host gave
:ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`,
or, where it gave none, the ``uid`` and ``gid`` of the first client
registered for the job. A host may give the user alone, and the first
client's ``gid`` is then the job's group. A client registered with
another ``uid`` or ``gid`` is refused with ``PMIX_ERR_BAD_PARAM`` and a
message naming the process, its ``uid`` and ``gid`` and the job's.
Namespaces whose processes run as more than one user or group are not
supported: a job's data is shared among its processes, and the library
keeps one owner for each job. This holds for a rank registered again as
well.

There is no requirement that the namespace be registered before its clients,
with one exception: while a self-started tool |mdash| one the host did not
start |mdash| holds the job's name, registering a client in it fails with
``PMIX_ERR_NOT_SUPPORTED``. Registering the namespace in full takes the name
back, so a host that registers each namespace before its clients never meets
this.
If the namespace named in ``proc`` has not yet been registered, the library
creates a placeholder namespace and appends this client to it, in anticipation
of an eventual
:ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>` call.
The namespace must be registered before the client is started, though: a client
that connects while its namespace is only a placeholder is refused
(``PMIX_ERR_INVALID_CRED``). After registering the client, the host must call
``PMIx_server_setup_fork`` to inject the environment the client needs to
connect back to this server.

From registration on, a process of this release that connects as the rank
must present the token ``PMIx_server_setup_fork`` hands out for it, and
is refused with ``PMIX_ERR_INVALID_CRED`` until then: registration keeps
a token for the rank that nobody is handed. A host may also call the two
functions in the other order. The exception is the singleton named by
``PMIX_SINGLETON`` when the server was initialized, which this server
registered itself: it was not prepared, so no token is asked of it. Its
job is that process's user's and group's.

Registering a rank the host has already registered updates it: the new
``server_object`` replaces the old one, and the call returns
``PMIX_UPDATED``. The ``uid`` and ``gid`` must be the job's, as for any
registration. A host uses this to re-register a process it restarts. The
rank keeps the connection token already handed out for it. An update never adds
a second entry for the rank, so the namespace's count of local processes is not
disturbed. Per-process data such as binding, locality and ``PMIX_REINCARNATION`` is
updated with
:ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`
instead, in a ``PMIX_PROC_INFO_ARRAY`` for the rank in an update
(``PMIX_NSPACE_UPDATE``); see "Restarting a process" there.

A host may add a process to a job that is already running by registering a
new rank of its namespace here, then preparing and starting it as usual. If
the rank takes the namespace past the number of local processes it was
registered with, that number rises by one: collectives started from then on
wait for the new process, and one already in progress counts it only if it
calls. If the host first registered the namespace again with a larger
``nlocalprocs``, the new ranks fill that count instead. The host revises the
job's ``PMIX_JOB_SIZE`` separately, with an update. See "Changing the number
of processes in a job" in
:ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`.

A process that was not registered cannot connect as a client or as a
tool-client (a tool the host starts, which is registered with this function in
the same way). Any process that connects as this namespace and rank must have
the uid and gid registered here, and only one may be connected as it at a time.
A registration lasts until the host calls
:ref:`PMIx_server_deregister_client(3) <man3-PMIx_server_deregister_client>` or
:ref:`PMIx_server_deregister_nspace(3) <man3-PMIx_server_deregister_nspace>`
|mdash| a client that finalizes, or exits, does not end it.


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_server_deregister_client(3) <man3-PMIx_server_deregister_client>`,
   :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`,
   :ref:`PMIx_server_init(3) <man3-PMIx_server_init>`,
   :ref:`PMIx_Init(3) <man3-PMIx_Init>`,
   :ref:`pmix_proc_t(5) <man5-pmix_proc_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`
