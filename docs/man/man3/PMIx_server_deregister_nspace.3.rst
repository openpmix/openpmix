.. _man3-PMIx_server_deregister_nspace:

PMIx_server_deregister_nspace
=============================

.. include_body

``PMIx_server_deregister_nspace`` |mdash| Deregister a namespace and purge all
data relating to it.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix_server.h>

   void PMIx_server_deregister_nspace(const pmix_nspace_t nspace,
                                      pmix_op_cbfunc_t cbfunc, void *cbdata);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxServer()
  # ... after registering the namespace ...
  rc = foo.deregister_nspace("myjob")

  # the non-blocking form returns as soon as the request has been accepted,
  # and cbfunc(status, cbdata) runs on the PMIx progress thread if and only
  # if the call returned PMIX_SUCCESS. It is the form to use on that
  # thread - in a server-module upcall, an event handler or another
  # callback - where a blocking PMIx call must not be made
  def donecb(status, cbdata):
      print("deregister_nspace completed:", foo.error_string(status))
  rc = foo.deregister_nspace("myjob", donecb, "mycbdata")


INPUT PARAMETERS
----------------

* ``nspace``: The namespace (a character array of maximum length
  ``PMIX_MAX_NSLEN``) to deregister.
* ``cbfunc``: Callback function of type :ref:`pmix_op_cbfunc_t <man5-pmix_op_cbfunc_t>` invoked when the
  deregistration completes. A ``NULL`` value makes the call *blocking* (see
  `DESCRIPTION`_).
* ``cbdata``: Opaque pointer that is passed, unmodified, to ``cbfunc``.


DESCRIPTION
-----------

Deregister the specified namespace and purge all objects relating to it,
including any client information for processes in that namespace. This is
intended to support persistent PMIx servers by giving the host resource manager
an opportunity to tell the PMIx server library to release all memory associated
with a completed job.

The namespace's processes are also removed from the process sets recorded by
the local server, and a set with no members left is dropped. No
``PMIX_PROCESS_SET_DELETE`` event is generated for it. Members from other
namespaces remain in the set.

Connections of the namespace's processes that are still open are closed. A
collective in progress that names a process of the namespace, and has not
received that process's contribution, records it as departed and completes on
the participants that remain.

Like :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`,
this call thread-shifts the request onto the library's internal progress
thread, where the purge is actually performed. It supports both a non-blocking
and a blocking mode, selected by the ``cbfunc`` argument:

* When ``cbfunc`` is **non-**\ ``NULL``, the call is *non-blocking*: the
  request is posted to the progress thread and the function returns
  immediately, with ``cbfunc`` invoked once the namespace has been purged. The
  caller need not retain any data across the call.
* When ``cbfunc`` is ``NULL``, the call is *blocking*: the function does not
  return until the deregistration is complete.

Because the function returns ``void``, callers that need to know the outcome
must supply a ``cbfunc`` and inspect the status delivered to it.

The deregistration is complete once the output files PMIx writes for the job, and the cleanup registered for it,
have been finished as well. They involve paths the user chose, which may not
respond, so the library waits for them no longer than the ``runas_timeout`` MCA
parameter (10 seconds by default; 0 waits without limit). After that the call
completes with the same status, and the work goes on in the background. Other
requests are served in the meantime.


CALLBACK FUNCTION
-----------------

When ``cbfunc`` is provided, it has the signature ``pmix_op_cbfunc_t``:

.. code-block:: c

   typedef void (*pmix_op_cbfunc_t)(pmix_status_t status, void *cbdata);

The library invokes ``cbfunc`` from its progress thread once the namespace has
been purged. ``status`` is ``PMIX_SUCCESS`` on success, or a negative PMIx
error constant otherwise. In particular, the callback (if provided) is invoked
with ``PMIX_ERR_INIT`` if the PMIx server library was never initialized, with
``PMIX_ERR_NOT_AVAILABLE`` if its progress engine has already been stopped,
with ``PMIX_ERR_BAD_PARAM`` if ``nspace`` is ``NULL`` or empty, and with
``PMIX_ERR_NOMEM`` if the request could not be allocated. ``cbdata`` is the
opaque pointer passed to ``PMIx_server_deregister_nspace``.


NOTES
-----

Deregistering a namespace automatically deletes all client information for that
namespace |mdash| there is no need to individually deregister its clients
first. Use
:ref:`PMIx_server_deregister_client(3) <man3-PMIx_server_deregister_client>`
to remove a single client whose process has ended while the namespace remains
active.

If the PMIx server library's progress engine has already been stopped (for
example, during finalize), the request cannot be serviced; any provided
``cbfunc`` is invoked with ``PMIX_ERR_NOT_AVAILABLE``. This function reports no
status of its own, so the callback is the only way a caller can be told, and a
caller that was given one and never heard back would wait forever.



.. include:: /man/no-blocking-in-progress-thread.rst


**Exception for this call.** ``PMIx_server_deregister_nspace`` has no return
value, so it cannot report ``PMIX_ERR_WOULD_BLOCK``. When it is passed a
``NULL`` ``cbfunc`` from the progress thread it therefore completes the
deregistration *asynchronously* on that same loop rather than refusing it.
Nothing observable is lost: every other PMIx operation is serialized through
that loop, so each will see the namespace gone exactly as it would have. Running the
handler inline is not an option |mdash| it releases peers, and the up-call the
caller is nested inside may still be holding one.


.. seealso::
   :ref:`PMIx_server_register_nspace(3) <man3-PMIx_server_register_nspace>`,
   :ref:`PMIx_server_deregister_client(3) <man3-PMIx_server_deregister_client>`,
   :ref:`PMIx_server_finalize(3) <man3-PMIx_server_finalize>`,
   :ref:`pmix_nspace_t(5) <man5-pmix_nspace_t>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`
