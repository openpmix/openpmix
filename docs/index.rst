OpenPMIx |opmix_ver|
====================

.. admonition:: Request for comment
   :class: important

   These documents include a proposal for maintaining the PMIx Standard
   as part of them, in place of the separate LaTeX document. See
   :ref:`label-standard-proposal` for what is proposed, a guided tour,
   and how to comment.

The charter of the PMIx community is to:

#. Develop an open source (non-copy-left licensed) and independent
   (i.e., not affiliated with any specific programming model code
   base) standalone library to support application interactions with
   Resource Managers (RMs).

#. Retain transparent compatibility with the existing PMI-1 and PMI-2
   definitions, and any future PMI releases.

#. Support the *Instant On* initiative for rapid startup of
   applications at exascale and beyond.

#. Work with the HPC community to define and implement new APIs that
   support evolving programming model requirements for application-RM
   interactions.

  .. note:: You will see ``OpenPMIx`` frequently referred to
            as just ``PMIx``: there are no other implementations of PMIx.
            The *PMIx Standard* is the part of the API described here that
            the PMIx committee has voted on, and each function and attribute
            is marked with its status in it |mdash| see
            :ref:`label-standard`.

PMIx is designed to be particularly easy for resource managers to
adopt, thus facilitating a rapid uptake into that community for
application portability. Both client and server libraries are
included, along with reference examples of client usage and
server-side integration.

PMIx targets support for the Linux operating system.  A reasonable
effort is made to support all major, modern Linux distributions;
however, validation is limited to the most recent 2-3 releases of
RedHat Enterprise Linux (RHEL), Fedora, CentOS, and SUSE Linux
Enterprise Server (SLES). Support for vendor-specific operating
systems is included as provided by the vendor.

Where to start
==============

New to this documentation? :ref:`label-where-to-start` points each
kind of reader - installers, system administrators, application and
tool developers, host environment developers, and PMIx developers - to
the pages written for them.

**Everyone who builds, runs, or hosts PMIx** should know
:ref:`label-settings-matrix`: which ``configure`` options, MCA
parameters, and host attributes a behavior needs, and what happens
when one of them is missing.

**System administrators** should read :ref:`label-sysadmin`: which
release to install, how PMIx and PRRTE releases pair up, and how to
control authentication.

**Developers of resource managers, launchers, and other host
environments** should read :ref:`label-host-env`. It sets out what
PMIx does to authenticate and authorize requests, and what it requires
the host to do.

Table of contents
=================

.. toctree::
   :maxdepth: 2
   :numbered:

   where-to-start
   settings-matrix
   transition-v7/index
   quickstart
   getting-help
   release-notes/index
   exceptions
   installing-pmix/index
   admin/index
   hosts/index
   concepts/index
   standard/index
   how-things-work/index
   release-notes
   history
   versions
   mca
   building-apps/index
   developers/index
   contributing
   todo
   review-notes
   code-of-conduct
   license
   security
   news/index
   man/index
