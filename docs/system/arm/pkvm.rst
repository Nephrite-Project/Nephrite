.. _arm-pkvm:

Protected guests of pKVM under TCG
==================================

In protected mode, Linux's KVM for Arm keeps the memory of a protected guest
from the rest of the host's kernel and from the program that runs the guest.
With ``-accel tcg``, Nephrite runs such a guest on any host, for work on
operating systems and firmware that have to run in one. It emulates what the
guest meets as Linux 7.3 has it: the hypercalls by which it shares memory, and
the processor as pKVM's hypervisor restricts it.

.. warning::

   **Nothing is protected.** The guest's memory and registers are plain data in
   Nephrite's process. A protected guest has no attestation of its own.

The ``virt`` machine runs one with the ``pkvm-guest`` object::

    nephrite-system-aarch64 \
        -accel tcg -cpu max -smp 4 -m 4G \
        -machine virt,confidential-guest-support=pkvm0 \
        -object pkvm-guest,id=pkvm0 \
        -kernel Image -append "console=ttyAMA0" \
        -device virtio-blk-pci,drive=disk0,iommu_platform=on ...

A Linux guest needs ``CONFIG_ARM_PKVM_GUEST``.

What the guest finds:

* The hypercalls of KVM by HVC, with functions 2 to 4: the size of the units
  that memory is shared in, 4 KiB, and those to share one and to take it back.
  What the unit holds stays there. PSCI is there by HVC too.
* Devices reach only the memory that the guest shares. Their DMA to other
  memory reads zeroes and writes nothing, with a message under
  ``-d guest_errors``, where KVM would stop or kill the program that runs the
  guest. The device tree has a pool that the devices' DMA goes through
  (``restricted-dma-pool``), as crosvm's has, which Linux uses for virtio
  devices with ``iommu_platform=on``. A guest that boots by ACPI has none, and
  needs ``swiotlb=force``.
* The processor has neither AArch32, a PMU, SME, SVE2, MTE, nor the other
  features that pKVM does not know, and addresses of 40 bits at most. The debug
  registers read as zero, and writes to them do nothing, so the guest has
  neither hardware breakpoints nor single-stepping.

The machine has neither EL2, EL3, nor MTE, and a GICv3 unless it is told
otherwise. Its flash is read-only memory, which protected guests cannot have,
so firmware has to be of the kind that ``-kernel`` loads. Android's firmware for
protected guests is not part of Linux, and not emulated.

The GDB stub and the monitor's commands that take virtual addresses see the
guest's memory, as an aid that no real machine gives. A protected guest can
neither be migrated nor saved. A reset clears its memory and starts it anew.
