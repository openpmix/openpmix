ADR-0001: The OpenPMIx documentation becomes the PMIx Standard
==============================================================

.. pmix:adr:: 0001
   :status: proposed
   :proposed: 2026-12-03

Context
-------

Up to v5.0, the PMIx Standard was a LaTeX document maintained in its
own repository, separately from OpenPMIx. OpenPMIx is the only
implementation of PMIx, and the library's own documentation |mdash|
a man page for every function and data structure, kept up to date as
the code changes |mdash| has become the more accurate and complete
description of PMIx. The LaTeX document has fallen behind it: keeping
two descriptions of the same API in step is more work than the project
has people to do, and readers cannot tell which one to trust.

Decision
--------

The PMIx Standard is maintained as part of the OpenPMIx documentation,
and the LaTeX document is retired:

* The man pages are the specification of each function, data structure
  and attribute. The conceptual chapters of the LaTeX document become
  the :ref:`PMIx concepts and conventions <label-concepts>` section.
* What the committee has voted into the Standard is recorded alongside
  them: v5.0 and earlier in ``docs/standard/baseline.txt``, and every
  change since as an ADR. Each symbol is shown as in the Standard,
  ready for vote, proposed, or not in the Standard.
* The committee meets periodically to vote on the ADRs that are ready,
  recording each decision by changing the ADR's status.
* The Standard as a document is built from these sources on demand,
  as HTML or PDF, and published from a git tag for each version the
  committee accepts.
* The pmix-standard repository is archived, its README pointing here.

Consequences
------------

* There is one description of PMIx. A change to the library and the
  documentation of that change are one pull request; whether it is in
  the Standard is a separate, explicit decision, made later.
* The Standard can lag the library, by design: the backlog shows what
  the library provides that the committee has not yet considered.
* The Standard's text now describes what OpenPMIx does. Where the
  library and the v5.0 Standard differ, the difference has to be
  resolved by an ADR, either changing the Standard or fixing the
  library.
* Readers who want only the Standard get a document that contains only
  the Standard; readers of the library documentation see the status of
  everything they use.
