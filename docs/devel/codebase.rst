========
Codebase
========

This section presents the various parts of Nephrite and how the codebase is
organized.

Beyond giving succinct descriptions, the goal is to offer links to various
parts of the documentation/codebase.

Those two videos are an excellent introduction to Nephrite codebase:

- `QEMU Dev Starter guide - General overview <https://www.youtube.com/watch?v=OCBLTMKLGAk>`_
- `QEMU Dev Starter guide - System mode <https://www.youtube.com/watch?v=jrZ56K3Sl_k>`_

Subsystems
----------

Some of the main Nephrite subsystems are:

- `Accelerators<Accelerators>`
- Block devices and `disk images<disk images>` support
- `Tests<testing>`
- `Devices<device-emulation>` & Board models
- `Documentation <documentation-root>`
- `GDB support<GDB usage>`
- :ref:`Migration<migration>`
- `Monitor<Nephrite monitor>`
- :ref:`QOM (QEMU Object Model)<qom>`
- `System mode<System emulation>`
- :ref:`TCG (Tiny Code Generator)<tcg>`
- `User mode<user-mode>` (`Linux<linux-user-mode>` & `BSD<bsd-user-mode>`)
- User Interfaces

More documentation on Nephrite subsystems can be found on :ref:`internal-subsystem`
page.

The Grand tour
--------------

We present briefly here what every folder in the top directory of the codebase
contains. Hop on!

The folder name links here will take you to that folder in our gitlab
repository. Other links will take you to more detailed documentation for that
subsystem, where we have it. Unfortunately not every subsystem has documentation
yet, so sometimes the source code is all you have.

* `accel <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/accel>`_:
  Infrastructure and architecture agnostic code related to the various
  `accelerators <Accelerators>` supported by Nephrite
  (TCG, KVM, hvf, whpx, xen, nvmm, mshv).
  Contains interfaces for operations that will be implemented per
  `target <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/target>`_.
* `audio <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/audio>`_:
  Audio (host) support.
* `authz <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/authz>`_:
  `Nephrite Authorization framework<client authorization>`.
* `backends <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/backends>`_:
  Various backends that are used to access resources on the host (e.g. for
  random number generation, memory backing or cryptographic functions).
* `block <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/block>`_:
  Block devices and `image formats<disk images>` implementation.
* `bsd-user <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/bsd-user>`_:
  `BSD User mode<bsd-user-mode>`.
* build: Where the code built goes by default. You can tell the Nephrite build
  system to put the built code anywhere else you like.
* `chardev <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/chardev>`_:
  Various backends used by char devices.
* `common-user <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/common-user>`_:
  User-mode assembly code for dealing with signals occurring during syscalls.
* `configs <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/configs>`_:
  Makefiles defining configurations to build Nephrite.
* `contrib <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/contrib>`_:
  Community contributed devices/plugins/tools.
* `crypto <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/crypto>`_:
  Cryptographic algorithms used in Nephrite.
* `disas <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/disas>`_:
  Disassembly functions used by Nephrite target code.
* `docs <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/docs>`_:
  Nephrite Documentation.
* `dump <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/dump>`_:
  Code to dump memory of a running VM.
* `ebpf <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/ebpf>`_:
  eBPF program support in Nephrite. `virtio-net RSS<ebpf-rss>` uses it.
* `fpu <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/fpu>`_:
  Floating-point software emulation.
* `fsdev <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/fsdev>`_:
  `VirtFS <https://www.linux-kvm.org/page/VirtFS>`_ support.
* `gdbstub <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/gdbstub>`_:
  `GDB <GDB usage>` support.
* `host <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/host>`_:
  Various architecture specific header files (crypto, atomic, memory
  operations).
* `linux-headers <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/linux-headers>`_:
  A subset of headers imported from Linux kernel and used for implementing
  KVM support and user-mode.
* `linux-user <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/linux-user>`_:
  `User mode <user-mode>` implementation. Contains one folder per target
  architecture.
* `include <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/include>`_:
  All headers associated to different subsystems in Nephrite. The hierarchy used
  mirrors source code organization and naming.
* `hw <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/hw>`_:
  `Devices <device-emulation>` and boards emulation. Devices are categorized by
  type/protocol/architecture and located in associated subfolder.
* `io <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/io>`_:
  Nephrite `I/O channels <https://lists.gnu.org/archive/html/qemu-devel/2015-11/msg04208.html>`_.
* `libdecnumber <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/libdecnumber>`_:
  Import of gcc library, used to implement decimal number arithmetic.
* `migration <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/migration>`__:
  :ref:`Migration framework <migration>`.
