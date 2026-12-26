.. _man3-PMIx_Data_unpack:

PMIx_Data_unpack
================

.. include_body

``PMIx_Data_unpack`` |mdash| Unpack one or more values of a specified type from a
buffer.


SYNOPSIS
--------

.. code-block:: c

   #include <pmix.h>

   pmix_status_t PMIx_Data_unpack(const pmix_proc_t *source,
                                  pmix_data_buffer_t *buffer, void *dest,
                                  int32_t *max_num_values,
                                  pmix_data_type_t type);


Python Syntax
^^^^^^^^^^^^^

.. code-block:: python3

  from pmix import *

  foo = PMIxClient()
  # ... after a successful foo.init() ...
  # a Python data buffer is a dict mirroring the fields of a
  # pmix_data_buffer_t that mean anything on this side - the payload,
  # and how far the unpack cursor has advanced through it. There is
  # nothing to create or release: the dict is the buffer
  # the buffer is updated in place, so successive calls walk the payload
  rc, value = foo.data_unpack(buf, PMIX_VALUE)
  rc, info = foo.data_unpack(buf, PMIX_INFO)

INPUT PARAMETERS
----------------

* ``source``: Pointer to a ``pmix_proc_t`` structure containing the
  namespace/rank of the process that packed the buffer. Only the namespace is used
  to determine the packing version, as all processes in a namespace are required to
  use the same PMIx version. A ``NULL`` value indicates that the source is based on
  the same PMIx version as the caller.
* ``buffer``: Pointer to a ``pmix_data_buffer_t`` from which the value(s) will be
  extracted. The buffer must have already been initialized (via
  ``PMIX_DATA_BUFFER_CREATE`` or ``PMIX_DATA_BUFFER_CONSTRUCT``) and filled with
  data. The buffer's internal pointers may be updated by this call.
* ``type``: The type of the data to be unpacked |mdash| must be one of the PMIx
  defined ``pmix_data_type_t`` values, and must match the type of the next item in
  the buffer.


OUTPUT PARAMETERS
-----------------

* ``dest``: A ``void*`` pointer to the memory location into which the data is to be
  stored. The values are stored contiguously in memory. For strings, this pointer
  must be to ``(char **)`` to support multiple string operations; the unpack
  function allocates memory for each string in the array, but the caller must
  provide adequate memory for the array of pointers.


INPUT/OUTPUT PARAMETERS
-----------------------

* ``max_num_values``: On input, an ``int32_t*`` giving the number of values to
  unpack. It must equal the ``num_vals`` given to the
  :ref:`PMIx_Data_pack(3) <man3-PMIx_Data_pack>` call that packed them, and
  ``dest`` must have room for that many. Despite its name it is not a capacity
  (see DESCRIPTION). On success it is unchanged. On
  ``PMIX_ERR_UNPACK_INADEQUATE_SPACE`` it is unchanged and that many values were
  written. On any other error it is set to zero and ``dest`` must not be used.


DESCRIPTION
-----------

Unpack the next value (or values) of the specified ``type`` from ``buffer``,
storing the result at ``dest``.

Each :ref:`PMIx_Data_pack(3) <man3-PMIx_Data_pack>` call records how many values
it packed. The caller sets ``*max_num_values`` to that same number, and the two
must agree:

* **They are equal.** Every value is unpacked and ``PMIX_SUCCESS`` is returned.
* **The buffer holds fewer values, or none.** Nothing is unpacked,
  ``*max_num_values`` is set to zero, and ``PMIX_ERR_UNPACK_FAILURE`` is
  returned.
* **The buffer holds more values.** The requested number are unpacked and
  ``PMIX_ERR_UNPACK_INADEQUATE_SPACE`` is returned. The rest are not consumed,
  and the buffer cannot be unpacked any further.

PMIx has never supported unpacking a different number of values than were packed.
The count is the number the caller expects, not the size of the storage it
offers. Releases before v7.0 did not detect a buffer holding fewer values: they
unpacked what was there, lowered ``*max_num_values`` to match and returned
``PMIX_SUCCESS``, and earlier versions of this page described that as the
behavior. A caller that had sized its storage from a count read earlier in the
same buffer went on to use elements that were never written. v7.0 reports the
mismatch as an error.

Values packed in separate calls are separate entries and must be unpacked in
separate calls. Packing N values one at a time and unpacking them with one call
asking for N is a mismatch.

Values must be unpacked in the same order, and with the same types, in which they
were packed with :ref:`PMIx_Data_pack(3) <man3-PMIx_Data_pack>`. Specifying a
``type`` that does not match the type of the next item in the buffer, or attempting
to read past the end of the stored data, is reported as an error.

