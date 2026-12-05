.. _std-chap-api-sets-groups:

Process Sets and Groups
=======================

PMIx supports two slightly related, but functionally different concepts known
as *process sets* and *process groups*. This chapter defines these two concepts
and describes how they are utilized, along with their corresponding APIs.


.. _std-chap-api-sets-groups-sets:

Process Sets
------------

A PMIx *Process Set* is a user-provided or host environment assigned label
associated with a given set of application processes. Processes can belong to
multiple process *sets* at a time. Users may define a PMIx process set at time
of application execution. For example, if using the command line parallel
launcher "prun", one could specify process sets as follows:

.. code-block:: text

   $ prun -n 4 --pset ocean myoceanapp : -n 3 --pset ice myiceapp

In this example, the processes in the first application will be labeled with a
:pmix:attr:`PMIX_PSET_NAMES` attribute with a value of *ocean* while those in
the second application will be labeled with an *ice* value. During the
execution, application processes could lookup the process set attribute for any
process using :ref:`PMIx_Get(3) <man3-PMIx_Get>`. Alternatively, other
executing applications could utilize the :ref:`PMIx_Query_info(3)
<man3-PMIx_Query_info>` APIs to obtain the number of declared process sets in
the system, a list of their names, and other information about them. In other
words, the *process set* identifier provides a label by which an application
can derive information about a process and its application - it does *not*,
however, confer any operational function.

Host environments can create or delete process sets at any time through the
:ref:`PMIx_server_define_process_set(3) <man3-PMIx_server_define_process_set>`
and :ref:`PMIx_server_delete_process_set(3)
<man3-PMIx_server_delete_process_set>` APIs. PMIx servers shall notify all
local clients of process set operations via the ``PMIX_PROCESS_SET_DEFINE`` or
``PMIX_PROCESS_SET_DELETE`` events.

Process *sets* differ from process *groups* in several key ways:

* Process *sets* have no implied relationship between their members - i.e., a
  process in a process set has no concept of a "pset rank" as it would in a
  process *group*.

* Process *set* identifiers are set by the host environment or by the user at
  time of application submission for execution - there are no PMIx APIs
  provided by which an application can define a process set or change a process
  *set* membership. In contrast, PMIx process *groups* can only be defined
  dynamically by the application.

* Process *sets* are immutable - members cannot be added or removed once the
  set has been defined. In contrast, PMIx process *groups* can dynamically
  change their membership using the appropriate APIs.

* Process *groups* can be used in calls to PMIx operations. Members of process
  *groups* that are involved in an operation are translated by their PMIx
  server into their *native* identifier prior to the operation being passed to
  the host environment. For example, an application can define a process group
  to consist of ranks 0 and 1 from the host-assigned namespace of *210456*,
  identified by the group id of *foo*. If the application subsequently calls
  the :ref:`PMIx_Fence(3) <man3-PMIx_Fence>` API with a process identifier of
  ``{foo, PMIX_RANK_WILDCARD}``, the PMIx server will replace that identifier
  with an array consisting of ``{210456, 0}`` and ``{210456, 1}`` - the
  host-assigned identifiers of the participating processes - prior to
  processing the request.

* Process *groups* can request that the host environment assign a unique
  ``size_t`` PGCID to the group at time of group construction. An MPI library
  may, for example, use the PGCID as the MPI communicator identifier for the
  group.

