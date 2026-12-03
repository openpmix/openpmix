.. _std-chap-data-sharing:

Data Access and Sharing
=======================

In PMIx key-value pairs are the primary way that information is shared between
processes in the PMIx universe. A key-value pair consists of a string key and a
value data structure which includes the type of the value's data. Each key is
unique within the context or domain in which it exists. The context or domain
of a key in PMIx is called a data realm. This chapter describes how key-value
pairs are made available and accessed by clients.

A key-value pair has a scope defined by its data realm. PMIx defines data
realms for sessions, jobs, applications, nodes, processes and a special realm
for publish/lookup information. These are explained more fully in chapters
:ref:`std-chap-api-rsvd-keys` and :ref:`std-chap-pub`.

The source or provider of key-value pairs can be the host environment or a PMIx
client. The host environment can provide key-values pairs in any realm except
for the publish/lookup realm. PMIx clients can only provide key-values pairs
within their own process realm and the publish/lookup realm. The value of a key
is not necessarily static and can be modified by the original provider of the
key.

PMIx classifies keys as either reserved or non-reserved. Only keys provided by
a host environment or PMIx implementation can begin with ``"pmix"`` and are
called reserved keys. Host environments and PMIx implementations must only
provide keys that begin with ``"pmix"`` to avoid conflicts with keys that are
provided by clients. Reserved keys are documented in Chapter
:ref:`std-chap-api-rsvd-keys`. Each standardized reserved key has an associated
macro that is documented along with its description. Likewise clients can only
provide keys that do not begin with ``"pmix"`` to avoid conflicting with keys
provided by the host environment or PMIx implementation. The string
representation and the macro are equivalent methods to refer to a key.
Throughout this document, the macro is used rather than its string value to
refer to reserved keys. Clients cannot create reserved keys, nor can they
modify the value of reserved keys. The way reserved keys are accessed by
clients is different than for non-reserved keys as explained in Chapter
:ref:`std-chap-api-rsvd-keys`.

Host environments are not required to provide all keys that are documented in
the standard. However, when providing keys that are documented, they must
adhere to the behavior defined by the standard for reserved keys. An
implementation cannot provide a reserved key that behaves differently than what
is in the standard. Implementations are encouraged to standardize any
non-standardized, reserved keys that they provide to avoid conflicting with
other implementations or efforts to standardize the same key.

Host environments are permitted to provide non-reserved keys and
non-standardized reserved keys. However there are important caveats to
providing either of these categories of keys that are explained in Section
:ref:`std-chap-data-sharing-non-rsvd-keys` and Chapter
:ref:`std-chap-api-rsvd-keys`. Host environments should avoid providing
reserved keys which are not standardized. If the reserved key is later
standardized to behave in a way that is different from the behavior provided by
the host environment, the host environment will not be compliant with the PMIx
standard.

Reserved keys are set by the host environment and are made available at client
initialization. Each key is associated with a data realm and the retrieval API
call will indicate the realm being queried. Reserved keys are used to access
information about a client's execution context. After initialization, the
client can access reserved keys using the :ref:`PMIx_Get(3) <man3-PMIx_Get>`
API. Common information that a client may access includes, but is not limited
to, the name of the host it is executing on, the number of peer processes in
its namespace, the number of peer processes in its application, and its job
rank.

Non-reserved keys are provided by clients. A call to :ref:`PMIx_Put(3)
<man3-PMIx_Put>` will result in a key-value being associated with the calling
client within its process data realm. There is no mechanism to retract a
key-value that has been made available by a client through :ref:`PMIx_Put(3)
<man3-PMIx_Put>`. The key can be assigned a new value, but cannot be removed
entirely. Although key values can originate from different sources, they are
always retrieved using the :ref:`PMIx_Get(3) <man3-PMIx_Get>` and
:ref:`PMIx_Get_nb(3) <man3-PMIx_Get>` API.

