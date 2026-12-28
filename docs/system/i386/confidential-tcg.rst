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
memory. Virtio devices do so with ``iommu_platform=on,disable-legacy=on``, which
is what they have by default in such a machine.

A strict host
-------------

An access to a private page as a shared one, or the other way around, converts
the page as KVM has Nephrite do, and what was in it is lost: a guest that
forgot a page state change does not notice. With ``implicit-conversion=off`` on
the guest object, the host does nothing by itself that the guest did not ask
for, and stops the guest instead, with a message that names the address, the
kind of access, and the instruction. For SEV-SNP guests, that is

* an access to a page in the other state, by an instruction, a page table walk,
  or PVALIDATE, RMPADJUST, or RMPQUERY. The guest has only the memory as
  private that it was launched with, until it asks for more;
* a GHCB, or a page for a guest message, that is private when the hypervisor
  gets to it, and a GHCB that was never registered.

It also answers a page state change with an error that has reserved bits set or
an operation that the GHCB's specification does not define, which KVM takes for
done, and stops a guest whose request by the GHCB's MSR has reserved bits set.
The AP Jump Table event, which the specification does not have for SEV-SNP
guests, but KVM serves, is an unsupported one there.

With ``page-state-debug=on`` on the ``sev-snp-guest`` object as well, the
hypervisor does what the GHCB's specification lets it do with a page state
change, and KVM does not: it comes back in the middle of each 2 MiB and after
each entry, for the guest to go on from there, and with the error 0x3_00000001
where a page is in the requested state already. The pages of 2 MiB that it takes
in halves are pages of 4 KiB from then on.

SEV and SEV-ES have no state of a page that the host could convert: all that
the option finds there is a GHCB without a valid usage, as one that was not
shared looks to the hypervisor.

What the guest finds
--------------------

SEV
    Accesses with the C-bit and without it see two views of a page, one the
    other's ciphertext: AES-128 with a tweak by address, under a key made at
    each launch. Instruction fetches, page table walks, and all accesses
    without PAE paging are private. Devices reach what DRAM would hold.
    The hypervisor can read neither the guest's memory nor its page tables, and
    so cannot emulate all that it does for others: INS and OUTS are #UD, and
    #PF is what comes of repeated string instructions, MOVS, and CMPS that
    access a device. A message under ``-d guest_errors`` says so.

SEV-ES
    Its instructions and accesses that the hypervisor would have to emulate
    raise #VC. The hypervisor answers VMGEXIT by protocol version 2 of the
    Guest-Hypervisor Communication Block, through the MSR and the page, holds
    APs for their reset, and starts them from the VMSA they were launched
    with. INVLPGB and TLBSYNC work on processors of Family 19h and later although
    CPUID does not have them, as no hypervisor can turn them off there.