The two concepts do, however, overlap in that they both involve collections of
processes. Users desiring to create a process group based on a process set
could, for example, obtain the membership array of the process set and use that
as input to :ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>`, perhaps
including the process set name as the group identifier for clarity. Note that
no linkage between the set and group of the same name is implied nor maintained
- e.g., changes in process group membership can not be reflected in the process
set using the same identifier.

.. admonition:: Advice to host environments

   The host environment is responsible for ensuring:

   * consistent knowledge of process set membership across all involved PMIx
     servers; and

   * that process set names do not conflict with system-assigned namespaces
     within the scope of the set.

Process Set Constants
^^^^^^^^^^^^^^^^^^^^^

The PMIx server is required to send a notification to all local clients upon
creation or deletion of process sets. Client processes wishing to receive such
notifications must register for the corresponding event:

* ``PMIX_PROCESS_SET_DEFINE`` (-55) |mdash| The host environment has defined a
  new process set - the event will include the process set name
  (:pmix:attr:`PMIX_PSET_NAME`) and the membership
  (:pmix:attr:`PMIX_PSET_MEMBERS`).

* ``PMIX_PROCESS_SET_DELETE`` (-56) |mdash| The host environment has deleted a
  process set - the event will include the process set name
  (:pmix:attr:`PMIX_PSET_NAME`).

Process Set Attributes
^^^^^^^^^^^^^^^^^^^^^^

Several attributes are provided for querying the system regarding process sets
using the :ref:`PMIx_Query_info(3) <man3-PMIx_Query_info>` APIs.

* :pmix:attr:`PMIX_QUERY_NUM_PSETS` (size_t) |mdash| Return the number of
  process sets defined in the specified range (defaults to
  ``PMIX_RANGE_SESSION``).

* :pmix:attr:`PMIX_QUERY_PSET_NAMES` (pmix_data_array_t\*) |mdash| Return a
  :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` containing an array of
  strings of the process set names defined in the specified range (defaults to
  ``PMIX_RANGE_SESSION``).

* :pmix:attr:`PMIX_QUERY_PSET_MEMBERSHIP` (pmix_data_array_t\*) |mdash| Return
  an array of :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` containing the members
  of the specified process set.

The ``PMIX_PROCESS_SET_DEFINE`` event shall include the name of the newly
defined process set and its members:

* :pmix:attr:`PMIX_PSET_NAME` (char\*) |mdash| The name of the newly defined
  process set.

* :pmix:attr:`PMIX_PSET_MEMBERS` (pmix_data_array_t\*) |mdash| An array of
  :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` containing the members of the newly
  defined process set.

In addition, a process can request (via :ref:`PMIx_Get(3) <man3-PMIx_Get>`) the
process sets to which a given process (including itself) belongs:

* :pmix:attr:`PMIX_PSET_NAMES` (pmix_data_array_t\*) |mdash| Returns an array
  of ``char*`` string names of the process sets in which the given process is a
  member.


.. _std-chap-api-sets-groups-groups:

Process Groups
--------------

PMIx *Groups* are defined as a collection of processes desiring a common,
unique identifier for operational purposes such as passing events or
participating in PMIx fence operations. As with processes that assemble via
:ref:`PMIx_Connect(3) <man3-PMIx_Connect>`, each member of the group is
provided with both the job-level information of any other namespace represented
in the group, and the contact information for all group members.

However, members of PMIx Groups are *loosely coupled* as opposed to *tightly
connected* when constructed via :ref:`PMIx_Connect(3) <man3-PMIx_Connect>`.
Thus, *groups* differ from :ref:`PMIx_Connect(3) <man3-PMIx_Connect>`
assemblages in several key areas, as detailed in the following sections.

Relation to the host environment
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Calls to PMIx Group APIs are first processed within the local PMIx server. When
constructed, the server creates a tracker that associates the specified
processes with the user-provided group identifier, and assigns a new *group
rank* based on their relative position in the array of processes provided in
the call to :ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>`. Members
of the group can subsequently utilize the group identifier in PMIx function
calls to address the group’s members, using either ``PMIX_RANK_WILDCARD`` to
refer to all of them or the group-level rank of specific members. The PMIx
server will translate the specified processes into their RM-assigned
identifiers prior to passing the request up to its host. Thus, the host
environment has no visibility into the group’s existence or membership.

In contrast, calls to :ref:`PMIx_Connect(3) <man3-PMIx_Connect>` are relayed to
the host environment. This means that the host RM should treat the failure of
any process in the specified assemblage as a reportable event and take
appropriate action. However, the environment is not required to define a new
identifier for the connected assemblage or any of its member processes, nor
does it define a new rank for each process within that assemblage. In addition,
the PMIx server does not provide any tracking support for the assemblage. Thus,
the caller is responsible for addressing members of the connected assemblage
using their RM-provided identifiers.

.. admonition:: Advice to users

   User-provided group identifiers must be distinct from both other group
   identifiers within the system and namespaces provided by the RM so as to
   avoid collisions between group identifiers and RM-assigned namespaces. This
   can usually be accomplished through the use of an application-specific
   prefix – e.g., "myapp-foo"


.. _std-chap-api-sets-groups-construct:

Construction procedure
^^^^^^^^^^^^^^^^^^^^^^

:ref:`PMIx_Connect(3) <man3-PMIx_Connect>` calls require that every process
call the API before completing – i.e., it is modeled upon the bulk synchronous
traditional MPI connect/accept methodology. Thus, a given application thread
can only be involved in one connect/accept operation at a time, and is blocked
in that operation until all specified processes participate. In addition, there
is no provision for replacing processes in the assemblage due to failure to
participate, nor a mechanism by which a process might decline participation.

In contrast, PMIx Groups are designed to be more flexible in their construction
procedure by relaxing these constraints. For purposes of constructing PMIx
groups, PMIx defines two classes of group members:

* *leaders* have some global view of the group at time of construction. This
  might consist of knowing the number of leaders in the group, or knowing the
  process IDs of all group members. All leaders must, of course, know the group
  ID they are attempting to construct.

* *members* know only that they are to participate in a given group ID, but
  have incomplete or no knowledge of the full group. For example, a member may
  not know how many processes will be in the group or any of their process IDs.
  The only requirement for membership is that the process know the group ID to
  which they are to belong.

Within that context, PMIx supports three methods for constructing PMIx groups
(we will use the :ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>` as
an example, but the explanation applies equally to the non-blocking form of
that function):

