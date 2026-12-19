.. _man3-PMIx_Load_topology:

PMIx_Load_topology
==================

.. include_body

``PMIx_Load_topology`` |mdash| Load the local hardware topology description.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix.h>

   pmix_status_t PMIx_Load_topology(pmix_topology_t *topo);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxClient()
  # ... after a successful foo.init() ...
  rc = foo.load_topology()


INPUT PARAMETERS
----------------

* ``topo``: Pointer to a ``pmix_topology_t`` structure into which the topology
  description of the local node is to be loaded. The structure must be
  initialized by the caller prior to the call (for example, with
  ``PMIx_Topology_construct()``). A ``source`` the caller sets before the
  call is a request for hwloc's topology whatever it says (see below).


DESCRIPTION
-----------

Obtain the topology description of the local node and load it into the provided
``pmix_topology_t`` structure. This is a blocking operation that returns once the
topology has been loaded.

hwloc is the only implementation of a topology, so a ``source`` the caller
sets is a request for hwloc's description whatever it says, and any version it
carries (``"hwloc:2.12.2"``) is not compared: the library returns the topology
it has.

The returned description should be treated as a read-only object; attempts to
modify it may result in errors. The PMIx library is responsible for performing
any required cleanup of the returned topology when the client library finalizes.

Ownership of the ``source`` field depends on who set it:

* If the caller set the ``source`` field before the call, that string belongs
  to the caller, is left as it was, and the caller remains responsible for
  releasing it.
* If the caller did *not* set the ``source`` field, the library fills it in on
  return with a read-only, statically allocated string identifying the source
  of the returned topology. The caller must **not** modify or release this
  string; the library manages its lifetime.

In neither case does the caller need to destruct the returned topology: the
topology object is shared, library-managed state, and the library performs the
necessary cleanup at finalize. A caller that does pass the structure to
``PMIx_Topology_destruct()`` (or ``PMIX_TOPOLOGY_DESTRUCT``), before or after
finalize, only clears it: the library recognizes its own topology and leaves
it intact, and releases only a ``source`` string the caller provided. Do not
free the returned topology by any other means (for example, by passing it to
``hwloc_topology_destroy`` directly).


RETURN VALUE
------------

Returns ``PMIX_SUCCESS`` when a valid topology description has been loaded. On
error, a negative value corresponding to a PMIx error constant is returned,
including:

* ``PMIX_ERR_INIT`` |mdash| the PMIx library has not been initialized.
* ``PMIX_ERR_BAD_PARAM`` |mdash| ``topo`` was ``NULL``.
* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| the operation cannot be serviced because the
  library's progress engine has been stopped.
* ``PMIX_ERR_WOULD_BLOCK`` |mdash| the call was made from the library's progress
  thread, where it would wait for itself.
* ``PMIX_ERR_NOT_SUPPORTED`` |mdash| no topology was available and hwloc could
  not discover one.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


NOTES
-----

It is the responsibility of the caller to ensure that the ``topo`` argument is
properly initialized prior to calling this API. A version in a ``source`` the
caller sets is never compared, so a caller that needs a particular hwloc
version should leave ``source`` unset and inspect the one returned, which
names the hwloc version the library was built with.


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_Init(3) <man3-PMIx_Init>`,
   :ref:`PMIx_Compute_distances(3) <man3-PMIx_Compute_distances>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`,
   :ref:`pmix_topology_t(5) <man5-pmix_topology_t>`
