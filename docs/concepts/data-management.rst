.. _std-chap-api-data-mgmt:

Data Packing and Unpacking
==========================

PMIx intentionally does not include support for internode communications in the
standard, instead relying on its host SMS environment to transfer any needed
data and/or requests between nodes. However, to support SMS environments which
must frequently transfer PMIx data structures between nodes, PMIx provides the
API presented in this chapter. These operations frequently involve PMIx-defined
data structures that include data that may have different binary
representations on different hosts. Many HPC clusters are homogeneous, and so
transferring the structures can be done rather simply. However, greater effort
is required in heterogeneous environments to ensure binary data is correctly
transferred. PMIx buffer manipulation functions are provided for this purpose
via standardized interfaces to ease adoption.

Data Buffer Type
----------------

See :ref:`pmix_data_buffer_t(5) <man5-pmix_data_buffer_t>`.

Support Macros
--------------

See :ref:`PMIX_DATA_BUFFER_STATIC_INIT <man5-pmix_data_buffer_t>`.

Support Functions
-----------------

See :ref:`PMIx_Data_buffer_create(3) <man3-PMIx_Data_buffer_create>`, :ref:`PMIx_Data_buffer_release(3) <man3-PMIx_Data_buffer_release>`, :ref:`PMIx_Data_buffer_construct(3) <man3-PMIx_Data_buffer_construct>`, :ref:`PMIx_Data_buffer_destruct(3) <man3-PMIx_Data_buffer_destruct>`, :ref:`PMIx_Data_buffer_load(3) <man3-PMIx_Data_buffer_load>`, :ref:`PMIx_Data_buffer_unload(3) <man3-PMIx_Data_buffer_unload>`.


.. _std-chap-data-mgmt-general:

General Routines
----------------

The following routines are provided to support internode transfers in
heterogeneous environments.

``PMIx_Data_pack``
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_pack(3) <man3-PMIx_Data_pack>`.

``PMIx_Data_unpack``
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_unpack(3) <man3-PMIx_Data_unpack>`.

``PMIx_Data_copy``
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_copy(3) <man3-PMIx_Data_copy>`.

``PMIx_Data_print``
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_print(3) <man3-PMIx_Data_print>`.

``PMIx_Data_copy_payload``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_copy_payload(3) <man3-PMIx_Data_copy_payload>`.

``PMIx_Data_unload``
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_unload(3) <man3-PMIx_Data_unload>`.

``PMIx_Data_load``
^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_load(3) <man3-PMIx_Data_load>`.

``PMIx_Data_compress``
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_compress(3) <man3-PMIx_Data_compress>`.

``PMIx_Data_decompress``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_decompress(3) <man3-PMIx_Data_decompress>`.

``PMIx_Data_embed``
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Data_embed(3) <man3-PMIx_Data_embed>`.