* Collective method. The collective method is considered the more traditional
  form of the construct operation but requires all group members to know the
  process ID of all other members prior to calling the API. In essence, this
  method results in all participants serving as group *leaders*, with each
  participant providing the full group membership to
  :ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>`. The ordering of
  process IDs in the group construct call is not significant.

  Since all participants are equivalent in this method, PMIx provides an
  attribute (:pmix:attr:`PMIX_GROUP_LEADER`) by which one or more processes can
  declare themselves to be an overall *leader* of the collective operation.
  This identifies the process(es) that should be notified if any participant
  fails to participate within a specified timeout, or abnormally terminates
  prior to participating in the construct operation. If a participant declares
  itself as the collective leader, then it is the responsibility of that
  process (or collection of processes) to deal with the related events. In the
  absence of one or more collective leaders, the host environment will notify
  all participants of the failure to complete the construct operation by
  returning an error from the :ref:`PMIx_Group_construct(3)
  <man3-PMIx_Group_construct>` API. Once all participants have participated,
  any further failures will result in return of an error from the API without
  event notification of leaders.

* Bootstrap method. In contrast, the bootstrap method is a somewhat more
  dynamic form of the construct operation that assumes each leader only knows
  the number of group leaders, but does not know their process IDs. This is
  commonly the case when two or mote collections of processes wish to join
  together (e.g., in an MPI connect/accept operation), but only one process in
  each collection (commonly denoted in MPI as the *root* process) know of each
  other. In PMIx terminology, these processes are group *leaders*. As the
  leaders know of each other, they therefore know how many leaders are
  participating. In addition, each leader typically knows the process ID of all
  processes in its collection. It is therefore able to call the group construct
  operation specifying only their own process ID in the ``procs`` array, while
  including the :pmix:attr:`PMIX_GROUP_BOOTSTRAP` attribute specifying the
  number of leaders that will participate plus the
  :pmix:attr:`PMIX_GROUP_ADD_MEMBERS` attribute identifying the process IDs of
  the other processes in its collection.

  Processes listed as "add members" participate in the construction by calling
  :ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>` with a ``NULL``
  for the ``procs`` parameter. This indicates that they are not participating
  as a leader, but still wish to belong to the resulting group. The host
  environment is responsible for ensuring that all members (leaders and "add"
  members) have participated before declaring the construction complete.

  Note that specific processes can be included more than once as "add members"
  by a given leader (e.g., specifying a namespace with a ``PMIX_RANK_WILDCARD``
  and also specifying the process ID itself) or across multiple leaders. It is
  the responsibility of the host environment to resolve any overlap.

  Similar to the collective method, leaders in the bootstrap method can provide
  the :pmix:attr:`PMIX_GROUP_LEADER` attribute to request notification of
  participant failures, thereby allowing the application to deal with such
  events. In the absence of one or more collective leaders, the host
  environment will notify all participants of the failure to complete the
  construct operation by returning an error from the called API. Once all
  participants have participated, any further failures will result in return of
  an error from the API without event notification of leaders.