SEV-SNP
    Pages are private or shared, and private ones are used only once validated.
    PVALIDATE, RMPADJUST, and RMPQUERY, with permissions by VMPL; page state
    changes; AP creation from VMSAs that the guest makes; and #VC for private
    pages that are not validated. CPUID Fn8000_001F has what the processor
    model has and TCG emulates: RMPQUERY from ``EPYC-Genoa`` on, and #UD for it
    on ``EPYC-Milan``. The guest is stopped where VMRUN would refuse a VMSA,
    with a message that says why. The secrets page, the CPUID page, and guest
    messages to the firmware: attestation reports (version 5), derived keys,
    the CPUID check, and the TSC's parameters, with Secure TSC (``secure-tsc``,
    ``tsc-frequency``). The extended guest request comes with an empty
    certificate table. With ``debug-swap=on``, the guest has the DebugSwap
    feature.
    With ``secure-avic=on``, which takes ``-cpu EPYC-Venice``, the guest has
    its local APIC in a page of its own memory, by the x2APIC's MSRs alone, and
    says which interrupts the hypervisor can ask for. Until it enables that
    page, none reach it. Linux needs ``CONFIG_AMD_SECURE_AVIC``.
    With ``virtual-tom=ADDRESS``, a multiple of 2 MiB, the guest has a virtual
    top of memory: data below that guest-physical address is private and the
    rest is shared, page table walks and instruction fetches remain private,
    and the C-bit in a page table entry is a reserved one. MSR C001_0135h, from
    ``EPYC-Genoa`` on, moves it. Where the option has a power of two above all
    of the guest's memory, the hypervisor maps what is below it from there on as
    well, as Hyper-V does, so that this one bit of an address marks the shared
    view of a page; it has to be within the processor's physical addresses
    (``phys-bits``). Elsewhere, a page is at one guest-physical address. No
    firmware that Nephrite comes with, nor Linux without Hyper-V, runs so. With
    ``restricted-injection=on``, the hypervisor injects #HV
    (vector 28) and nothing else, whatever RFLAGS.IF, and the guest finds in
    its doorbell page what for. It registers that page by the GHCB, which has
    the events for it, for IPIs, for the timer, and for the list of APIC IDs,
    as the hypervisor's features say. Until then, nothing reaches it. Its APIC
    is the hypervisor's, in x2APIC mode only, and has to be enabled (SVR) as
    any other. INIT, SIPI, and the AP reset hold do nothing there: APs start by
    AP creation. edk2 gets by without interrupts there, but Linux 7.3 refuses
    to run.
    With ``multi-vmpl=on``, the hypervisor runs a vCPU at any VMPL that the
    guest gives it a VMSA for by AP creation, one at a time, as software at
    VMPL0 like an SVSM needs. SNP Run VMPL switches, by the GHCB or its MSR,
    and the VMSA of the VMPL that is left has its registers and the exit code
    in the guest's memory. Each VMPL has a GHCB, a doorbell page, and a local
    APIC of its own. The guest can also ask for the APIC IDs and unregister its
    GHCB. `Several VMPLs`_ says what the hypervisor does by itself.
    With ``alternate-injection=on``, which goes with ``multi-vmpl=on``, those
    VMSAs can have Alternate Injection: a vCPU then takes the events that the
    software at VMPL0 leaves in EVENTINJ and VINTR_CTRL, and none from the
    hypervisor: what the APIC of that VMPL gets stays there. A VMSA that
    VINTR_CTRL has as busy is not run, and the VMPL that asked for it goes on.
    With ``vmsa-reg-prot=on``, the guest has VMSA register protection: the
    quadwords of a VMSA that the secrets page's bitmap names are XORed with the
    nonce there, which is another one at each exit. The bitmap differs between
    processors, and is Nephrite's own here: RIP, RSP, CR2, and the general and
    vector registers. edk2 runs so, but Linux 7.3 refuses to.
    With ``vmpl-sss=on``, RMPADJUST says which pages a lesser VMPL can have
    supervisor shadow stacks in, and shadow stacks in shared memory are #PF. It
    is there from ``EPYC-Genoa`` on, but of the models, ``EPYC-Venice`` alone
    has shadow stacks. RMPADJUST knows the permission without the feature too,
    but not on ``EPYC-Milan``.
    An IGVM file (``igvm-cfg``) can have the firmware, its pages, and the vCPUs'
    registers, as with KVM. It can also have a vCPU's VMSA in a page of the
    guest's memory, which KVM does not take: the guest is then launched with
    the VMSAs of the file and no others, each measured at its place in it, and
    the other vCPUs wait for AP creation.