The publish/lookup data realm is accessed through a separate set of APIs.
:ref:`PMIx_Put(3) <man3-PMIx_Put>` cannot add or modify key-values within the
publish/lookup realm and :ref:`PMIx_Lookup(3) <man3-PMIx_Lookup>` cannot access
key-values outside the publish/lookup realm. This data realm is described in
detail is chapter :ref:`std-chap-pub`. Although :ref:`PMIx_Publish(3)
<man3-PMIx_Publish>` and :ref:`PMIx_Lookup(3) <man3-PMIx_Lookup>` are analogous
to :ref:`PMIx_Put(3) <man3-PMIx_Put>` and :ref:`PMIx_Get(3) <man3-PMIx_Get>` in
that both pairs of APIs provide functionality for exposing and retreiving
key-values, the semantics vary significantly. For example, :ref:`PMIx_Lookup(3)
<man3-PMIx_Lookup>` includes the ability to wait until a key is defined before
returning. :ref:`PMIx_Publish(3) <man3-PMIx_Publish>` can restrict the scope of
who can access data to its own namespace, the host environment, the session it
is executing in, all processes or even custom scopes, while :ref:`PMIx_Put(3)
<man3-PMIx_Put>` can restrict the scope of who can access data to the node it
is executing on, remote nodes, all nodes or only itself. The publish/lookup
data realm is useful for advertising information that is not necessarily
specific to one process to other processes in the PMIx universe. The process
accessing this information does *not* need to know the identity of the process
that provided the data.

PMIx does not provide a mechanism to asynchronously notify a process about the
availability of key-value information once it is made available by another
process. However, the nonblocking accessor interfaces (e.g.,
:ref:`PMIx_Get_nb(3) <man3-PMIx_Get>`, :ref:`PMIx_Lookup_nb(3)
<man3-PMIx_Lookup>`) may provide a degree of asynchronous notification on
information availability.

Process related key-value exchanges allow a PMIx process to share information
specific to itself, and access information specific to one or more processes in
the PMIx universe. These interactions occur within the process data realm. The
'put/commit/get' exchange pattern is often used to exchange process related
information. Optionally, a 'put/commit/fence/get' exchange pattern adds the
'fence' synchronization (and possible collective exchange) for applications
that desire it. Commonly, these exchange patterns are used in a *business card
exchange* (a.k.a. *modex exchange*) where one PMIx client shares its
connectivity information, then other PMIx clients access that information to
establish a connection with that client. In some environments that support
"instant-on" all connectivity information for PMIx clients is stored in the
job-level information at process creation time and is accessible to the clients
without the need to perform any additional key-value exchange.

Keys can exist in multiple data realms, possibly with different values. PMIx
clients can access available information associated with any of the data
realms. For example, a client can access the number of nodes
(:pmix:attr:`PMIX_NUM_NODES`) used by a session, job, or application. Rather
than having three different attributes, a single attribute is used but with the
data realm context of the query specified as additional attributes. Examples of
these access patterns are presented in Section
:ref:`std-chap-api-rsvd-keys-getex`.

PMIx clients can share key-value pairs associated with themselves by using the
:ref:`PMIx_Put(3) <man3-PMIx_Put>` function. The :ref:`PMIx_Put(3)
<man3-PMIx_Put>` function automatically associates the key-value pair with the
calling process, thus making it specific to that process. A client may call
:ref:`PMIx_Put(3) <man3-PMIx_Put>` as many times as necessary and the data is
not available to other processes until explicitly committed. A client must call
:ref:`PMIx_Commit(3) <man3-PMIx_Commit>` to make accessible all key-value pairs
previously put by this process to all other processes in the PMIx universe.
This put and commit pattern provides implementors the opportunity to make
individual :ref:`PMIx_Put(3) <man3-PMIx_Put>` calls efficient local operations,
and then make the whole set of key-value pairs accessible in a single step.