* Invite method. PMIx also supports dynamic definition of group membership
  based on an invite/join model. A process can asynchronously initiate
  construction of a group of any processes via the :ref:`PMIx_Group_invite(3)
  <man3-PMIx_Group_invite>` function call. Invitations are delivered via a PMIx
  event (using the ``PMIX_GROUP_INVITED`` event) to the invited processes which
  can then either accept or decline the invitation using the
  :ref:`PMIx_Group_join(3) <man3-PMIx_Group_join>` API. The initiating process
  tracks responses by registering for the events generated by the call to
  :ref:`PMIx_Group_join(3) <man3-PMIx_Group_join>`, timeouts, or process
  terminations, optionally replacing processes that decline the invitation,
  fail to respond in time, or terminate without responding.

Regardless of the chosen method, the final group membership is communicated to
each member of the new group upon completion of the construct operation.

Destruct procedure
^^^^^^^^^^^^^^^^^^

Analogous to the construct operation, PMIx provides two methods for destructing
the group:

* Collective method. This operation consists of each process calling
  :ref:`PMIx_Group_destruct(3) <man3-PMIx_Group_destruct>` or its non-blocking
  equivalent. In this method, the group is considered dissolved once all
  members have participated in the group destruct operation. This is akin to
  :ref:`PMIx_Disconnect(3) <man3-PMIx_Disconnect>` for the connect operation.

* Asynchronous method. Members of a PMIx Group may depart the group at any time
  via the :ref:`PMIx_Group_leave(3) <man3-PMIx_Group_leave>` API. Other members
  are notified of the departure via the ``PMIX_GROUP_LEFT`` event to
  distinguish such events from those reporting process termination. This leaves
  the remaining members free to continue group operations.

In contrast, processes that assemble via :ref:`PMIx_Connect(3)
<man3-PMIx_Connect>` must all depart the assemblage together – i.e., no member
can depart the assemblage while leaving the remaining members in it. Even the
non-blocking form of :ref:`PMIx_Disconnect(3) <man3-PMIx_Disconnect>` retains
this requirement in that members remain a part of the assemblage until all
members have called :ref:`PMIx_Disconnect_nb(3) <man3-PMIx_Disconnect>`

Note that applications supporting dynamic group behaviors such as asynchronous
departure take responsibility for ensuring global consistency in the group
definition prior to executing group collective operations - i.e., it is the
application's responsibility to either ensure that knowledge of the current
group membership is globally consistent across the participants, or to register
for appropriate events to deal with the lack of consistency during the
operation.

.. admonition:: Advice to users

   The reliance on PMIx events in the PMIx Group concept dictates that
   processes utilizing these APIs must register for the corresponding events.
   Failure to do so will likely lead to operational failures. Users are
   recommended to utilize the :pmix:attr:`PMIX_TIMEOUT` directive (or retain an
   internal timer) on calls to PMIx Group APIs (especially the blocking form of
   those functions) as processes that have not registered for required events
   will never respond.

Process Group Events
^^^^^^^^^^^^^^^^^^^^

Asynchronous process group operations rely heavily on PMIx events. The
following events have been defined for that purpose.

* ``PMIX_GROUP_INVITED`` (-159) |mdash| The process has been invited to join a
  PMIx Group - the identifier of the group and the ID's of other invited (or
  already joined) members will be included in the notification.

* ``PMIX_GROUP_LEFT`` (-160) |mdash| A process has asynchronously left a PMIx
  Group - the process identifier of the departing process will in included in
  the notification.

* ``PMIX_GROUP_MEMBER_FAILED`` (-170) |mdash| A member of a PMIx Group has
  abnormally terminated (i.e., without formally leaving the group prior to
  termination) - the process identifier of the failed process will be included
  in the notification.

* ``PMIX_GROUP_INVITE_ACCEPTED`` (-161) |mdash| A process has accepted an
  invitation to join a PMIx Group - the identifier of the group being joined
  will be included in the notification.

* ``PMIX_GROUP_INVITE_DECLINED`` (-162) |mdash| A process has declined an
  invitation to join a PMIx Group - the identifier of the declined group will
  be included in the notification.

* ``PMIX_GROUP_INVITE_FAILED`` (-163) |mdash| An invited process failed or
  terminated prior to responding to the invitation - the identifier of the
  failed process will be included in the notification.

* ``PMIX_GROUP_MEMBERSHIP_UPDATE`` (-164) |mdash| The membership of a PMIx
  group has changed - the identifiers of the revised membership will be
  included in the notification.