TDX
    A TDX module 1.5 that supports L2 VMs, on a host that gives the TD none, as
    KVM does. TDCALL's leaves for the TD itself with their checks and status
    codes, the metadata that TDG.SYS.RD, TDG.VM.RD, and TDG.VP.RD and their
    writing counterparts reach, and #VE with its category. TDREPORT, MRTD, and
    the RTMRs are as the module makes them. Each MSR and CPUID leaf is as
    Intel's "TDX Module ABI Definitions" have it: the processor's own, a fixed
    value, #VE, or #GP(0), and fewer #VEs once the TD asks for that by
    TD_CTLS.REDUCE_VE and FEATURE_PARAVIRT_CTRL.

    The local APIC is in x2APIC mode for good, and IA32_APIC_BASE is #VE to read
    and to write. INIT, SIPI, and SMI reach no vCPU: all of them start at the
    reset vector. No interrupt of a vector below 31 is delivered, and no EOI
    gets to the I/O APIC, which has to be told by its own EOI register before a
    level-triggered pin interrupts again. The TSC runs at a multiple of 25 MHz,
    which ``-cpu ...,tsc-frequency=`` can choose, and starts from 0.

    TDG.VP.VMCALL is the Guest-Host Communication Interface 1.5 as far as KVM
    has it: the host sees only the registers that RCX names, MapGPA returns with
    TDG.VP.VMCALL_RETRY after 2 MiB where an interrupt waits, and
    Instruction.WBINVD is not there.

    Memory has to be accepted, by pages of 4 KiB: Linux 7.3's KVM maps a TD's
    private memory by no larger ones, so that TDG.MEM.PAGE.ACCEPT of 2 MiB is
    TDX_PAGE_SIZE_MISMATCH. ``huge-pages=on`` of the ``tdx-guest`` object is a
    host that has pages of 2 MiB. An access to memory that the TD has not
    accepted stops the VM, or with ``sept-ve-disable=off`` is #VE. Code is not
    fetched from shared memory, and no page table can be there.

    The shared bit is bit 47 of a guest-physical address, or bit 51 where the
    processor's physical addresses have 52 bits, as they do on most hosts that
    have TDX: ``-cpu SapphireRapids,phys-bits=52``, to which
    ``guest-phys-bits=48`` adds the narrower ones again.

    With ``implicit-conversion=off`` of the ``tdx-guest`` object, the host
    converts no page by itself: where the TD accesses a private page as a shared
    one, or the other way around, the VM stops with a message that names the
    address, the kind of access, and the instruction, and only the conversions
    that the TD asks for by MapGPA are left.

Shared memory that devices reach, the monitor's physical memory commands, and
dumps never show private memory: SEV's reads as ciphertext, and SEV-SNP's and a
TD's as zeroes, with a message under ``-d guest_errors``, as for a device's DMA
to it. The exception is the GDB stub and the monitor's commands that take
virtual addresses, which see what the guest sees, as an aid that no real
platform gives.

SMM, nested virtualization, MONITOR and MWAIT, migration, and snapshots are
absent, as on the real platforms. A reset launches the guest anew.

There are no caches either, and so no stale lines of a page that is accessed
both with the C-bit and without it. Processors without the coherency that CPUID
Fn8000_001F_EAX bit 10 has, those before ``EPYC-Milan`` among them, need them
flushed when a page changes, which a guest may get away without here.

Several VMPLs
-------------

The documents say how a SEV-SNP guest asks for another VMPL of a vCPU, but not
what a hypervisor does with interrupts and with a vCPU that has several VMPLs to
run, and Linux 7.3's KVM runs only one. With ``multi-vmpl=on``, Nephrite's does
what the COCONUT-SVSM needs of its hosts:

* Each VMPL of a vCPU has a local APIC, with its registers, mode, timer, and
  interrupts, which goes on while another VMPL runs. TPR and CR8 are those of
  the VMPL. It is as after a reset at first, but in x2APIC mode where the VMSA
  has Restricted Injection or Secure AVIC. IPIs, among them NMI, INIT, and SIPI,
  reach the APICs of the same VMPL on other vCPUs.
* The interrupts of devices, which are MSIs and those of the I/O APIC and the
  PIC, and the NMIs of the monitor's ``nmi`` go to the APICs of one VMPL, which
  the machine's option ``device-plane`` names: ``-machine
  q35,device-plane=2,...``. Without it, that is the least privileged VMPL that
  has enabled its APIC on any vCPU so far, by the spurious interrupt vector
  register, but for those with Alternate Injection: an SVSM's until the guest
  that it starts enables one, and then that guest's. An SVSM that has devices of
  its own interrupt it needs the option.
* A VMPL runs until it asks for another one, or until there is an event for a
  more privileged one that it could take right away: an interrupt that its APIC
  would deliver and RFLAGS.IF, as it left it, allows, an NMI that is not
  blocked, or a reason for #HV where its doorbell page has NoFurtherSignal
  clear. The VMPL that is left then has the exit code of an interrupt in its
  VMSA, or that of HLT where it halted, and goes on from there once it is asked
  for. What comes for a less privileged VMPL waits until that one runs.
* A VMPL that halts, holds for a SIPI, or waits for one does so until it has
  what it waits for, however often other VMPLs run in between: the vCPU sleeps
  when it is asked for meanwhile. Only the call of a less privileged VMPL ends
  such a wait by itself.
* A VMPL that gets a VMSA from another vCPU, or a SIPI, runs without being asked
  for. It takes the place of a less privileged one at once. A more privileged
  one goes on, but its HLT ends, once, for the software there to ask for the new
  one, as SVSMs do; when it halts again without having done so, or where nothing
  has run there yet, the new one runs. A VMSA that a vCPU makes for itself
  waits until that vCPU asks for it.

