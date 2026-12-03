.. This is the template for a new ADR.  docs/standard/new-adr.py copies
   it, or copy it by hand to NNNN-short-title.rst with the next free
   number.  It is not part of the built documentation.

ADR-NNNN: Short title of the decision
=====================================

.. pmix:adr:: NNNN
   :status: proposed
   :proposed: YYYY-MM-DD

   Adds:
      PMIx_Example
      PMIX_EXAMPLE_ATTRIBUTE
   Deprecates:
      PMIX_OLD_EXAMPLE

.. When the committee decides, change the status to accepted (adding
   ":standard: X.Y" and ":decided: YYYY-MM-DD"), rejected, withdrawn or
   superseded.  Drop the Adds: or Deprecates: list if there is nothing
   in it; an ADR that only changes behavior may have neither.

Context
-------

What problem this solves, and why it needs a decision now. What the
library already does, and since which release.

Decision
--------

What is added to, changed in, or deprecated from the Standard. Describe
behavior here only in outline: the man pages are the specification,
and text in them that this ADR changes is marked with
``.. pmix:proposed:: NNNN``.

Consequences
------------

What follows for implementers of the library, for host environments
and for applications. Compatibility with earlier versions of the
Standard.