* ``PMIX_GROUP_CONSTRUCT_ABORT`` (-165) |mdash| Any participant in a PMIx group
  construct operation that returns ``PMIX_GROUP_CONSTRUCT_ABORT`` from the
  *leader failed* event handler will cause all participants to receive an event
  notifying them of that status. Similarly, the leader may elect to abort the
  procedure by either returning this error code from the handler assigned to
  the ``PMIX_GROUP_INVITE_ACCEPTED`` or ``PMIX_GROUP_INVITE_DECLINED`` codes,
  or by generating an event for the abort code. Abort events will be sent to
  all invited or existing members of the group.

* ``PMIX_GROUP_CONSTRUCT_COMPLETE`` (-166) |mdash| The group construct
  operation has completed - the final membership will be included in the
  notification.

* ``PMIX_GROUP_LEADER_FAILED`` (-168) |mdash| The current *leader* of a group
  including this process has abnormally terminated - the group identifier will
  be included in the notification.

* ``PMIX_GROUP_LEADER_SELECTED`` (-167) |mdash| One or more new *leaders* of a
  group including this process have been selected - the identifier(s) of the
  new leader(s) will be included in the notification.

* ``PMIX_GROUP_CONTEXT_ID_ASSIGNED`` (-169) (deprecated) |mdash| A new PGCID
  has been assigned by the host environment to a group that includes this
  process - the group identifier will be included in the notification.

Process Group Attributes
^^^^^^^^^^^^^^^^^^^^^^^^

Attributes for querying the system regarding process groups include:

* :pmix:attr:`PMIX_QUERY_NUM_GROUPS` (size_t) |mdash| Return the number of
  process groups defined in the specified range (defaults to session). OPTIONAL
  QUALIFERS: :pmix:attr:`PMIX_RANGE`.

* :pmix:attr:`PMIX_QUERY_GROUP_NAMES` (pmix_data_array_t\*) |mdash| Return a
  :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` containing an array of
  string names of the process groups defined in the specified range (defaults
  to session). OPTIONAL QUALIFERS: :pmix:attr:`PMIX_RANGE`.

* :pmix:attr:`PMIX_QUERY_GROUP_MEMBERSHIP` (pmix_data_array_t\*) |mdash| Return
  a :ref:`pmix_data_array_t(5) <man5-pmix_data_array_t>` of
  :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` containing the members of the
  specified process group. REQUIRED QUALIFIERS: :pmix:attr:`PMIX_GROUP_ID`.

The following attributes are used as directives in PMIx Group operations:

* :pmix:attr:`PMIX_GROUP_ID` (char\*) |mdash| User-provided group identifier -
  as the group identifier may be used in PMIx operations, the user is required
  to ensure that the provided ID is unique within the scope of the host
  environment (e.g., by including some user-specific or application-specific
  prefix or suffix to the string).

* :pmix:attr:`PMIX_GROUP_LEADER` (bool) |mdash| This process is a leader of the
  group.

* :pmix:attr:`PMIX_GROUP_OPTIONAL` (bool) |mdash| Participation is optional -
  do not return an error if any of the specified processes terminate without
  having joined. The default is ``false``.

* :pmix:attr:`PMIX_GROUP_NOTIFY_TERMINATION` (bool) |mdash| Notify remaining
  members when another member terminates without first leaving the group.

* :pmix:attr:`PMIX_GROUP_FT_COLLECTIVE` (bool) |mdash| Adjust internal tracking
  on-the-fly for terminated processes during a PMIx group collective operation.

