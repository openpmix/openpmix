DynRes OpenPMIx
===============

The DynRes fork of `OpenPMIx <https://openpmix.github.io>`_ with the PMIx side of
*Dynamic Processes with PSets* (DPP): process sets (PSets) and set operations on them
(grow, shrink, replace, split, …), queries of pending and executed operations, PSet data
exchange and PSet monitoring. Open MPI's dynamic MPI Sessions API and the resource manager
DynRM build on these extensions; PRRTE executes the operations.

For OpenPMIx itself see the upstream documentation in ``docs/``.

**Source code:** `dynres/dyn-procs/openpmix <https://gitlab.inria.fr/dynres/dyn-procs/openpmix>`_

.. toctree::
   :maxdepth: 2
   :caption: Contents:

   installation
   interface
   usage
   testing