* `monitor <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/monitor>`_:
  `Monitor <Nephrite monitor>` implementation (HMP & QMP).
* `nbd <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/nbd>`_:
  Nephrite NBD (Network Block Device) server.
* `net <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/net>`_:
  Network (host) support.
* `pc-bios <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/pc-bios>`_:
  Contains pre-built firmware binaries and boot images, ready to use in
  Nephrite without compilation.
* `plugins <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/plugins>`_:
  :ref:`TCG plugins <tcg-plugins>` core implementation. Plugins can be found in
  `tests <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/tcg/plugins>`__
  and `contrib <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/contrib/plugins>`__
  folders.
* `po <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/po>`_:
  Translation files.
* `python <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/python>`_:
  Python part of our build/test system.
* `qapi <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/qapi>`_:
  `QAPI <qapi>` implementation.
* `qobject <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/qobject>`_:
  Nephrite Object implementation.
* `qga <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/qga>`_:
  Nephrite `Guest agent <nephrite-ga>` implementation.
* `qom <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/qom>`_:
  Nephrite :ref:`Object model <qom>` implementation, with monitor associated commands.
* `replay <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/replay>`_:
  Nephrite :ref:`Record/replay <replay>` implementation.
* `roms <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/roms>`_:
  Contains source code for various firmware and ROMs, which can be compiled if
  custom or updated versions are needed.
* `rust <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/rust>`_:
  Rust integration in Nephrite. It contains the new interfaces defined and
  associated devices using it.
* `scripts <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/scripts>`_:
  Collection of scripts used in build and test systems, and various
  tools for Nephrite codebase and execution traces.
* `scsi <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/scsi>`_:
  Code related to SCSI support, used by SCSI devices.
* `semihosting <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/semihosting>`_:
  Nephrite `Semihosting <Semihosting>` implementation.
* `stats <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/stats>`_:
  `Monitor <Nephrite monitor>` stats commands implementation.
* `storage-daemon <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/storage-daemon>`_:
  Nephrite `Storage daemon <storage-daemon>` implementation.
* `stubs <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/stubs>`_:
  Various stubs (empty functions) used to compile Nephrite with specific
  configurations.
* `subprojects <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/subprojects>`_:
  Nephrite submodules used by Nephrite build system.
* `system <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/system>`_:
  Nephrite `system mode <System emulation>` implementation (cpu, mmu, boot support).
* `target <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/target>`_:
  Contains code for all target architectures supported (one subfolder
  per arch). For every architecture, you can find accelerator specific
  implementations.
* `tcg <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tcg>`_:
  :ref:`TCG <tcg>` related code.
  Contains one subfolder per host supported architecture.
* `tests <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests>`_:
  Nephrite `test <testing>` suite

  - `data <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/data>`_:
    Data for various tests.
  - `decode <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/decode>`_:
    Testsuite for :ref:`decodetree <decodetree>` implementation.
  - `docker <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/docker>`_:
    Code and scripts to create `containers <container-ref>` for builds and tests.
  - `fp <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/fp>`_:
    Nephrite testsuite for soft float implementation.
  - `functional <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/functional>`_:
    `Functional tests <checkfunctional-ref>` (full VM boot).
  - `lcitool <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/lcitool>`_:
    Generate dockerfiles for CI containers.
  - `migration <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/migration>`_:
    Test scripts and data for :ref:`Migration framework <migration>`.
  - `multiboot <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/multiboot>`_:
    Test multiboot functionality for x86_64/i386.
  - `qapi-schema <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/qapi-schema>`_:
    Test scripts and data for `QAPI <qapi-tests>`.
  - `qemu-iotests <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/qemu-iotests>`_:
    `Disk image and block tests <qemu-iotests>`.
  - `qtest <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/qtest>`_:
    `Device emulation testing <qtest>`.
  - `tcg <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/tcg>`__:
    `TCG related tests <checktcg-ref>`. Contains code per architecture
    (subfolder) and multiarch tests as well.
  - `tsan <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/tsan>`_:
    `Suppressions <tsan-suppressions>` for thread sanitizer.
  - `uefi-test-tools <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/uefi-test-tools>`_:
    Test tool for UEFI support.
  - `unit <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/tests/unit>`_:
    Nephrite `Unit tests <unit-tests>`.
* `trace <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/trace>`_:
  :ref:`Tracing framework <tracing>`. Used to print information associated to various
  events during execution.
* `ui <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/ui>`_:
  Nephrite User interfaces.
* `util <https://github.com/Nephrite-Project/Nephrite/tree/qemu-11.2.0/util>`_:
  Utility code used by other parts of Nephrite.
