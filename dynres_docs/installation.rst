Installation
============

Installing with DynPkgs
-----------------------

`DynPkgs <https://gitlab.inria.fr/dynres/dyn-procs/dyn_procs_setup>`_ installs the DynRes
OpenPMIx, PRRTE and Open MPI together, e.g. with the core environment:

.. code-block:: console

   mpiuser@n1:~$ dynpkgs env_install dpp_core
   mpiuser@n1:~$ source /opt/hpc/build/dynpkgs/backend/install/dynpkgs/envs.sh dpp_core --load --export

or only this package: ``dynpkgs pkg_install openpmix``. The build runs in
``/opt/hpc/build/openpmix`` and installs to ``/opt/hpc/install/pmix``. ``--sanitize``
(package ``openpmix_asan``) builds with AddressSanitizer, ``--enable-debug`` adds
``--enable-debug``. ``--version=<tag>`` installs the commits of a published version
manifest.

Manual installation
-------------------

Build OpenPMIx, then PRRTE, then Open MPI, all from the DynRes repositories (branch
``main``), into one prefix or separate ones. Requirements: autotools, flex, a C
compiler (and Fortran for Open MPI), hwloc and libevent development packages, Python 3 with
Cython for the PMIx Python bindings.

.. code-block:: console

   $ git clone --recursive https://gitlab.inria.fr/dynres/dyn-procs/openpmix.git
   $ cd openpmix
   $ ./autogen.pl
   $ ./configure --prefix=$HOME/opt/pmix --enable-python-bindings \
         --disable-werror --with-hwloc=/usr --with-libevent=/usr
   $ make -j && make install

Then put ``$HOME/opt/pmix/bin`` on ``PATH`` and ``$HOME/opt/pmix/lib`` on
``LD_LIBRARY_PATH`` on every node.

``--enable-python-bindings`` builds ``pypmix``, which DynRM needs.
