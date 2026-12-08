Usage example
=============

Applications normally use DPP through Open MPI's dynamic MPI Sessions functions
(``MPI_Session_dyn_v2a_psetop`` etc.). This is the PMIx request Open MPI sends for them
(``ompi/instance/instance_op_handle.c``): a grow of ``mpi://WORLD`` by 4 processes.

.. code-block:: c

   #include <pmix.h>

   uint8_t op = PMIX_PSETOP_GROW;              /* MPI_PSETOP_* and PMIX_PSETOP_* match */
   pmix_info_t *info, *col;
   pmix_data_array_t darray;

   /* per-operation parameters: the MPI_Info keys of the request */
   PMIX_DATA_ARRAY_CONSTRUCT(&darray, 1, PMIX_INFO);
   col = (pmix_info_t *) darray.array;
   PMIX_INFO_LOAD(&col[0], "mpi_num_procs_add", "4", PMIX_STRING);

   PMIX_INFO_CREATE(info, 3);
   PMIX_INFO_LOAD(&info[0], PMIX_PSETOP_TYPE, &op, PMIX_UINT8);
   PMIX_INFO_LOAD(&info[1], PMIX_PSETOP_INPUT, "mpi://WORLD", PMIX_STRING); /* comma-separated */
   PMIX_INFO_LOAD(&info[2], PMIX_PSETOP_COL, &darray, PMIX_DATA_ARRAY);
   PMIX_DATA_ARRAY_DESTRUCT(&darray);

   pmix_info_t *results = NULL;
   size_t nresults = 0;
   pmix_status_t rc = PMIx_Allocation_request(PMIX_ALLOC_SETOP, info, 3, &results, &nresults);
   /* on success, results contain PMIX_PSETOP_OUTPUT (comma-separated output PSet names);
    * PMIX_ERR_ALLOC_CANCELED means the request was canceled */
   PMIX_INFO_FREE(info, 3);

PRRTE forwards the request to a connected resource manager (DynRM, a PMIx tool) or decides
itself, executes the operation (starts or removes processes), defines the output PSets and
notifies the members. They then query the result with ``PMIx_Query_info`` and
``PMIX_QUERY_PSETOP_*`` keys and finalize it.
