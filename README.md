# Time-X EuroHPC project: Dynamic PMIx Extensions (based on OpenPMIx)

This repository is based on an [openpmix](https://github.com/openpmix/openpmix) fork and provides extensions to support Dynamic Resource Management based on the *Dynamic Processes with PSets* design principles.

Documentation of the DynRes extensions (installation with DynPkgs or by hand, interface, usage example, tests run by CI): [`dynres_docs/`](dynres_docs/index.rst). It is a separate Sphinx project with its own Read the Docs config, `dynres_docs/.readthedocs.yaml` (set it as the config file path of the Read the Docs project); the upstream documentation stays in `docs/`.


This openpmix version supports the [Time-X Dynamic MPI Interface](https://gitlab.inria.fr/dynres/dyn-procs/ompi) 

This project is in no way affiliated with the official openpmix project. It is distributed under the original license (see LINCENSE file).


## Installation
 
To setup the dynamic PMIx Extensions with the [Time-X Dynmic MPI Interface](https://gitlab.inria.fr/dynres/dyn-procs/ompi) and the [Time-X Dynamic Runtime Environment](https://gitlab.inria.fr/dynres/dyn-procs/prrte) it is strongly recommended to use the descriptions and setup scripts provided in the following repo:

https://gitlab.inria.fr/dynres/dyn-procs/dyn_procs_setup 
 
For a manual setup, run the following commands:

Generate the configure scripts:
`./autogen.pl`

Run the configure script:
`./configure --prefix=/path/for/pmix/install --enable-python-bindings --disable-werror`

Run make:
`make -j all install`

Also see the HACKING.md file for more information on building and installing PMIx.

## DPP Extensions for PMIx
The PMIx Interface has been extended with additional attributes to support dynamic resource management:

### PMIx_Query_info
The following attributes were added to support queries of PSet and PSetOp related information:

* `PMIX_QUERY_PSET_NAMES`           `(char*)` returns a comma-delimited list of the names of the PSets defined in the specified range (defaults to session) 
                                                SUPPORTED QUALIFIERS: PMIX_RANGE whose info is being requested
* `PMIX_QUERY_PSET_MEMBERSHIP`      `(pmix_data_array_t*)` Return an array of pmix_proc_t containing the members of the specified process set.
* `PMIX_QUERY_LAUNCH_PSET`          `(char*)` return the name of the PSet the specified process was launched in
* `PMIX_QUERY_PSET_SOURCE_OP`       `(pmix_alloc_directive_t)` returns the type of the PSet operation the specified Pset was created by
* `PMIX_QUERY_PSETOP_TYPE`          `(pmix_alloc_directive_t)` returns the type of the PSet operation
* `PMIX_QUERY_PSETOP_INPUT`         `(pmix_data_array_t*)` returns the names of the input psets of the operation
* `PMIX_QUERY_PSETOP_OUTPUT`        `(pmix_data_array_t*)` returns the names of the output psets of the operation

Qualifier:
* `PMIX_PSET_NAME`        `(char*)` Name of the PSet the query applies to

**Example:**
An example of using the PMIx_Query_info API is given in ` examples/alloc.c`

### PMIx_Allocation_request
Allocation directives:
* `PMIX_ALLOC_SETOP`                    (`pmix_alloc_directive_t`) Request resources in the form of set operations
Allocation attributes:
* `PMIX_PSETOP_ID`                      (`char*`) String ID of a PSetOp
* `PMIX_PSETOP_TYPE`                    (`pmix_alloc_directive_t`) The type of a Pset operation
* `PMIX_PSETOP_INPUT`                   (`char*`) Comma-seperated string of names of the input process sets.
* `PMIX_PSETOP_OUTPUT`                  (`char*`) Comma-seperated string of names of the output process sets.
* `PMIX_PSETOP_COL`                     (`pmix_data_array_t*`) An array of pmix_info_t containing optimization information. Valid key-vals are documented [here](https://gitlab.inria.fr/dynres/applications/dyn_psets#optimization-information)
    


PSetOp directives (`pmix_alloc_directive_t`):
* `PMIX_PSETOP_NULL`               Invalid PSet operation
* `PMIX_PSETOP_ADD`                Processes are added input0 -> output0, where output0 contains the added processes
* `PMIX_PSETOP_SUB`                Processes are removed input0 -> output0, where output0 is the empty PSet
* `PMIX_PSETOP_REPLACE`            Processes are added and/or removed input0 ->  [output0, output1, output2], output0 = Procs to remove, output1 = Procs to add, output2 = input0 \ ouput0 ∪ ouput1 
* `PMIX_PSETOP_GROW`               Grow number of processes of PSet, input0 ->  [output0, output1] -> output0 = Procs to add, output1 = input0 ∪ ouput0   
* `PMIX_PSETOP_SHRINK`             Shrink number of processes of PSet, input0 ->  [output0, output1] -> output0 = Procs to remove, output1 = input0 \ ouput0  
* `PMIX_PSETOP_UNION`              Create the union of PSets, output0 = input0 ∪ inpu1 ∪ ... inputN
* `PMIX_PSETOP_DIFFERENCE`         Create the difference of PSets, output0 = input0 \ inpu1 \ ... inputN
* `PMIX_PSETOP_INTERSECTION`       Create the intersection of PSets, output0 = input0 ∩ inpu1 ∩ ... inputN
* `PMIX_PSETOP_DEFINE`             Defines PSet with given processes
* `PMIX_PSETOP_SPLIT`              Splits input PSet in disjoint sub PSets
* `PMIX_PSETOP_CANCEL`             Cancels not yet announced PSetOps specified for these input sets
* `PMIX_PSETOP_UPDATE`             Updates the COL of an existing PSetOp

**Example:**
An example of using the PMIx_Allocation_request API is given in ` examples/alloc.c` 

### PMIx_Notify_event
* `PMIX_EVENT_PSETOP_FINALIZED` 
Attributes:
* `PMIX_PSET_NAME`        `(char*)` Name of the input PSet of the PSetOp the finaliization applies to
**Example:**
An example of using the PMIx_Notify_event API is given in ` examples/pmix_client.c` 


## Copyright
This repository is based on a fork of the openpmix repository. For copyright information see the README and README_original.md files. 
