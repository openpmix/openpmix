Process Sets
============

A PMIx *process set* is a label associated with a fixed collection of
application processes. It is assigned by the host environment, by the user at
time of application submission, or by a process at run time (see
`Defining and Deleting a Process Set`_). Unlike a process *group*, a set
is immutable and confers no operational function — it is purely a label by which an
application can derive information about a process and its application (see
the :doc:`overview` for the full comparison). This page describes the
attributes used to query and report process sets.


Defining and Deleting a Process Set
-----------------------------------

A process can ask the host environment to define or delete a process set by
calling :ref:`PMIx_Job_control(3) <man3-PMIx_Job_control>` with one of these
attributes:

* ``PMIX_JOB_CTRL_DEFINE_PSET``
  * String: ``pmix.jctrl.defpset``
  * Type: char*
  * Description: Define a process set with the given name. The targets of the request are its members.

* ``PMIX_JOB_CTRL_DELETE_PSET``
  * String: ``pmix.jctrl.delpset``
  * Type: char*
  * Description: Delete the process set with the given name. Any targets are ignored, and the members are not affected.

The host decides whether to support and grant each request. For example, it may
refuse a name that is in use, or refuse a process that may not access the jobs
of the members. The :ref:`pctrl(1) <man1-pctrl>` tool makes the same requests
from the command line, with its ``--pset`` and ``--delete-pset`` options.

The members of a set cannot be changed while it is defined. To give a set
different members, delete it and then define it again:

.. code:: c

   pmix_info_t dir;

   PMIX_INFO_LOAD(&dir, PMIX_JOB_CTRL_DELETE_PSET, "ocean", PMIX_STRING);
   rc = PMIx_Job_control(NULL, 0, &dir, 1, NULL, NULL);
   PMIX_INFO_DESTRUCT(&dir);
   if (PMIX_SUCCESS == rc) {
       PMIX_INFO_LOAD(&dir, PMIX_JOB_CTRL_DEFINE_PSET, "ocean", PMIX_STRING);
       rc = PMIx_Job_control(members, nmembers, &dir, 1, NULL, NULL);
       PMIX_INFO_DESTRUCT(&dir);
   }

Each call returns once the host has finished the operation. The name is free
between the two calls, so another process may define a set with it first. A host
that requires unique names then refuses the second call with
``PMIX_ERR_EXISTS``.


Process Set Attributes
----------------------

Several attributes are provided for querying the system regarding process sets using the
PMIx_Query_info API. These include the following:

* ``PMIX_QUERY_NUM_PSETS``
  * String: ``pmix.qry.psetnum``
  * Type: size_t
  * Description: Return the number of process sets defined in the specified range (defaults to ``PMIX_RANGE_SESSION``).

* ``PMIX_QUERY_PSET_NAMES``
  * String: ``pmix.qry.psets``
  * Type: char*
  * Description: Return a comma-delimited list of the names of the process sets defined in the specified range (defaults to ``PMIX_RANGE_SESSION``).

* ``PMIX_QUERY_PSET_MEMBERSHIP``
  * String: ``pmix.qry.pmems``
  * Type: pmix_data_array_t*
  * Description: Return an array of ``pmix_proc_t`` containing the members of the specified process set.

In addition, the ``PMIX_PROCESS_SET_DEFINE`` event shall include the name of the newly defined
process set and its members using the following attributes:

* ``PMIX_PSET_NAME``
  * String: ``pmix.pset.nm``
  * Type: char*
  * Description: The name of the newly defined process set.

* ``PMIX_PSET_MEMBERS``
  * String: ``pmix.pset.mems``
  * Type: pmix_data_array_t*
  * Description: An array of ``pmix_proc_t`` containing the members of the newly defined process set.

The ``PMIX_PROCESS_SET_DELETE`` event includes the name of the deleted process
set in the ``PMIX_PSET_NAME`` attribute.

Finally, a process can request (via ``PMIx_Get``) the process sets to which a given process (including itself)
belongs using the following attribute:

* ``PMIX_PSET_NAMES``
  * String: ``pmix.pset.nms``
  * Type: char*
  * Description: Returns a comma-delimited list of the names of the process sets in which the given process is a member.

