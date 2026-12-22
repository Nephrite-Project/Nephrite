Protected Virtualization on s390x
=================================

The memory and most of the registers of Protected Virtual Machines
(PVMs) are encrypted or inaccessible to the hypervisor, effectively
prohibiting VM introspection when the VM is running. At rest, PVMs are
encrypted and can only be decrypted by the firmware, represented by an
entity called Ultravisor, of specific IBM Z machines.


Prerequisites
-------------

To run PVMs, a machine with the Protected Virtualization feature, as
indicated by the Ultravisor Call facility (stfle bit 158), is
required. The Ultravisor needs to be initialized at boot by setting
``prot_virt=1`` on the host's kernel command line.

Running PVMs requires using the KVM hypervisor. TCG runs them as well, on any
host and without protection, as `Under TCG`_ describes.

If those requirements are met, the capability ``KVM_CAP_S390_PROTECTED``
will indicate that KVM can support PVMs on that LPAR.


Running a Protected Virtual Machine
-----------------------------------

To run a PVM you will need to select a CPU model which includes the
``Unpack facility`` (stfle bit 161 represented by the feature
``unpack``/``S390_FEAT_UNPACK``), and add these options to the command line::

    -object s390-pv-guest,id=pv0 \
    -machine confidential-guest-support=pv0

Adding these options will:

* Ensure the ``unpack`` facility is available
* Enable the IOMMU by default for all I/O devices
* Initialize the PV mechanism

Passthrough (vfio) devices are currently not supported.

Host huge page backings are not supported. However guests can use huge
pages as indicated by its facilities.


Boot Process
------------

A secure guest image can either be loaded from disk or supplied on the
Nephrite command line. Booting from disk is done by the unmodified
s390-ccw BIOS. I.e., the bootmap is interpreted, multiple components
are read into memory and control is transferred to one of the
components (zipl stage3). Stage3 does some fixups and then transfers
control to some program residing in guest memory, which is normally
the OS kernel. The secure image has another component prepended
(stage3a) that uses the new diag308 subcodes 8 and 10 to trigger the
transition into secure mode.

Booting from the image supplied on the Nephrite command line requires that
the file passed via -kernel has the same memory layout as would result
from the disk boot. This memory layout includes the encrypted
components (kernel, initrd, cmdline), the stage3a loader and
metadata. In case this boot method is used, the command line
options -initrd and -cmdline are ineffective. The preparation of a PVM
image is done via the ``genprotimg`` tool from the s390-tools
collection.


PV property
-----------

The s390x-ccw machine exposes the read-only runtime "pv"
property. This property is true if a guest successfully made the
transition into PV mode as reported by KVM and hasn't yet exited PV
mode via a reboot. This does not replace PV attestation which is the
only authoritative way to get a definitive answer if a guest is truly
protected.


Under TCG
---------

With ``-accel tcg``, Nephrite emulates the Ultravisor too, for work on
operating systems and tools that have to run in a PVM. The CPU model ``max``
has the ``unpack`` facility, and the options are the same as with KVM::

    nephrite-system-s390x \
        -accel tcg -cpu max -smp 2 -m 2G \
        -object s390-pv-guest,id=pv0 \
        -machine s390-ccw-virtio,confidential-guest-support=pv0 \
        -kernel secure-image \
        -device virtio-blk-ccw,drive=disk0 ...

.. warning::

   **Nothing is protected.** The guest's memory and registers are plain data in
   Nephrite's process, and the host key comes from a constant in its source that
   is the same everywhere. An image that runs here, and an attestation from
   here, show that software can make and check them, and say nothing about who
   can read the guest.

``scripts/s390x-emulated-hkd.py`` writes the host key document that images and
requests are encrypted for. No certificate authority signed it, so the tools
need to be told not to verify it::

    s390x-emulated-hkd.py host-key-document.crt
    genprotimg --no-verify -k host-key-document.crt \
        -i bzImage -r initrd -p parmfile -o secure-image

A PVM finds what it would on an IBM Z machine:

* The image is decrypted and verified page by page, and the guest starts with
  the PSW of its header. All other memory is zero. An image that is damaged, or
  encrypted for another machine, does not start, and DIAGNOSE 308 says so.
* The Ultravisor-call facility is there instead of the unpack facility, and what
  protected guests do not have is not indicated.
* Its pages are its own until it shares them. What reads them from outside,
  devices as well as the monitor's ``pmemsave``, gets them encrypted. The
  Ultravisor does not take back a page that was written from outside: the
  guest stops with an error where it next accesses it, where KVM would kill it.
  ``-d guest_errors`` reports both kinds of accesses. The GDB stub and the monitor's
  commands that take virtual addresses see the guest's memory, as an aid that no
  real machine gives.
* The Ultravisor calls are those to query it, to share and unshare pages, to
  retrieve attestations with all additional data but the firmware's state, and
  to add, list, lock, and retrieve secrets: plain texts, AES keys as protected
  ones, and secrets for association, which nothing uses here.
* A protected guest cannot be dumped, migrated, or saved. Resets leave the
  protected mode, and starting the image again enters it anew.