Unpacking is a nondestructive process |mdash| the values are not removed from the
buffer. It is therefore possible to re-unpack a value from the same buffer by
resetting the buffer's unpack pointer.

The ``source`` identifies the process that packed the buffer. It is used solely to
resolve any data-type representation differences between PMIx versions, allowing the
library to interpret the packed bytes using the wire format the source used. The
source must therefore be known before unpacking; because all processes in a
namespace use the same PMIx version, the caller need only know one process from the
source's namespace. Passing ``NULL`` selects the caller's own version.

A pointer has no meaning outside the process that packed it, so its value is not
carried. A ``PMIX_POINTER`` held in a value is unpacked as ``NULL``, and a data
array of ``PMIX_POINTER`` as one with no elements.

Data that was packed using a type that does not explicitly specify its size may lose
precision when unpacked by a non-homogeneous recipient. PMIx will do its best to
manage heterogeneity between the packer and unpacker. A value larger than the
recipient can handle produces an error that is generated here, at unpack time, and
cannot be detected during packing.

.. note::
   The data-type check is not completely safe: a corrupted buffer may happen to
   contain a byte pattern at the current unpack position that matches the requested
   type flag even though it is not a valid value of that type. This limitation
   applies to all unpack operations.


RETURN VALUE
------------

Returns ``PMIX_SUCCESS`` on success. On error, a negative value corresponding to
a PMIx error constant is returned, including:

* ``PMIX_ERR_BAD_PARAM`` |mdash| the provided ``buffer`` or ``dest`` is ``NULL``.
* ``PMIX_ERR_UNKNOWN_DATA_TYPE`` |mdash| the specified data type is not known to
  this implementation, or does not match the next item in the buffer.
* ``PMIX_ERR_UNPACK_FAILURE`` |mdash| the buffer holds fewer values of the
  requested type than ``*max_num_values``, or none; nothing was unpacked. Also
  returned when the count stored in the buffer is malformed, or when arrays are
  nested inside one another more deeply than the ``bfrops_base_max_array_depth``
  MCA parameter allows (100 levels by default).
* ``PMIX_ERR_UNPACK_INADEQUATE_SPACE`` |mdash| the buffer holds more values than
  ``*max_num_values``; that many were unpacked and the buffer cannot be unpacked
  further.
* ``PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER`` |mdash| the unpack attempted to read
  beyond the end of the data stored in the buffer. Also returned when an array in
  the buffer claims more elements than the remaining data could hold, or would
  take more memory than the ``bfrops_base_max_unpack_size`` MCA parameter allows
  one call (no limit by default).
* ``PMIX_ERR_OUT_OF_RESOURCE`` |mdash| insufficient memory to complete the
  operation.
* ``PMIX_ERR_NOT_FOUND`` |mdash| the ``source`` namespace could not be resolved,
  so the appropriate wire format could not be determined.
* ``PMIX_ERR_NOT_AVAILABLE`` |mdash| the operation cannot be serviced because the
  library's progress engine has been stopped.
* ``PMIX_ERR_INIT`` |mdash| the PMIx library has not been initialized.

Any other negative value indicates an appropriate error condition. PMIx error
constants are defined in ``pmix_common.h``.


NOTES
-----

The caller sets ``*max_num_values`` to the number of values that were packed and
provides storage at ``dest`` for that many. For string
arrays, the library allocates each individual string; the caller frees them (e.g.,
with ``PMIX_ARGV_FREE`` or ``free``) when they are no longer needed.

Because unpacking is nondestructive and strictly ordered, a buffer assembled with a
sequence of :ref:`PMIx_Data_pack(3) <man3-PMIx_Data_pack>` calls is recovered with a
matching sequence of ``PMIx_Data_unpack`` calls issued in the same order.


.. include:: /man/no-blocking-in-progress-thread.rst


.. seealso::
   :ref:`PMIx_Data_pack(3) <man3-PMIx_Data_pack>`,
   :ref:`PMIx_Data_copy(3) <man3-PMIx_Data_copy>`,
   :ref:`PMIx_Data_print(3) <man3-PMIx_Data_print>`,
   :ref:`PMIx_Data_copy_payload(3) <man3-PMIx_Data_copy_payload>`,
   :ref:`PMIx_Data_load(3) <man3-PMIx_Data_load>`,
   :ref:`PMIx_Data_unload(3) <man3-PMIx_Data_unload>`,
   :ref:`PMIx_Data_buffer_construct(3) <man3-PMIx_Data_buffer_construct>`,
   :ref:`pmix_data_buffer_t(5) <man5-pmix_data_buffer_t>`,
   :ref:`pmix_data_type_t(5) <man5-pmix_data_type_t>`,
   :ref:`pmix_proc_t(5) <man5-pmix_proc_t>`