The COCONUT-SVSM's IGVM file for QEMU runs so, with the firmware and the
operating system at VMPL2, in a Nephrite built with IGVM support:

.. parsed-literal::

    |qemu_system_x86| \\
        -accel tcg -cpu EPYC-Milan \\
        -machine q35,confidential-guest-support=snp0,igvm-cfg=igvm0 \\
        -object sev-snp-guest,id=snp0,cbitpos=51,reduced-phys-bits=1,multi-vmpl=on \\
        -object igvm-cfg,id=igvm0,file=coconut-qemu.igvm

A guest under a paravisor
-------------------------

Hyper-V puts software of its own into its confidential VMs, the paravisor,
which handles what the operating system would otherwise have to, at VMPL0 of a
SEV-SNP guest or as the L1 VMM of a TD. What is left for the firmware, the boot
loader, and the operating system to meet is what the ``paravisor-guest`` object
gives them:

.. parsed-literal::

    |qemu_system_x86| \\
        -accel tcg -cpu SapphireRapids \\
        -machine q35,confidential-guest-support=pv0 \\
        -object paravisor-guest,id=pv0,isolation=tdx \\
        -drive if=pflash,format=raw,unit=0,readonly=on,file=OVMF_CODE.fd \\
        -drive if=pflash,format=raw,unit=1,file=OVMF_VARS.fd

* An ordinary machine, with emulated devices as any other, whose CPUID has
  neither Fn8000_001F nor leaf 21h of the processors' own confidential guests,
  but Hyper-V's leaves from 40000000h to 4000000Ch. The last says that there is
  a paravisor, what isolates the guest (``isolation=sev-snp`` or
  ``isolation=tdx``), and which address bit marks shared memory.
* Shared memory at addresses with that bit (``shared-bit``, 47 by default), the
  highest that the processor has. Devices are there and without the bit, but
  for the local APIC, the I/O APIC, and the TPM, which are the paravisor's. The
  guest's memory is all private, and the VM stops where it is accessed as shared
  memory.
* EFER.NXE that is set from the start with ``isolation=tdx``, and #GP for a
  write that would clear it, as in every L2 VM of a TD. With
  ``isolation=sev-snp``, EFER.SVME reads as 1.
* No MTRRs: IA32_MTRRCAP says so, and writes of the others do nothing.

Hyper-V's hypercalls, synthetic MSRs, and VMBus are not there, and the features
in leaf 40000003h say so, but Linux and Windows take them for granted on
Hyper-V. The object is for work on what runs before them.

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
* SEV-SNP: the other SEV_FEATURES, which no option turns on and which no VMSA
  can have: ReflectVC, VmgexitParameter, PMC and IBS virtualization, Guest
  Intercept Control, SMT Protection, and those that nothing here would come of,
  PreventHostIBS, BTBIsolation, and IbpbOnEntry. Of the GHCB's events, SNP TIO
  Guest Request, as there are no such devices, and those from 8000_001Bh to
  8000_001Dh, by which the COCONUT-SVSM has a hypervisor tell it of interrupts
  for a VMPL with Alternate Injection, as no document of AMD's has them. An IGVM
  file built for that (``--alt-injection``) ends at the start, as the
  hypervisor's features do not have them either.
* TDX: L2 VMs, as KVM starts no TD with any: NUM_L2_VMS is 0, and TDG.VP.ENTER
  and its like refuse every VM. Service TDs and migration, sealing, TD signing,
  TDX Connect, page release, and enhanced interrupt virtualization, whose bits
  in TDX_FEATURES0 are 0 and whose leaves are not there. Off-TD debugging, which
  is the host's, and which KVM refuses.
* TDX: the control of #VE by CPUID leaf (TDVPS.CPUID_CONTROL,
  TDX_FEATURES0.CPUID_VIRT_GUEST_CTRL), as the order of its elements is not
  public; the VMX capability MSRs that are for L2 VMs alone, but for those with
  fixed values; the TD's view of its virtual-APIC page as metadata; and
  notifications of suspected single-stepping, which nothing here sets off.
* MOVDIRI and MOVDIR64B, which every TD has by CPUID, but TCG does not.
