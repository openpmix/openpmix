.. _label-standard-proposal:

Request for comment: maintaining the PMIx Standard here
=======================================================

.. note::

   This page explains a *proposal*, and exists only while it is under
   discussion. It will be removed, or turned into ADR-0001, before
   anything is merged. Nothing here has been decided.

What we propose
---------------

Stop maintaining the PMIx Standard as a separate LaTeX document.
Instead, make the PMIx Standard *the part of the OpenPMIx documentation
that the PMIx committee has voted on*, and record that status next to
every function, data structure, constant and attribute. The committee
meets from time to time to vote on what has accumulated in the library
since it last met. When a self-contained Standard is needed, as HTML
or PDF, it is built from the same sources and contains only what the
committee has accepted.

The Standard is not abandoned. It is kept in the one place that is
actually maintained.


Why
---

* **There is one implementation.** OpenPMIx is the only implementation
  of PMIx, and none other is planned. Its man pages are updated with
  every change to the code. The LaTeX Standard has fallen behind them,
  for want of people to maintain both.
* **Two descriptions disagree.** Readers cannot tell whether the
  Standard or the library documentation is right. Where they differ,
  the library is what actually runs.
* **The committee still matters.** Being in the Standard means the
  community has reviewed and accepted something, and that it can be
  relied on. This proposal keeps that meaning and makes it visible.
  What changes is where the text lives, not who decides what is
  standard.


How it would work
-----------------

#. A new function or attribute is added to the library, with its man
   page, in an ordinary pull request. It is immediately documented, and
   shown as **not in the Standard**.
#. It appears in the :doc:`backlog <backlog>`, the list of everything
   in the library that the committee has not yet considered.
#. Someone groups related backlog items into an **Architecture
   Decision Record** (ADR): a short document giving the context, the
   decision proposed and its consequences, plus the list of symbols it
   adds to or deprecates in the Standard. ``docs/standard/new-adr.py``
   drafts one. A change of *behavior* with no new symbols is an ADR
   too. The affected man page text is marked as a proposed change until
   the committee votes.
#. When the ADR is complete it is marked **ready for vote**. Its
   symbols are then shown that way, and it appears on the
   :doc:`agenda <agenda>`.
#. The committee meets and votes. A pull request records the result by
   changing each ADR's status: for example, *accepted into the Standard
   v6.0*.
#. The symbols are now shown as **in the Standard since v6.0**, and
   are included in the next build of the standalone Standard. That
   version of the Standard is published from a git tag.

Everything in the published Standard v5.0 is recorded as already in
the Standard, with the version that introduced it.


A guided tour
-------------

Please don't try to review this pull request's diff. It touches
hundreds of files, almost all mechanically. Instead, look at the
result:

* **Status on every man page.** See the ``AVAILABILITY`` section of
  :ref:`PMIx_Get(3) <man3-PMIx_Get>` or
  :ref:`PMIx_Info_list_start(3) <man3-PMIx_Info_list_start>`. Each
  symbol shows the library release that introduced it and its status
  in the Standard.
* **Status on every attribute.** See
  :ref:`pmix_attributes(5) <man5-pmix_attributes>`, which is generated
  from the header files.
* **The Standard section.** :doc:`index` explains the process. The
  :doc:`agenda <agenda>`, :doc:`backlog <backlog>` and
  :doc:`history <history>` pages are generated.
* **Two real ADRs.** :pmix:adr:`0001` is this proposal in ADR form.
  :pmix:adr:`0002` puts to the committee the changes made to the LaTeX
  Standard after v5.0 was published. It is a real draft, not an
  example.
* **The standalone Standard.** It is built from these same sources:
  `HTML <../pmix-standard/index.html>`__ and
  `PDF <../pmix-standard/pmix-standard.pdf>`__. Compare, for example,
  the attribute list of ``PMIx_Spawn`` there with the one in the
  library documentation. On this preview there is also a `draft
  <../pmix-standard-draft/index.html>`__: the Standard as it would be
  if everything ready for vote were accepted.
* **The concepts chapters.** The explanatory chapters of the LaTeX
  Standard (terms, data sharing, events and so on) are in
  :ref:`label-concepts`. They were converted automatically and have
  not been edited yet: expect rough text. The definitions they used to
  contain now live in the man pages.


What is still rough
-------------------

* The converted concepts chapters need an editorial pass.
* The standalone Standard drops whole man pages and attribute list
  entries that are not in the Standard. Other prose that mentions
  them is kept, so it can still refer to things the Standard does not
  include.
* Part of what ADR-0002 covers may already have been read at
  committee meetings in 2023 and 2024. If so, it can be split out and
  recorded as accepted.


Questions for reviewers
-----------------------

#. Is "the committee-accepted subset of the OpenPMIx documentation"
   acceptable as the PMIx Standard?
#. Voting: do the committee's existing procedures (readings, quorum)
   carry over unchanged? Or is a single vote per ADR at a periodic
   meeting enough?
#. Is an ADR per proposal the right unit to vote on? Or should
   individual symbols be voted on separately?
#. Versions: should the next Standard be v6.0, and how often should a
   version be cut?
#. Where should the standalone Standard be published? Here, on
   pmix.org, as a PDF with each release, or all three?
#. Should the pmix-standard repository be archived, with a pointer
   here?


How to comment
--------------

Comment on the pull request, or on the announcement issue in the
pmix-standard repository. Both link here.
