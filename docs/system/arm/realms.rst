.. _arm-realms:

Realms under TCG
================

Arm's Confidential Compute Architecture runs guests called Realms, whose memory
and registers the hypervisor cannot reach, on processors with the Realm
Management Extension and a Realm Management Monitor (RMM). With ``-accel tcg``,
Nephrite runs a Realm on any host, for work on operating systems and tools that
have to run in one. It emulates what the Realm meets: the processor's part, the
RMM with its Realm Services Interface, version 1.0, and the host, which behaves
as KVM with its user does (Realm Management Monitor specification, DEN0137
1.0-rel0).

.. warning::

   **Nothing is protected.** The Realm's memory and registers are plain data in
   Nephrite's process, and the keys that sign its attestation tokens come from
   a constant in its source that is the same everywhere. A token from here shows
   that software can obtain and check one, and says nothing about who can read
   the Realm.

Launching a Realm
-----------------

The ``virt`` machine runs one with the ``rme-guest`` object::

    nephrite-system-aarch64 \
        -accel tcg -cpu max -smp 4 -m 4G \
        -machine virt,confidential-guest-support=realm0 \
        -object rme-guest,id=realm0 \
        -kernel Image -append "console=ttyAMA0" \
        -device virtio-blk-pci,drive=disk0 ...

The object's ``measurement-algorithm``, ``sha512`` or ``sha256``, is that of the
Realm's measurements, and its ``personalization-value``, up to 64 bytes encoded
with base64, is in its attestation tokens.

The machine has a GICv3 or later, and neither EL2, EL3, MTE, SME, nor flash,
which could be no memory of the Realm's own: firmware has to be of the kind that
``-kernel`` loads.

What the Realm finds
--------------------

The most significant bit of an intermediate physical address, one more than
the machine's own addresses have, says whether it is an Unprotected one. Linux
prints none of these; ``-cpu max`` and the default memory map make it bit 40.

* Its RAM is its own, at Protected addresses, until it gives it up with
  RSI_IPA_STATE_SET. An access to it at the Unprotected address takes it away
  and destroys its contents, as with KVM; the Realm stops where it then relies
  on it.
* Protected addresses without RAM, devices' among them, raise Synchronous
  External Aborts, as do instruction fetches from Unprotected ones. Devices are
  at Unprotected addresses: Linux finds that out for all but ``earlycon``, whose
  address has to say so, such as ``earlycon=pl011,mmio32,0x10009000000``.
* Devices reach only the memory that the Realm shares, by either address. Their
  DMA to its own memory reads zeroes and writes nothing, with a message under
  ``-d guest_errors``. Virtio devices have ``iommu_platform=on`` by default
  there, by which they use the memory that is shared with them.
* ID_AA64PFR0_EL1 has the Realm Management Extension, by which edk2 tells that
  it may be in a Realm before it asks the RSI.
* PSCI and the RSI are there by SMC. HVC is undefined, and the host call has no
  hypercalls behind it.

The GDB stub and the monitor's commands that take virtual addresses see the
Realm's memory, as an aid that no real platform gives. A Realm can neither be
migrated nor saved. A reset makes a new one.

Checking an attestation token
-----------------------------

The Realm Initial Measurement goes over, in this order:

1. the Realm's parameters: whether it has SVE and the PMU, the width of its
   addresses, SVE's vector length, and the numbers of breakpoints, watchpoints,
   and PMU counters;
2. the state of all its RAM, in steps of 2 MiB, as KVM sets it;
3. each 4 KiB granule of what is loaded at reset, from the lowest address on:
   the boot stub, the kernel, the initrd, and the device tree, which
   ``-machine dtb-randomness=off`` keeps the same;
4. the boot vCPU's registers.

Tokens have the profiles ``tag:arm.com,2023:realm#1.0.0`` and
``tag:arm.com,2023:cca_platform#1.0.0``, and both signatures are ES384. The
Initial Attestation Key, which signs the platform token, is the number that
HMAC-SHA-384 makes of the text ``Initial Attestation Key`` with the key
``Nephrite's emulated CCA platform`` and a zero byte, modulo the order of P-384.