PMIx clients can access the key-value pairs associated with any process data
realm in the PMIx universe (including the calling process) by passing the
specific process name of the target process to the :ref:`PMIx_Get(3)
<man3-PMIx_Get>` and :ref:`PMIx_Get_nb(3) <man3-PMIx_Get>` functions. The PMIx
server local to the calling process will retrieve that key-value pair from the
PMIx server associated with the target process. Clients can also access
session, job, application, node, and namespace level information by using the
:ref:`PMIx_Get(3) <man3-PMIx_Get>` and :ref:`PMIx_Get_nb(3) <man3-PMIx_Get>`
functions as shown in Section :ref:`std-chap-api-rsvd-keys-getex`. The
completion semantics for :ref:`PMIx_Get(3) <man3-PMIx_Get>` and
:ref:`PMIx_Get_nb(3) <man3-PMIx_Get>` differ depending on the type of key and
its availability. See Sections :ref:`std-chap-data-sharing-retrules` and
:ref:`std-chap-api-rsvd-keys-retrules`. For example, if a non-reserved key is
not available, the :ref:`PMIx_Get(3) <man3-PMIx_Get>` or :ref:`PMIx_Get_nb(3)
<man3-PMIx_Get>` call will not complete, by default, until that key-value pair
becomes available.


.. _std-chap-data-sharing-non-rsvd-keys:

Non-reserved keys
-----------------

*Non-reserved keys* are keys whose string representation begin with a prefix
other than ``"pmix"``. Such keys are defined by a client when information needs
to be exchanged between processes, for example, where connection information is
required and the host environment does not support the :term:`instant on`
option or where the host environment does not provide a required piece of data.
Other than the prefix, there are no restrictions on the use or content of
non-reserved keys.

PMIx provides support for two methods of exchanging non-reserved keys:

* Global, collective exchange of the information prior to retrieval. This is
  accomplished by executing a barrier operation that includes collection and
  exchange of the data provided by each process such that each process has
  access to the full set of data from all participants once the operation has
  completed. PMIx provides the :ref:`PMIx_Fence(3) <man3-PMIx_Fence>` function
  (or its non-blocking equivalent) for this purpose, accompanied by the
  :pmix:attr:`PMIX_COLLECT_DATA` qualifier.

* Direct, on-demand retrieval of the information. No barrier or global exchange
  is conducted in this case. Instead, information is retrieved from the host
  where that process is executing upon request - i.e., a call to
  :ref:`PMIx_Get(3) <man3-PMIx_Get>` results in a data exchange with the PMIx
  server on the remote host. Various caching strategies may be employed by the
  host environment and/or PMIx implementation to reduce the number of
  retrievals. Note that this method requires that the host environment both
  know the location of the posting process and support direct information
  retrieval.

Both of the above methods are based on retrieval from a specific process -
i.e., the ``proc`` argument to :ref:`PMIx_Get(3) <man3-PMIx_Get>` must include
both the namespace and the rank of the process that posted the information.
However, in some cases, non-reserved keys are provided on a globally unique
basis and the retrieving process has no knowledge of the identity of the
process posting the key. This is typically found in legacy applications (where
the originating process identifier is often embedded in the key itself) and in
unstructured applications that lack rank-related behavior. In these cases, the
key remains associated with the namespace of the process that posted it, but is
retrieved by use of the ``PMIX_RANK_UNDEF`` rank. In addition, the keys must be
globally exchanged prior to retrieval as there is no way for the host to
otherwise locate the source for the information.

Note that the retrieval rules for non-reserved keys (detailed in Section
:ref:`std-chap-data-sharing-retrules`) differ significantly from those used for
reserved keys.


.. _std-chap-data-sharing-set:

Posting Key/Value Pairs
-----------------------

PMIx clients can post non-reserved key-value pairs associated with themselves
by using :ref:`PMIx_Put(3) <man3-PMIx_Put>`. Alternatively, PMIx clients can
cache both reserved and non-reserved key-value pairs accessible only by the
caller via the :ref:`PMIx_Store_internal(3) <man3-PMIx_Store_internal>` API.

``PMIx_Put``
^^^^^^^^^^^^

See :ref:`PMIx_Put(3) <man3-PMIx_Put>`.

