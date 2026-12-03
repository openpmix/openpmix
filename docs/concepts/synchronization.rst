.. _std-chap-api-sync:

Synchronization
===============

Applications may need to synchronize their operations at various points in
their execution. Depending on a variety of factors (e.g., the programming model
and where the synchronization point lies), the application may choose to
execute the operation using PMIx to access the communication capabilities of
the host environment's infrastructure. This is particularly useful in
situations where communication libraries are not yet initialized by the
application. Synchronization operations also offer an opportunity for processes
to exchange data at a known point in their execution. For example,
communication libraries within different processes can synchronize to exchange
information on communication endpoints for subsequent wireup of messaging
protocols.

PMIx clients can use the :ref:`PMIx_Fence(3) <man3-PMIx_Fence>` and
:ref:`PMIx_Fence_nb(3) <man3-PMIx_Fence>` functions to synchronize a set of
processes. The fence operation can be useful after an application performs a
number of :ref:`PMIx_Put(3) <man3-PMIx_Put>` operations to coordinate with
other processes that the data is available for access. This avoids unsuccessful
:ref:`PMIx_Get(3) <man3-PMIx_Get>` calls that might otherwise be invoked before
the cooresponding :ref:`PMIx_Put(3) <man3-PMIx_Put>` call is complete.

In its default form, the fence operation acts as a barrier between the
processes and does not exchange data. Clients can pass the
:pmix:attr:`PMIX_COLLECT_DATA` attribute to request that the
:ref:`PMIx_Fence(3) <man3-PMIx_Fence>` and :ref:`PMIx_Fence_nb(3)
<man3-PMIx_Fence>` functions exchange all committed data between all involved
servers during the synchronization operation. This will make local to each
process the data put by other processes resulting in faster resolution of
:ref:`PMIx_Get(3) <man3-PMIx_Get>` and :ref:`PMIx_Get_nb(3) <man3-PMIx_Get>`
function calls at the cost of a synchronous data exchange and associated memory
footprint expansion. In many situations this attribute may have performance
benefits as many systems are optimized for transporting larger amounts of data.
In such applications, a 'put/commit/fence/get' pattern is common for
efficiently exchanging key-value pairs. For applications where only a small
subset of clients access another small subset's key-value pairs this attribute
may not be beneficial. As such, applications are not required to use
:ref:`PMIx_Fence(3) <man3-PMIx_Fence>` or :ref:`PMIx_Fence_nb(3)
<man3-PMIx_Fence>` functions nor the associated data collection attribute to
ensure correctness of PMIx get/put functionality.

``PMIx_Fence``
--------------

See :ref:`PMIx_Fence(3) <man3-PMIx_Fence>`.

``PMIx_Fence_nb``
-----------------

See :ref:`PMIx_Fence_nb(3) <man3-PMIx_Fence>`.
