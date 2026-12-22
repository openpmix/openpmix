.. _label-host-env:

Host Environments
=================

A *host environment* is the program that embeds the PMIx server
library: a resource manager, launcher, scheduler, or other daemon that
calls :ref:`PMIx_server_init(3) <man3-PMIx_server_init>` and supplies
the up-calls in
:ref:`pmix_server_module_t(5) <man5-pmix_server_module_t>`. PRRTE is
the reference host.

This section is for **developers of host environments**, who need to
know what the PMIx library does for them, and what it expects them to
do in return. System administrators will find what they need in
:ref:`label-sysadmin`.


The partnership in brief
------------------------

PMIx and its host share the work of every operation. The split is the
same throughout:

* **PMIx handles what it can decide locally.** It authenticates each
  connection, checks that a request is well formed, checks that a
  process taking part in a collective is a participant, applies the
  access rule to data it answers itself, and assembles the local part
  of every collective.
* **The host handles everything else.** It decides whether a client or
  tool may connect at all, and whether a requester may perform an
  operation the library passes up. It runs every collective across
  nodes. It launches, signals, monitors, and allocates. It supplies the
  information that PMIx serves to applications.

PMIx's checks are an **initial triage**: inexpensive checks made as
early as possible, so that obviously invalid requests never reach the
host. They are not a complete authorization system, and are not meant
to be. Authorization policy needs knowledge PMIx does not have - who
is allowed to do what, on which resources, under which site rules. That
knowledge lives in the host, so **the host is the final arbiter** of
every connection and of every operation passed up to it.

To make that possible, PMIx tells the host who is asking on every
up-call it makes for a client or tool, using the identity it
established when that process connected.

:ref:`label-security-architecture` walks through the whole sequence, from
a process reaching the server's socket to the check made on each request
it sends.


What the host passes at start-up
--------------------------------

What a server does - whether it serves tools, which role it plays, who
may reach its socket - is set by the attributes its host passes to
``PMIx_server_init``, and some behaviors need a build option or a site
setting as well. :ref:`label-host-env-starting` lists what to pass for
each goal, and :ref:`label-settings-matrix` what each combination does.


Pages in this section
---------------------

.. toctree::
   :maxdepth: 2

   starting
   partnership
   connections
   authorization
   access-control
   operations

