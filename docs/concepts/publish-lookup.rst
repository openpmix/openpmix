.. _std-chap-pub:

Publish/Lookup Operations
=========================

Chapter :ref:`std-chap-api-rsvd-keys` and Chapter
:ref:`std-chap-data-sharing-non-rsvd-keys` discussed how reserved and
non-reserved keys dealt with information that either was associated with a
specific process (i.e., the retrieving process knew the identifier of the
process that posted it) or required a synchronization operation prior to
retrieval (e.g., the case of globally unique non-reserved keys). However,
another requirement exists for an asynchronous exchange of data where neither
the posting nor the retrieving process is known in advance. For example, two
separate namespaces may need to rendezvous with each other without knowing in
advance the identity of the other namespace or when that namespace might become
active.

The APIs defined in this section focus on resolving that specific situation by
allowing processes to publish data that can subsequently be retrieved solely by
referral to its key. Mechanisms for constraining availability of the
information are also provided as a means for better targeting of the eventual
recipient(s).

Note that no presumption is made regarding how the published information is to
be stored, nor as to the entity (host environment or PMIx implementation) that
shall act as the datastore. The descriptions in the remainder of this chapter
shall simply refer to that entity as the *datastore*.

``PMIx_Publish``
----------------

See :ref:`PMIx_Publish(3) <man3-PMIx_Publish>`.

``PMIx_Publish_nb``
-------------------

See :ref:`PMIx_Publish_nb(3) <man3-PMIx_Publish>`.

Publish-specific constants
--------------------------

The following constants are defined for use with the :ref:`PMIx_Publish(3)
<man3-PMIx_Publish>` APIs:

* ``PMIX_ERR_DUPLICATE_KEY`` (-53) |mdash| The provided key has already been
  published on the same data range.

Publish-specific attributes
---------------------------

The following attributes are defined for use with the :ref:`PMIx_Publish(3)
<man3-PMIx_Publish>` APIs:

* :pmix:attr:`PMIX_RANGE` (pmix_data_range_t) |mdash| Define constraints on the
  processes that can access the provided data. Only processes that meet the
  constraints are allowed to access it.

* :pmix:attr:`PMIX_PERSISTENCE` (pmix_persistence_t) |mdash| Declare how long
  the datastore shall retain the provided data. The datastore is to delete the
  data upon reaching the persistence criterion.

* :pmix:attr:`PMIX_ACCESS_PERMISSIONS` (pmix_data_array_t) |mdash| Define
  access permissions for the published data. The value shall contain an array
  of :ref:`pmix_info_t(5) <man5-pmix_info_t>` structs containing the specified
  permissions.

* :pmix:attr:`PMIX_ACCESS_USERIDS` (pmix_data_array_t) |mdash| Array of
  effective UIDs that are allowed to access the published data.

* :pmix:attr:`PMIX_ACCESS_GRPIDS` (pmix_data_array_t) |mdash| Array of
  effective GIDs that are allowed to access the published data.

Publish-Lookup Datatypes
------------------------

The following data types are defined for use with the :ref:`PMIx_Publish(3)
<man3-PMIx_Publish>` APIs.

Range of Published Data
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_data_range_t(5) <man5-pmix_data_range_t>`.

Data Persistence Structure
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`pmix_persistence_t(5) <man5-pmix_persistence_t>`.

``PMIx_Lookup``
---------------

See :ref:`PMIx_Lookup(3) <man3-PMIx_Lookup>`.

``PMIx_Lookup_nb``
------------------

See :ref:`PMIx_Lookup_nb(3) <man3-PMIx_Lookup>`.


.. _std-chap-pub-retrules:

Retrieval rules for published data
----------------------------------

The retrieval rules for published data primarily revolve around enforcing data
access permissions and range constraints. The datastore shall search its stored
information for each specified key according to the following precedence logic:

#. If the requester specified the range, then the search shall be constrained
   to data where the publishing process falls within the specified range.

#. If the key of the stored information does not match the specified key, then
   the search will continue.

#. If the requester's identifier does not fall within the range specified by
   the publisher, then the search will continue.

#. If the publisher specified access permissions, the effective UID and GID of
   the requester shall be checked against those permissions, with the datastore
   rejecting the match if the requester fails to meet the requirements.

#. If all of the above checks pass, then the value is added to the information
   that is to be returned.

The status returned by the datastore shall be set to:

* ``PMIX_SUCCESS`` All data was found and is included in the returned
  information.

* ``PMIX_ERR_NOT_FOUND`` None of the requested data could be found within a
  requester's range.

* ``PMIX_ERR_PARTIAL_SUCCESS`` Some of the requested data was found. Only found
  data will be included in the returned information. Note that the specific
  reason for a particular piece of missing information (e.g., lack of
  permissions) cannot be communicated back to the requester in this situation.

* a non-zero PMIx error constant indicating a reason for the request's failure.

In the case where data was found and range restrictions were met for each
specified key, but none of the matching data could be returned due to lack of
access permissions, the datastore must return the ``PMIX_ERR_NO_PERMISSIONS``
error.

.. admonition:: Advice to users

   Note that duplicate keys are allowed to exist on different ranges, and that
   ranges do overlap each other. Thus, if duplicate keys are published on
   overlapping ranges, it is possible for the datastore to successfully find
   multiple responses for a given key should publisher and requester specify
   sufficiently broad ranges. In this situation, the choice of resolving the
   duplication is left to the datastore implementation - e.g., it may return
   the first value found in its search, or the value corresponding to the most
   limited range of the found values, or it may choose to simply return an
   error.

   Users are advised to avoid this ambiguity by careful selection of key values
   and ranges - e.g., by creating range-specific keys where necessary.

``PMIx_Unpublish``
------------------

See :ref:`PMIx_Unpublish(3) <man3-PMIx_Unpublish>`.

``PMIx_Unpublish_nb``
---------------------

See :ref:`PMIx_Unpublish_nb(3) <man3-PMIx_Unpublish>`.
