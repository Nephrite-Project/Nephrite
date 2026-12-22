.. _confidential-tcg:

SEV guests and TDs under TCG
============================

With ``-accel tcg``, Nephrite runs AMD SEV, SEV-ES, and SEV-SNP guests and
Intel TDX's Trust Domains (TDs) on any Linux host, whatever its processor and
kernel support, for work on firmware, operating systems, and tools that have to
run in such guests. It emulates all that the guest meets: the processor, the
firmware (that of AMD's Secure Processor, or the TDX module), and the
hypervisor, which behaves as Linux's KVM does.

.. warning::

   **Nothing is protected.** The guest's memory and registers are plain data
   in Nephrite's process, and every key comes from a constant in its source
   that is the same everywhere. A report, a certificate, or a quote from here
   shows that software can obtain and check one, and says nothing about who
   can read the guest.

Launching a guest
-----------------

The objects and their properties are those that KVM has, which
:doc:`amd-memory-encryption` and :doc:`tdx` describe. ``cbitpos`` is up to the
command line, 51 being where Zen 3 and later have the C-bit.

SEV, and with ``policy=0x5``, SEV-ES:

.. parsed-literal::

    |qemu_system_x86| \\
        -accel tcg -cpu EPYC-Milan \\
        -machine q35,confidential-guest-support=sev0 \\
        -object sev-guest,id=sev0,cbitpos=51,reduced-phys-bits=1,policy=0x1 \\
        -drive if=pflash,format=raw,unit=0,readonly=on,file=OVMF_CODE.fd \\
        -drive if=pflash,format=raw,unit=1,file=OVMF_VARS.fd

SEV-SNP:

.. parsed-literal::

    |qemu_system_x86| \\
        -accel tcg -cpu EPYC-Milan \\
        -machine q35,confidential-guest-support=snp0 \\
        -object sev-snp-guest,id=snp0,cbitpos=51,reduced-phys-bits=1 \\
        -bios OVMF.fd

A TD, whose processor has to be an Intel one:

.. parsed-literal::

    |qemu_system_x86| \\
        -accel tcg -cpu SapphireRapids \\
        -machine q35,confidential-guest-support=tdx0 \\
        -object tdx-guest,id=tdx0 \\
        -vga none -bios OVMF.fd

As on the real platforms, devices that use DMA have to go by the guest's shared
memory: virtio devices need ``iommu_platform=on,disable-legacy=on``.

What the guest finds
--------------------

SEV
    Accesses with the C-bit and without it see two views of a page, one the
    other's ciphertext: AES-128 with a tweak by address, under a key made at
    each launch. Instruction fetches, page table walks, and all accesses
    without PAE paging are private. Devices reach what DRAM would hold.

SEV-ES
    Its instructions and accesses that the hypervisor would have to emulate
    raise #VC. The hypervisor answers VMGEXIT by protocol version 2 of the
    Guest-Hypervisor Communication Block, through the MSR and the page, holds
    APs for their reset, and starts them from the VMSA they were launched
    with. The DebugSwap feature can be set.

SEV-SNP
    Pages are private or shared, and private ones are used only once validated.
    PVALIDATE, RMPADJUST, and RMPQUERY, with permissions by VMPL; page state
    changes; AP creation from VMSAs that the guest makes; and #VC for private
    pages that are not validated. The secrets page, the CPUID page, and guest
    messages to the firmware: attestation reports (version 5), derived keys,
    the CPUID check, and the TSC's parameters, with Secure TSC (``secure-tsc``,
    ``tsc-frequency``). The extended guest request comes with an empty
    certificate table.
    An IGVM file (``igvm-cfg``) can have the firmware, its pages, and the vCPUs'
    registers, as with KVM.

TDX
    TDCALL with the leaves that the TDX module 1.5 has for a TD without service
    TDs and nested VMs, #VE for what the module does not do itself, and
    TDG.VP.VMCALL by the Guest-Host Communication Interface 1.5. Memory has to
    be accepted; TDREPORT, MRTD, and the RTMRs are as the module makes them; the
    local APIC is in x2APIC mode only; and the TSC runs at a multiple of 25 MHz,
    which ``-cpu ...,tsc-frequency=`` can choose.

An access to a private page as a shared one, or the other way around, converts
the page as KVM has Nephrite do, and what was in it is lost. Shared memory that
devices reach, the monitor's physical memory commands, and dumps never show
private memory: SEV's reads as ciphertext, and SEV-SNP's and a TD's as zeroes,
with a message under ``-d guest_errors``, as for a device's DMA to it. The
exception is the GDB stub and the monitor's commands that take virtual
addresses, which see what the guest sees, as an aid that no real platform gives.

SMM, nested virtualization, MONITOR and MWAIT, migration, and snapshots are
absent, as on the real platforms. A reset launches the guest anew.

Checking what the firmware signs
--------------------------------

The guest owner's side can be tested against ``query-sev-capabilities``,
``query-sev-launch-measure``, ``sev-inject-launch-secret``, and
``query-sev-attestation-report``, which work as with KVM. The certificate chain
ends at the emulated chip's endorsement key (CEK), which no AMD key signs.

The keys that sign SEV-SNP's attestation reports (VCEK) and TDREPORTs are
constants too. ``scripts/snp-emulated-vcek.py`` prints the VCEK's public key.

A TD's quote needs a Quote Generation Service, and Intel's cannot make one of
an emulated TDREPORT. ``scripts/tdx-emulated-qgs.py`` stands in for it:

.. parsed-literal::

    scripts/tdx-emulated-qgs.py /tmp/qgs.sock &
    scripts/tdx-emulated-qgs.py --print-root > root.pem
    |qemu_system_x86| ... \\
        -object '{"qom-type":"tdx-guest","id":"tdx0",
                  "quote-generation-socket":{"type":"unix",
                                             "path":"/tmp/qgs.sock"}}'

What is not emulated
--------------------

* SEV and SEV-ES: the firmware's commands for migration, debugging, and the
  owner's platform certificates, which Nephrite does not use with KVM either.
* SEV-SNP: Restricted and Alternate Injection, vTOM, VMSA register protection,
  Secure AVIC, and guests at several VMPLs that ask the hypervisor to run
  another one, as Linux 7.3's KVM has none of them.
* TDX: partitioning into L2 VMs, service TDs and migration, off-TD debugging,
  and TDX Connect.
