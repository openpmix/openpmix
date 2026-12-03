.. _label-standard:

The PMIx Standard
=================

The *PMIx Standard* is the part of the PMIx API that the PMIx committee
has voted on. OpenPMIx is the reference implementation of PMIx, and
these documents describe what it does. Most of the API is in the
Standard, but new functions, attributes and behaviors go into the
library first, and are put to the committee once they have proved
themselves.

Every symbol in these documents |mdash| each function, data structure,
macro, constant and attribute |mdash| is therefore shown with two
facts: the OpenPMIx release that first contained it, and its status in
the Standard:

* **In the Standard since vX.Y** |mdash| voted in, and part of that
  version of the Standard and every later one. It may also be
  *deprecated by the Standard*.
* **Ready for vote** |mdash| an Architecture Decision Record (ADR)
  proposes adding it, and that ADR is on the agenda for the committee's
  next meeting.
* **Proposed** |mdash| an ADR proposes adding it, but is still being
  prepared.
* **Not in the Standard** |mdash| provided by the library, but not
  (yet) put to the committee.

The same status appears in the ``AVAILABILITY`` section of each man
page and against each attribute in
:ref:`pmix_attributes(5) <man5-pmix_attributes>`.


How the Standard changes
------------------------

Each proposed change to the Standard is an *Architecture Decision
Record* in ``docs/standard/adr/``: a short document giving the context
of the change, the decision proposed, and its consequences, together
with the list of symbols it adds to or deprecates in the Standard. One
ADR can cover a single attribute or a whole family of APIs. Changes to
the *behavior* of functions already in the Standard are ADRs too, even
when no symbol changes; the man page text that describes the new
behavior is marked with ``.. pmix:proposed::`` until the committee
accepts it.

An ADR moves through these states:

``proposed``
   Being written or discussed. Anyone can open one.

``ready-for-vote``
   Complete, and on the agenda for the next meeting of the committee.

``accepted``
   Voted in. The ADR records the Standard version it went into (for
   example ``:standard: 6.0``) and the date of the vote; its symbols
   are then shown as in the Standard.

``rejected``, ``withdrawn``, ``superseded``
   Closed without changing the Standard.

The committee's vote is recorded by the pull request that changes the
status of the ADRs it voted on. To prepare a meeting:

#. Review the :doc:`backlog <backlog>` |mdash| everything in the library
   that is not yet in the Standard or in any ADR.
#. Group related items into ADRs. ``docs/standard/new-adr.py`` drafts
   one, listing the backlog symbols that match a pattern or were added
   in a given release.
#. Mark each finished ADR ``ready-for-vote``. The :doc:`agenda <agenda>`
   lists them.

Everything the PMIx Standard contained up to v5.0, the last version
published as a separate LaTeX document, is recorded in
``docs/standard/baseline.txt``; everything since is an ADR.


The Standard as a document
--------------------------

The Standard can also be built on its own, as HTML or PDF, from these
same sources: only what is in the Standard is included, and everything
else |mdash| functions, attributes, man pages and pending text |mdash|
is left out.

.. code-block:: sh

   # the Standard as ratified
   shell$ sphinx-build -M html docs _build/standard -t standard
   shell$ sphinx-build -M latexpdf docs _build/standard -t standard

   # a draft: the Standard as it would be if everything that is ready
   # for vote were accepted
   shell$ sphinx-build -M html docs _build/draft -t standard_draft

A published version of the Standard is built from a git tag (for
example ``standard-v6.0``) made when the committee accepts it, so that
it does not change as the library moves on.


.. toctree::
   :maxdepth: 1

   proposal
   agenda
   backlog
   history
   adr/index