* :pmix:attr:`PMIX_GROUP_MEMBERSHIP` (pmix_data_array_t\*) |mdash| Array
  :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` identifiers identifying the members
  of the specified group.

* :pmix:attr:`PMIX_GROUP_ASSIGN_CONTEXT_ID` (bool) |mdash| Requests that the RM
  assign a new context identifier to the newly created group. The identifier is
  an unsigned, ``size_t`` value that the RM guarantees to be unique across the
  range specified in the request. Thus, the value serves as a means of
  identifying the group within that range. If no range is specified, then the
  request defaults to ``PMIX_RANGE_SESSION``.

* :pmix:attr:`PMIX_GROUP_LOCAL_ONLY` (bool) |mdash| Group operation only
  involves local processes. PMIx implementations are *required* to
  automatically scan an array of group members for local vs remote processes -
  if only local processes are detected, the implementation need not execute a
  global collective for the operation unless a context ID has been requested
  from the host environment. This can result in significant time savings. This
  attribute can be used to optimize the operation by indicating whether or not
  only local processes are represented, thus allowing the implementation to
  bypass the scan.

* :pmix:attr:`PMIX_GROUP_LOCAL_CID` (size_t) |mdash| Local context ID for the
  participating process member of a group. Provided in the :ref:`pmix_info_t(5)
  <man5-pmix_info_t>` directives when the process calls construct. These values
  are to be returned to all participants with the collected data at completion
  of construct. Values can be retrieved via the :ref:`PMIx_Get(3)
  <man3-PMIx_Get>` API using the process ID of the process that posted the
  value.

* :pmix:attr:`PMIX_GROUP_BOOTSTRAP` (size_t) |mdash| Group construct call will
  not include all members as not all individual participants know the entire
  membership list. Leaders provide only their own process ID in the ``procs``
  parameter to the construct API, and are *required* to include the
  :pmix:attr:`PMIX_GROUP_BOOTSTRAP` attribute in their array of
  :ref:`pmix_info_t(5) <man5-pmix_info_t>` directives, with the value in that
  attribute set to equal the number of leaders in the group construct
  operation. They may also provide the :pmix:attr:`PMIX_GROUP_ADD_MEMBERS`
  attribute with an array of process IDs that are to belong to the final group
  - each of those processes will also call the group construct, but with a
  ``NULL`` process ID to indicate they are joining as "add members" and not
  leaders. Construction will complete once all leaders and "add members" have
  participated.

* :pmix:attr:`PMIX_GROUP_ADD_MEMBERS` (pmix_data_array_t\*) |mdash| Array of
  :ref:`pmix_proc_t(5) <man5-pmix_proc_t>` identifying procs that are not
  included in the membership specified in the ``procs`` array passed to the
  group construct call, but are to be included in the final group. See
  :pmix:attr:`PMIX_GROUP_BOOTSTRAP` or the :ref:`construction section
  <std-chap-api-sets-groups-construct>` for a full description of the
  associated operation. The order of the process IDs in the array is not
  significant.

The following attributes are used to return information at the conclusion of a
PMIx Group operation and/or in event notifications:

* :pmix:attr:`PMIX_GROUP_CONTEXT_ID` (size_t) |mdash| Context identifier
  assigned to the group by the host RM.

* :pmix:attr:`PMIX_GROUP_ENDPT_DATA` (pmix_byte_object_t) |mdash| Data
  collected during group construction to ensure communication between group
  members is supported upon completion of the operation.

* :pmix:attr:`PMIX_GROUP_JOB_INFO` (pmix_byte_object_t) |mdash| Job-level info
  for all group participants, returned at end of group construction

In addition, a process can request (via :ref:`PMIx_Get(3) <man3-PMIx_Get>`) the
process groups to which a given process (including itself) belongs:

* :pmix:attr:`PMIX_GROUP_NAMES` (pmix_data_array_t\*) |mdash| Returns an array
  of ``char*`` string names of the process groups in which the given process is
  a member.

``PMIx_Group_construct``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_construct(3) <man3-PMIx_Group_construct>`.

``PMIx_Group_construct_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_construct_nb(3) <man3-PMIx_Group_construct>`.

``PMIx_Group_destruct``
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_destruct(3) <man3-PMIx_Group_destruct>`.

``PMIx_Group_destruct_nb``
^^^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_destruct_nb(3) <man3-PMIx_Group_destruct>`.

``PMIx_Group_invite``
^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_invite(3) <man3-PMIx_Group_invite>`.

``PMIx_Group_invite_nb``
^^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_invite_nb(3) <man3-PMIx_Group_invite>`.

``PMIx_Group_join``
^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_join(3) <man3-PMIx_Group_join>`.

``PMIx_Group_join_nb``
^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_join_nb(3) <man3-PMIx_Group_join>`.

``PMIx_Group_leave``
^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_leave(3) <man3-PMIx_Group_leave>`.

``PMIx_Group_leave_nb``
^^^^^^^^^^^^^^^^^^^^^^^

See :ref:`PMIx_Group_leave_nb(3) <man3-PMIx_Group_leave>`.
