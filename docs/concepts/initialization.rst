.. _std-chap-api-init:

Client Initialization and Finalization
======================================

The PMIx library is required to be initialized and finalized around the usage
of most PMIx functions or macros. The APIs that may be used outside of the
initialized and finalized region are noted. All other APIs must be used inside
this region.

There are three sets of initialization and finalization functions depending
upon the role of the process in the PMIx Standard - those associated with the
PMIx :term:`client` are defined in this chapter. Similar functions
corresponding to the roles of *server* and *tool* are defined in Chapters
:ref:`std-chap-api-server` and :ref:`std-chap-api-tools`, respectively.

Note that a process can only call *one* of the initialization/finalization
functional pairs from the set of three - e.g., a process that calls the client
initialization function cannot also call the tool or server initialization
functions, and must call the corresponding client finalization function.
Regardless of the role assumed by the process, all processes have access to the
client APIs. Thus, the *server* and *tool* roles can be considered supersets of
the PMIx client.

``PMIx_Initialized``
--------------------

See :ref:`PMIx_Initialized(3) <man3-PMIx_Initialized>`.

``PMIx_Get_version``
--------------------

See :ref:`PMIx_Get_version(3) <man3-PMIx_Get_version>`.

``PMIx_Init``
-------------

See :ref:`PMIx_Init(3) <man3-PMIx_Init>`.

``PMIx_Finalize``
-----------------

See :ref:`PMIx_Finalize(3) <man3-PMIx_Finalize>`.

``PMIx_Progress``
-----------------

See :ref:`PMIx_Progress(3) <man3-PMIx_Progress>`.