``PMIx_Store_internal``
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Store_internal(3) <man3-PMIx_Store_internal>`.

``PMIx_Commit``
^^^^^^^^^^^^^^^

See :ref:`PMIx_Commit(3) <man3-PMIx_Commit>`.


.. _std-chap-data-sharing-retrules:

Retrieval rules for non-reserved keys
-------------------------------------

Since non-reserved keys cannot, by definition, have been provided by the host
environment, their retrieval follows significantly different rules than those
defined for reserved keys (as detailed in Section
:ref:`std-chap-api-rsvd-keys`). :ref:`PMIx_Get(3) <man3-PMIx_Get>` for a
non-reserved key will obey the following precedence search:

#. If the :pmix:attr:`PMIX_GET_REFRESH_CACHE` attribute is given, then the
   request is first forwarded to the local PMIx server which will then update
   the client's cache. Note that this may not, depending upon implementation
   details, result in any action.

#. Check the local PMIx client cache for the requested key - if not found and
   either the :pmix:attr:`PMIX_OPTIONAL` or :pmix:attr:`PMIX_GET_REFRESH_CACHE`
   attribute was given, the search will stop at this point and return the
   ``PMIX_ERR_NOT_FOUND`` status.

#. Request the information from the local PMIx server. The server will check
   its cache for the specified key. If the value still isn't found and the
   :pmix:attr:`PMIX_IMMEDIATE` attribute was given, then the library shall
   return the ``PMIX_ERR_NOT_FOUND`` error constant to the requester.
   Otherwise, the PMIx server library will take one of the following actions:

   * If the target process has a rank of ``PMIX_RANK_UNDEF``, then this
     indicates that the key being requested is globally unique and *not*
     associated with a specific process. In this case, the server shall hold
     the request until either the data appears at the server or, if given, the
     :pmix:attr:`PMIX_TIMEOUT` is reached. In the latter case, the server will
     return the ``PMIX_ERR_TIMEOUT`` status. Note that the server may,
     depending on PMIx implementation, never respond if the caller failed to
     specify a :pmix:attr:`PMIX_TIMEOUT` and the requested key fails to arrive
     at the server.

   * If the target process is *local* (i.e., attached to the same PMIx server),
     then the server will hold the request until either the target process
     provides the data or, if given, the :pmix:attr:`PMIX_TIMEOUT` is reached.
     In the latter case, the server will return the ``PMIX_ERR_TIMEOUT``
     status. Note that data which is posted via :ref:`PMIx_Put(3)
     <man3-PMIx_Put>` but not staged with :ref:`PMIx_Commit(3)
     <man3-PMIx_Commit>` may, depending upon implementation, never appear at
     the server.

   * If the target process is *remote* (i.e., not attached to the same PMIx
     server), the server will either:

     * If the host has provided the :ref:`pmix_server_dmodex_req_fn_t
       <man5-pmix_server_module_t>` module function interface, then the server
       shall pass the request to its host for servicing. The host is
       responsible for determining the location of the target process and
       passing the request to the PMIx server at that location.

       When the remote data request is received, the target PMIx server will
       check its cache for the specified key. If the key is not present, the
       request shall be held until either the target process provides the data
       or, if given, the :pmix:attr:`PMIX_TIMEOUT` is reached. In the latter
       case, the server will return the ``PMIX_ERR_TIMEOUT`` status. The host
       shall convey the result back to the originating PMIx server, which will
       reply to the requesting client with the result of the request when the
       host provides it.

       Note that the target server may, depending on PMIx implementation, never
       respond if the caller failed to specify a :pmix:attr:`PMIX_TIMEOUT` and
       the target process fails to post the requested key.

     * if the host does not support the :ref:`pmix_server_dmodex_req_fn_t
       <man5-pmix_server_module_t>` interface, then the server will immediately
       respond to the client with the ``PMIX_ERR_NOT_FOUND`` status

.. admonition:: Implementation note

   While there is no requirement that all PMIx implementations follow the
   client-server paradigm used in the above description, implementers are
   required to provide behaviors consistent with the described search pattern.

.. admonition:: Advice to users

   Users are advised to always specify the :pmix:attr:`PMIX_TIMEOUT` value when
   retrieving non-reserved keys to avoid potential deadlocks should the
   specified key not become available.

``PMIx_Get``
------------

See :ref:`PMIx_Get(3) <man3-PMIx_Get>`.
