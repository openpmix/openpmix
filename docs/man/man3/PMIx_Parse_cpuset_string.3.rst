.. _man3-PMIx_Parse_cpuset_string:

PMIx_Parse_cpuset_string
========================

.. include_body

``PMIx_Parse_cpuset_string`` |mdash| Parse the processing-unit (PU) binding
bitmap from its string representation.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix.h>

   pmix_status_t PMIx_Parse_cpuset_string(const char *cpuset_string,
                                          pmix_cpuset_t *cpuset);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxClient()
  # ... after a successful foo.init() ...
  rc, cpuset = foo.parse_cpuset_string("hwloc:0-3")


INPUT PARAMETERS
----------------

* ``cpuset_string``: NULL-terminated string representation of the binding
  bitmap, as returned by :ref:`PMIx_Get(3) <man3-PMIx_Get>` using the
  ``PMIX_CPUSET`` key. The string carries a source prefix (e.g.,
  ``"hwloc:"``), a colon, and the list of PUs (e.g., ``"hwloc:0-3,8"``).


OUTPUT PARAMETERS
-----------------

* ``cpuset``: Pointer to a ``pmix_cpuset_t`` object where the parsed bitmap is
  to be stored. On success, the object's ``bitmap`` field is populated, and
  its ``source`` field is set to ``"hwloc"`` if it was ``NULL``; the caller is
  responsible for releasing the associated storage with
  ``PMIx_Cpuset_destruct`` when done.


DESCRIPTION
-----------

Parse the string representation of the binding bitmap (as returned by
:ref:`PMIx_Get(3) <man3-PMIx_Get>` using the ``PMIX_CPUSET`` key) and set the
corresponding PU binding location information in the provided
``pmix_cpuset_t`` object.

hwloc is the only implementation of a cpuset, so the list is read as hwloc's
whatever the prefix says; the prefix may carry hwloc's version
(``"hwloc:2.12.2:0-3"``), and the list is what follows the last colon. An
empty list is an empty set. A ``source`` the caller set in ``cpuset`` before
the call is kept as it is.


RETURN VALUE
------------

Returns ``PMIX_SUCCESS`` on success, with the bitmap loaded into ``cpuset``.
On error, a negative value corresponding to a PMIx error constant is
returned, including:

* ``PMIX_ERR_INIT`` |mdash| the PMIx library has not been initialized.
* ``PMIX_ERR_BAD_PARAM`` |mdash| the string is malformed |mdash| for example,
  it lacks the ``source:`` delimiter, or the list could not be parsed
  |mdash| or the list names a processor index above the
  ``pmix_hwloc_max_cpu_index`` MCA parameter (65535 by default), or more
  processors in all than there are indices up to it.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


NOTES
-----

Unlike most PMIx APIs, ``PMIx_Parse_cpuset_string`` does not accept an array
of :ref:`pmix_info_t(5) <man5-pmix_info_t>` directives. This is an
intentional exception: the operation is a purely local parse of a string into
a bitmap and takes no attributes.


.. seealso::
   :ref:`PMIx_Get(3) <man3-PMIx_Get>`,
   :ref:`PMIx_Get_cpuset(3) <man3-PMIx_Get_cpuset>`,
   :ref:`PMIx_Get_relative_locality(3) <man3-PMIx_Get_relative_locality>`,
   :ref:`PMIx_Compute_distances(3) <man3-PMIx_Compute_distances>`,
   :ref:`PMIx_Load_topology(3) <man3-PMIx_Load_topology>`,
   :ref:`pmix_status_t(5) <man5-pmix_status_t>`,
   :ref:`pmix_cpuset_t(5) <man5-pmix_cpuset_t>`
