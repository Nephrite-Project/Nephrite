==============================
How Nephrite differs from QEMU
==============================

Nephrite is the release of QEMU that ``VERSION`` names, with the changes
below on top, and without what QEMU has changed since. Each change is a
commit of its own; ``git log --grep`` finds it by the words of its subject,
which the entries quote where a change is not plain from its description.
The processor's documentation is cited as Intel's Software Developer's
Manual (SDM) 325462-093 and AMD's Architecture Programmer's Manual (APM)
24593 rev. 3.46.


Names and packaging
===================

* The programs are ``nephrite-system-*``, ``nephrite-*`` (user mode),
  ``nephrite-img``, ``nephrite-io``, ``nephrite-nbd``,
  ``nephrite-storage-daemon``, ``nephrite-ga``, ``nephrite-edid``,
  ``nephrite-keymap``, ``nephrite-vnc``, ``nephrite-trace-stap``,
  ``nephrite-elf2dmp``, ``nephrite-pr-helper``, ``nephrite-vmsr-helper``,
  and, in libexec, ``nephrite-bridge-helper`` and
  ``nephrite-vhost-user-gpu``.
* Data, modules, configuration, and documentation live under directories
  named ``nephrite`` (``share/nephrite``, ``lib/nephrite``,
  ``/etc/nephrite``, ``share/doc/nephrite``); the man pages, translations
  (the ``nephrite`` gettext domain), icons, desktop entry, systemtap
  tapsets and probes (``nephrite.*``), the UST and DTrace providers of
  trace events (``nephrite``, so that LTTng's events are
  ``nephrite:<event>``), and the plugin header
  (``include/nephrite/qemu-plugin.h``) are Nephrite's too, so that
  Nephrite and QEMU install side by side.
* The system emulators read ``/etc/nephrite/nephrite.conf`` as they start,
  where QEMU's read ``/etc/qemu/qemu.conf``.
* User mode looks for the guest's libraries under
  ``/usr/gnemul/nephrite-<cpu>`` unless configure's ``--interp-prefix``
  says otherwise, where QEMU's look under ``/usr/gnemul/qemu-<cpu>``.
* The system emulators search ``share/nephrite-firmware`` for firmware
  unless configure's ``--firmwarepath`` says otherwise, where QEMU's
  search ``share/qemu-firmware``.
* The D-Bus display, the D-Bus VMState helpers, and ``nephrite-vnc`` serve
  interfaces under ``org.nephrite`` (``org.nephrite.Display1``,
  ``org.nephrite.VMState1``, and ``org.nephrite.Vnc1``, with their objects
  under ``/org/nephrite``), and the display owns the bus name
  ``org.nephrite``, where QEMU's use ``org.qemu``. The chardevs that the
  SPICE and D-Bus displays offer their clients take names under it too,
  such as ``org.nephrite.monitor.hmp.0`` and
  ``org.nephrite.console.serial.0``.
* The gdbstub's own register features, which GDB shows as they come, are
  named under ``org.nephrite`` (``org.nephrite.gdb.arm.sys.regs``,
  ``org.nephrite.gdb.arm.vfp-sysregs``, and ``org.nephrite.power.spr``).
* PSK TLS clients send the username ``nephrite`` unless they are given
  one, where QEMU's send ``qemu``.
* Taps run ``<sysconfdir>/nephrite-ifup`` and ``nephrite-ifdown`` by
  default, where QEMU's run ``qemu-ifup`` and ``qemu-ifdown``.
* The systemd units in ``contrib/systemd`` start Nephrite's programs, and
  those of the guest agent and the persistent reservation and RAPL MSR
  helpers are named after Nephrite, as are the helpers' default sockets
  and PID files and the directory where Nephrite looks for the modules of
  an upgraded installation (``/var/run/nephrite``), so that its helpers
  run next to QEMU's.
* The build's static libraries take Nephrite's name
  (``libnephriteutil.a``, ``libnephrite-<target>.a``, and the like), as
  does the import library that Windows plugins link against,
  ``libnephrite_plugin_api.a``, whose delay-loaded imports name
  ``nephrite.exe``.
* ``scripts/nephrite-binfmt-conf.sh`` registers Nephrite's user-mode programs
  as the interpreters of binfmt_misc entries named ``nephrite-<cpu>``,
  which its systemd and Debian outputs take as their file and package
  names. Where QEMU's emulators are registered too, the kernel takes
  whichever entry came first.
* Nephrite has version numbers of its own, starting at 0.1.0, in
  ``NEPHRITE_VERSION``; ``VERSION`` keeps the version of QEMU that
  Nephrite is based on. Its programs, and QMP's ``package`` member, show
  both ("Nephrite emulator version 0.8.0, based on QEMU 11.2.0"), and
  QMP's version member is ``nephrite``, with Nephrite's version, where
  QEMU's is ``qemu``. The machine types keep QEMU's versions.
* The guest agent serves the ``org.nephrite.guest_agent.0`` channel, reads
  ``nephrite-ga.conf``, and keeps its PID file, its Windows state
  directory, service, and event source, and its VSS provider under
  Nephrite's names, with COM and VSS identities of their own. Its Windows
  installer is a product of its own, which installs next to QEMU's agent,
  and ``guest-info`` reports Nephrite's version.
* Each release of QEMU that Nephrite is based on has a branch, such as
  ``qemu-11.2.0``, with Nephrite's commits on top of QEMU's, and the newest
  is the default one (``docs/devel/branches.rst``).
  ``scripts/check-patchset.py`` checks that a branch is like this.
* Nephrite's release tags are ``v0.1.0`` and on. QEMU has tags of the
  same names for its old releases, so Nephrite's repository holds none
  of QEMU's tags; a clone that fetches QEMU's history must leave them
  out, with ``git fetch --no-tags`` or ``git config
  remote.<name>.tagOpt --no-tags``.
* Nephrite has its own logo, a green chip, in its icons, windows,
  documentation, and installers.
* Version and help texts, window titles and menus, the names that VNC,
  D-Bus, SPICE, and audio clients show, the monitor's banner and prompt,
  and the programs' messages and descriptions, such as the machines' and
  devices' descriptions, say Nephrite, as do the HTTP clients' and
  servers' names (curl's ``User-Agent``, the WebSocket ``Server``) and
  the version that usbredir announces.
* What guests show of the emulated hardware names Nephrite: the product
  names of disks and drives (``Nephrite HARDDISK`` and ``Nephrite
  DVD-ROM`` on IDE, ``Nephrite DISK`` and ``Nephrite CD-ROM`` on SCSI,
  ``Nephrite NVMe Ctrl``), the USB devices' manufacturer and product
  strings (``Nephrite USB Tablet``), the virtio input devices' names, the
  EDID's monitor name (``Nephrite``), the x86 CPU models' brand strings
  (``Nephrite Virtual CPU version 2.5+``, and ``Nephrite TCG CPU version
  2.5+`` for TCG's ``max``), user mode's ``/proc/cpuinfo``, vvfat's
  default volume label, ``NEPHRITE``, and the boot loader name that
  Multiboot kernels get, ``nephrite``, as well as the partition name that
  sPAPR's virtual SCSI adapters report. Vendor
  identifiers, such as the SCSI vendor ``QEMU`` and the USB vendor ID
  46F4h, stay QEMU's.
* The ``wav`` audio backend writes ``nephrite.wav`` unless it is told
  otherwise, user mode's core dumps are ``nephrite_*.core``, and Nephrite
  enters itself as the creator of the VHDX images that it makes, where
  QEMU's are ``qemu.wav``, ``qemu_*.core``, and QEMU.
* The input devices that ``query-mice`` and ``info mice`` list take
  Nephrite's name, such as ``Nephrite PS/2 Mouse``.
* The monitor's command that runs a ``nephrite-io`` command on a block
  device is ``nephrite-io``, and QMP's is ``x-nephrite-io``, where QEMU's
  are ``qemu-io`` and ``x-qemu-io``.
* ``xen-event-list`` and ``info xen-event-list`` give ``nephrite`` as the
  remote domain of the Xen event channels bound to the emulator, where
  QEMU's give ``qemu``.
* QEMU's names stay where guests, drivers, management tools, or existing
  configurations depend on them: device and CPU model names and IDs, and
  the fw_cfg signature.
* The programs read ``NEPHRITE_*`` environment variables where QEMU's read
  ``QEMU_*`` ones: user mode's, such as ``NEPHRITE_LD_PREFIX`` and
  ``NEPHRITE_CPU``, ``NEPHRITE_MODULE_DIR``, the smartcard devices' debug
  variables, SDL's logging hint, and the state that CPR passes across an
  exec.
* ``docs/nephritepciserial.inf`` names the PCI serial cards after Nephrite in
  Windows's Device Manager, such as ``1x Nephrite PCI Serial Card``.
* VNC's and SPICE's SASL authentication take the application name
  ``nephrite``, so that their configuration is
  ``/etc/sasl2/nephrite.conf``, of which ``nephrite.sasl`` is a sample.
* ``README.rst`` describes Nephrite, and the documentation names Nephrite
  where it names the program: its examples run Nephrite's programs with
  Nephrite's paths, its man pages refer to each other by Nephrite's names,
  and its pages link to their sources in Nephrite's repository. The
  versions that it names, such as those of machine types and of
  deprecated and removed features, are QEMU's.
* The files that users meet by their names have Nephrite's too, such as
  ``docs/tools/nephrite-img.rst``, ``scripts/nephrite-trace-stap``, and
  ``nephrite.nsi``. ``scripts/nephrite-names.py`` looks for QEMU's name
  where users would read it, and renames what QEMU's releases bring.
* QEMU's CI is gone: its GitLab pipelines and the Cirrus CI and
  custom-runner jobs that they started, its Travis and Coverity Scan
  configurations, and the GitHub workflow that closed every pull request.
* Nephrite's GitHub workflows check the commits and names of each branch and
  pull request. Pushing a version tag releases it, with its source tarball
  and programs for Linux on x86-64, which run from wherever they are
  unpacked.
* QEMU's Read the Docs configuration is gone, as is the release container
  (``scripts/build_release_container.sh``), which built QEMU's releases
  from QEMU's repository.
* Container builds use no registry unless ``REGISTRY`` or configure's
  ``--container-registry`` names one; QEMU's pulled their layers from QEMU's
  GitLab registry.
* The source tarball has every crate of the Rust workspace, which
  ``scripts/make-release`` takes from their wraps; QEMU lists the crates by
  hand, and its list had fallen behind them, so that building its tarball
  with Rust needed downloads.
* QEMU's mailing-list tooling is gone: ``MAINTAINERS`` and
  ``scripts/get_maintainer.pl``, the patchew, git-publish, and b4
  configurations, ``scripts/gitdm``, and the documentation of QEMU's patch
  submission, pull request, trivial patch, maintainer, and stable
  processes.
* QEMU's code of conduct, conflict resolution, code provenance, and
  AI-generated content policies are not Nephrite's, which has none of its
  own yet.
* ``scripts/checkpatch.pl`` refuses all trailers that credit AI tools, with
  QEMU's ``AI-used-for`` among them, as Nephrite does not use them, though
  the tools are welcome. It checks ``Fixes:`` tags against the branch that it
  runs on instead of QEMU's master, and no longer asks about
  ``MAINTAINERS``.
* ``AGENTS.md`` and the skill in ``.agents`` give agents Nephrite's
  guidelines instead of QEMU's.


Firmware
========

The SeaBIOS images (``bios.bin``, ``bios-256k.bin``, ``bios-microvm.bin``,
and the ``vgabios-*.bin`` VGA BIOSes) are built, with QEMU's
configurations, from `ReBIOS's SeaBIOS
<https://github.com/ReBIOS-Project/seabios>`_, which is upstream SeaBIOS
with fixes, among them:

* Disk transfers that V86-mode code asks for go through a buffer that the
  V86 monitor maps one to one; AHCI used to take the caller's linear
  address as physical, so that Windows 9x installs on q35 corrupted their
  disks.
* Packet devices' unit attentions are read and the command retried, on
  AHCI and IDE; every read of a swapped CD used to fail.
* Misaligned ATAPI buffers are bounced on AHCI, and AHCI's link, error
  recovery, and transfer sizes are handled more robustly, as are NVMe's and
  SD cards'.
* A Phoenix-compatible A20 interface that HIMEM.SYS takes, which answers
  its queries correctly.
* The MP tables list the first logical CPU of each core rather than of
  each package; Windows NT 4.0 used to run on one processor of a
  multi-core package.
* The standard VGA's video BIOS reaches the DISPI ports through the
  device's I/O BAR where it has one, so that it has VBE modes behind a
  bridge too.

The images say ``-nephrite`` in their version, which SeaBIOS's banner
shows. What ReBIOS's SeaBIOS adds for ReBIOS itself is built only into its
CSM images, not into these.


New x86 features (TCG)
======================

Intel VMX, which QEMU's TCG does not have:

* VMX operation and VMCS access, VMX non-root operation with the full
  VM-entry checks, VM exits, and VMX aborts.
* EPT with 4-level and 5-level tables, accessed and dirty flags,
  mode-based execute control, sub-page write permissions, supervisor
  shadow-stack control, EPT paging-write control and guest-paging
  verification, EPT violations' advanced information and shadow-stack
  bits, and EPT violations as virtualization exceptions (#VE); VPID;
  HLAT paging, with HLATP and the HLAT prefix size.
* The TPR shadow, the APIC-access page, APIC-register virtualization,
  virtual-interrupt delivery, posted-interrupt processing, x2APIC
  virtualization, and IPI virtualization and APIC-timer virtualization
  with the tertiary controls.
* The monitor trap flag, the preemption timer, and the HLT, shutdown, and
  wait-for-SIPI activity states.
* VMCS shadowing, TSC offsetting and scaling, PAUSE-loop exiting, RDRAND
  and RDSEED exiting, the XSAVES/XRSTORS control, VM functions with EPTP
  switching, page-modification logging, user wait and pause, the
  IA32_PERF_GLOBAL_CTRL and CET load controls, the IA32_PKRS controls with
  PKS, the IA32_BNDCFGS controls with MPX, the IA32_LBR_CTL controls with
  architectural LBRs, IA32_SPEC_CTRL's virtualization and its loads on VM
  entry and VM exit, the "prematurely busy shadow stack" VM-exit control,
  the "enable MSR-list instructions" control with the MSR-data field, the
  VM exits of the immediate forms of RDMSR and WRMSRNS and of URDMSR and
  UWRMSR, and exception injection with or without error codes.
* User interrupts: the guest UINV field, the "load UINV" and "clear UINV"
  controls, injected and virtual user-interrupt notifications, and
  SENDUIPI with APIC virtualization.
* FRED: the FRED MSRs' guest and host fields with the "load FRED" VM-entry
  control and the secondary VM-exit controls "save FRED" and "load FRED",
  FRED event delivery of injected events with their event data, the
  nested-exception bit, and injected SYSCALL and SYSENTER, and the
  original-event data of VM exits during FRED event delivery.
* APX: the VM-exit extended instruction-information field, whose register
  numbers have five bits for R16 to R31, as the GPR fields of the exit
  qualifications of CR and DR accesses now have (Intel APX 355828-009,
  3.1.4.4.1).
* VMM bus-lock detection: a trap-like VM exit after any bus lock, also
  that of an implicit locked access, with the instruction's debug traps
  pending, and bit 26 of the exit reasons of VM exits during such an
  instruction.
* SMIs in VMX non-root operation record in the state-save area whether
  EPT was enabled and, where it was, EPTP (SDM Vol. 3C, 34.14.1).
* Register dumps show VMX operation: root or non-root, the VMXON region,
  and the current VMCS.

AMD SVM, completing what QEMU's TCG has:

* Next-RIP saving, decode assists, VMCB clean bits, ASID-tagged
  translations with flushes by ASID, NMI virtualization, the PAUSE filter
  and its threshold, the TSC ratio MSR, VMSAVE/VMLOAD virtualization, LBR
  virtualization, ERAPS, GMET, read-only guest page tables (ROGPT),
  supervisor shadow-stack restrictions in nested page tables (SSSCheck),
  Paging-Write and Verify Paging-Write, Guest Alternate Address
  Translation (GAAT), PMC virtualization with guest PMC event filtering,
  page-modification logging, TlbiCtl, the INVLPGB, TLBSYNC, idle HLT, and
  INVPCID intercepts, AVIC and x2AVIC with ExtLvtAvicAccessChg and
  x2AVIC_EXT, CET state in the VMCB, HOST_MCE_OVERRIDE, SPEC_CTRL
  virtualization (V_SPEC_CTRL), and the bus lock threshold, whose count
  implicit locked accesses take too.
* VM_CR's LOCK and SVMDIS, and SVM-Lock's SVM_KEY MSR, with which STGI and
  SKINIT need no EFER.SVME.
* FRED virtualization (AMD64 FRED Virtualization 69191 rev. 1.10): VMRUN
  and #VMEXIT switch the FRED MSRs but IA32_FRED_RSP0, with their checks,
  and VMRUN checks FRED guests' rings; events injected into FRED guests
  take their event data, the nested-exception bit, and the INT1 and
  SYSCALL types; EXITINTINFO has its FRED form, with EXITINTDATA; and
  intercepted #DBs give their event data in EXITINFO2.
* Register dumps show VM_CR, host or guest mode, the host save area, the
  last VMCB, GIF, the nested page tables, G_PAT, and the bus lock threshold
  count.

Processor features:

* PCID and INVPCID, INVLPGB and TLBSYNC, IA32_TSC_ADJUST and writable
  IA32_TSC, the local APIC's TSC-deadline mode, whose deadline ``info
  lapic`` shows, XSAVEC, XSAVES, XRSTORS, and IA32_XSS, LAM, LASS, WAITPKG
  (UMONITOR, UMWAIT, TPAUSE, IA32_UMWAIT_CONTROL), CPUID faulting,
  WRMSRNS, RDMSRLIST and WRMSRLIST with IA32_BARRIER, the immediate forms
  of RDMSR and WRMSRNS, URDMSR and UWRMSR with IA32_USER_MSR_CTL (UWRMSR
  always faults, as its one MSR, IA32_UARCH_MISC_CTL, comes with DOITM,
  which TCG does not have), also in their EVEX forms with APX (all of
  which raise #UD in SVM guest mode under the MSR intercept, as SVM has
  no intercept for them), LKGS, the speculation control MSRs,
  IA32_ARCH_CAPABILITIES,
  AMD's CPUID override MSRs, AMD's breakpoint address masks, AMD's fast
  FXSAVE and FXRSTOR, AMD's OS-visible workaround MSRs, AMD's topology
  extensions, AMD's misaligned SSE mode, AMD's upper address ignore, AMD's
  segment limit checks in 64-bit mode (EFER.LMSLE), AMD's interruptible
  WBINVD (``int-wbinvd``, EFER.INTWB), CLZERO, IA32_MPERF and IA32_APERF
  with AMD's read-only copies of them, and RDPRU.
* AMD's extended APIC space: the extended LVT entries, four or as many as
  the ``extapic-lvts`` CPU property asks for, up to eight (``max`` has
  eight), specific EOIs, and the interrupt enable registers, in xAPIC and
  x2APIC modes, which ``info lapic`` shows.
* The ``x2apic-locked`` CPU property emulates firmware that locked the
  local APIC in x2APIC mode, as recent Intel platforms do: the APIC comes
  out of reset in x2APIC mode and cannot leave it, as
  IA32_ARCH_CAPABILITIES[21], IA32_XAPIC_DISABLE_STATUS, and ``info
  lapic`` report (TCG and Intel CPU models only).
* A PMU: Intel's architectural performance monitoring (version 2) and
  AMD's core counters, with PerfMonV2's global control and status, and
  AMD's instructions retired counter, IRPerfCount.
* CET: shadow stacks and indirect branch tracking, whose state register
  dumps show.
* User interrupts: their MSRs, delivery at CPL 3, user-interrupt
  notifications, UIRET with UIRET_UIF, CLUI, STUI, TESTUI, SENDUIPI, and
  the UINTR state component of XSAVES and XRSTORS; register dumps show
  their state.
* FRED: FRED event delivery with its stack levels, nested exceptions, and
  supervisor shadow-stack frames, ERETS and ERETU, the FRED MSRs, which
  register dumps show, SYSCALL and SYSENTER as FRED events, the far
  transfers and instructions that FRED transitions refuse, and NMI-source
  reporting, in FRED's event data and VMX's NMI exits.
* Hybrid parts: CPUID's hybrid bit, with leaf 1AH giving every core as an
  Intel Core, so that Linux's hybrid PMU driver finds its PMU on the models
  it knows as hybrid.
* AMD's MONITORX and MWAITX (``mwaitx``), at any CPL, with MWAITX's timer,
  under SVM's MONITOR and MWAIT intercepts.
* DebugCtl's branch recording (LBRs) and branch single-stepping, which
  register dumps show.
* The virtual-8086 mode extensions and protected-mode virtual interrupts
  (CPUID.01H:EDX.VME, CR4.VME and CR4.PVI): with IOPL < 3, CLI, STI,
  16-bit PUSHF and POPF, and IRET work on VIF in virtual-8086 mode, INT n
  goes through the 8086 program's vector table where the TSS's interrupt
  redirection bitmap lets it, CLI and STI work on VIF at CPL 3 with PVI,
  and VIF with VIP makes #GP; without the CPUID bit CR4.VME and CR4.PVI
  are reserved.
* Architectural LBRs, with the PMU: 32 records filtered by branch type
  and CPL, call-stack mode, the last event record, IA32_LBR_DEPTH, the LBR
  state component of XSAVES and XRSTORS, and what #DB, SMIs, RSM, and INIT
  do to them; IA32_DEBUGCTL's bit 0 then reads as 0 and
  IA32_PERF_CAPABILITIES.LBR_FMT is 3FH.
* OS bus-lock detection (DebugCtl.BLD): a trap-like #DB that clears
  DR6.BLD after an instruction at CPL > 0 whose locked access splits a
  cache line or has a memory type other than WB, which TLB entries keep
  as the PAT, EPT, nested paging, the MTRRs, and CR0.CD give it.
* Split-lock disable and UC-lock disable (MSR_MEMORY_CTRL, which
  IA32_CORE_CAPABILITIES[5] and CPUID.07H.02H:EDX[6] enumerate): #AC(0)
  and #AC(4) before such locked accesses, also the implicit ones that set
  accessed, dirty, and busy flags; register dumps show MSR_MEMORY_CTRL and
  DebugCtl.BLD.
* The EVEX forms of INVEPT, INVVPID, INVPCID, WRSS, and WRUSS, which
  QEMU's APX decoding lacks (Intel APX 355828-009, 3.1.5).

Devices:

* A ``vga-pci`` property for a 64-bit framebuffer BAR.
* The standard VGA (``-device VGA``) also decodes the Bochs VBE DISPI ports
  in an I/O BAR 4, laid out as at 1CEh, which reaches it behind a bridge,
  where the legacy ports do not; ``dispi-io=off`` leaves the BAR out, as
  machine types before 11.2 do.

Confidential guests, on any Linux host, without any protection
(``docs/system/i386/confidential-tcg.rst``):

* AMD SEV and SEV-ES guests, by the ``sev-guest`` object: memory with two
  views by the C-bit, #VC, VMGEXIT with version 2 of the GHCB protocol, and
  the firmware's launch commands with sessions, secrets, measurements, and
  attestation reports.
* AMD SEV-SNP guests, by the ``sev-snp-guest`` object: the RMP with
  PVALIDATE, RMPADJUST, RMPQUERY, and VMPL permissions, page state changes,
  AP creation, the secrets and CPUID pages, Secure TSC, and the guest messages
  for attestation reports and derived keys. ``scripts/snp-emulated-vcek.py``
  checks such a report.
* The ``EPYC-Venice`` CPU model, of AMD Family 1Ah Model 50h, with what TCG has
  of it.
* CPUID Fn8000_001F has the SEV capabilities of the processor model that TCG
  emulates (``vmpl``, ``rmpquery``, ``vmpl-sss``, ``snp-secure-tsc``,
  ``v-tsc-aux``, ``sme-coherent``, ``restricted-injection``,
  ``alternate-injection``, ``sev-debug-swap``, ``virtual-tom-msr``, and
  ``vmsa-reg-prot``), which other models can be given by hand. RMPQUERY is #UD
  without its bit, as on ``EPYC-Milan``.
* ``implicit-conversion=off`` on the ``sev-guest`` and ``sev-snp-guest``
  objects stops a guest that uses a page as private or shared without having
  asked for it, where KVM's host converts the page, and refuses requests with
  reserved bits or undefined operations, which KVM ignores.
* ``page-state-debug=on`` on the ``sev-snp-guest`` object, together with that,
  returns from page state changes before they are done, and tells of pages that
  are in the requested state already.
* Virtual top of memory for SEV-SNP guests, by ``virtual-tom=ADDRESS``: a power
  of two above all of the guest's memory has that memory again, as shared, as
  Hyper-V does it.
* Restricted Injection for SEV-SNP guests, by ``restricted-injection=on``, with
  the GHCB's events for the #HV doorbell page, IPIs, the timer, and APIC IDs.
* SEV-SNP guests at several VMPLs, by ``multi-vmpl=on``: AP creation for each,
  SNP Run VMPL, and a local APIC for each, between which the vCPU goes as events
  come, so that the COCONUT-SVSM runs with Linux as its guest. The machine's
  option ``device-plane=N`` says which one the interrupts of devices go to.
* A SEV-SNP guest's IGVM file can have the VMSA of a vCPU in a page of the
  guest's memory, as that of the COCONUT-SVSM has.
* Alternate Injection at VMPL1 to VMPL3 of such guests, by
  ``alternate-injection=on``.
* VMSA register protection for SEV-SNP guests, by ``vmsa-reg-prot=on``.
* VMPL supervisor shadow stacks for SEV-SNP guests, by ``vmpl-sss=on``. On
  ``EPYC-Milan``, RMPADJUST refuses their permission, as it is reserved there.
* Secure AVIC for SEV-SNP guests, by ``secure-avic=on`` on a processor that has
  it (``secure-avic``), as ``EPYC-Venice``.
* A SEV-SNP guest is not launched on the models of Family 17h, which have no
  SEV-SNP, nor with ``secure-tsc=on`` on ``EPYC-Milan``, which has no Secure
  TSC.
* INS and OUTS are #UD in a SEV guest, and repeated string instructions and
  MOVS that access a device end in #PF, as KVM cannot emulate them there.
* MONITOR, MWAIT, MONITORX, MWAITX, RDPRU, and SVM's instructions are #VC in
  SEV-ES and SEV-SNP guests, although CPUID does not have them, and INVLPGB and
  TLBSYNC work there on processors that have them, whatever CPUID says.
* A SEV-SNP guest is stopped at every VMSA that VMRUN refuses, with the
  reason in the message, and a vCPU that starts from one has all of its
  registers from there: also the CPL, whatever SS says, RFLAGS's status flags,
  the x87 and AVX-512 registers, the debug registers with ``debug-swap=on``,
  and the shadow stack pointers.
* Intel TDX's Trust Domains, by the ``tdx-guest`` object: TDCALL, #VE,
  TDG.VP.VMCALL, private memory that has to be accepted, and the measurement
  registers and TDREPORT. ``scripts/tdx-emulated-qgs.py`` makes quotes of them.
  MSRs, CPUID, control registers, and memory are to a TD what Intel's
  specifications and ABI definitions of the TDX module say, and the host is what
  Linux's KVM is, down to pages of 4 KiB; guest-physical addresses have 48 or 52
  bits.
* The ``tdx-guest`` object's ``implicit-conversion=off``, which stops the VM
  where a TD accesses private memory as shared memory or the other way around,
  instead of converting the page, and ``huge-pages=on``, for a host that maps
  private memory by 2 MiB.
* Guests whose operating system runs under a paravisor, as those of Hyper-V, by
  the ``paravisor-guest`` object: Hyper-V's CPUID leaves say what isolates the
  guest, shared memory has one more address bit, and EFER.NXE stays set in a TD.


New Arm features (TCG)
======================

* Realms of Arm's Confidential Compute Architecture on the ``virt`` machine,
  by the ``rme-guest`` object, on any host, without any protection
  (``docs/system/arm/realms.rst``): the Realm Services Interface 1.0 and PSCI by
  SMC, Protected and Unprotected addresses, the measurements, and
  attestation tokens.
* Protected guests of pKVM on the ``virt`` machine, by the ``pkvm-guest`` object,
  on any host, without any protection (``docs/system/arm/pkvm.rst``): the
  hypercalls that share memory, the restricted processor, and a pool for DMA in
  the device tree.


New s390x features (TCG)
========================

* Protected Virtualization on the ``s390-ccw-virtio`` machine, by the ``unpack``
  facility of the CPU model ``max``, on any host, without any protection
  (``docs/system/s390x/protvirt.rst``): encrypted images, the Ultravisor's calls
  for guests, attestation, and secrets. ``scripts/s390x-emulated-hkd.py`` writes
  the host key document that images are encrypted for.


New POWER features (TCG)
========================

* The Protected Execution Facility on the ``pseries`` machine, by the
  ``pef-guest`` object, on any host, without any protection
  (``docs/system/ppc/pseries.rst``): ESM blobs as ``svm-tool`` makes them, and the
  Ultravisor's calls for guests. ``scripts/ppc-emulated-wrapping-key.py`` writes
  the key that blobs are authorized for.


FreeBSD vmm accelerator
=======================

``-accel bhyve`` runs x86 guests on FreeBSD's vmm(4), the hypervisor under
bhyve(8), with vmm's local APIC, I/O APIC, and 8259 PICs and Nephrite's
other devices, after Abhinav Chavali's ``accel-vmm`` branch. It needs a
vmm.ko and libvmmapi with a QEMU mode (``VM_OP_F_QEMU``) that stock
FreeBSD does not have yet; configure enables it only where libvmmapi has
that interface, and ``--vmmapi-libdir`` points it at one that is not
installed system-wide.

* A triple fault, which vmm turns into a reset of its VM, ends Nephrite
  instead of resetting the machine.
* Each Nephrite's vmm VM is named ``nephrite-<pid>`` and destroyed when
  it exits; one whose name is taken is not touched.
* MSRs that neither vmm nor Nephrite models read as zero and ignore
  writes, as with bhyve(8)'s ``-w``, where the processor raises #GP.


Bug fixes
=========

Processor emulation (TCG):

* Segment limits and types are checked, as are the stack's room in far
  transfers and interrupts, far CALLs past their segment's limit, and
  interrupt handlers against their segment's limit; QEMU's TCG ignores
  segment limits.
* Task switches raise their exceptions in the new task, keep the old
  descriptors under the new selectors when loading them fails, check the
  stack limit of a task gate's error code, allow conforming code of a
  lower privilege level as the new task's CS, and faults while delivering
  external events set EXT.
* Far transfers set the accessed bit of the descriptors they load, and
  TR's cache stays busy, as LTR and task switches make it.
* MOV to CR0, CR3, CR4, and CR8 are checked as the processor checks them,
  system registers refuse non-canonical addresses, near branches to
  non-canonical addresses fault, and non-canonical or LASS-violating
  stack accesses raise #SS(0).
* PAE paging's PDPTE registers are loaded and checked at MOV to CR, at
  task switches that change CR3, and at RSM, and snapshots and migration
  keep them; guests under SVM's nested paging read the PDPEs on demand
  instead, as on AMD's processors. PDPTEs no longer get accessed flags.
* CR4.OSXSAVE is allowed wherever CPUID.01H:ECX.XSAVE is set, the XSAVE
  instructions raise #NM while CR0.TS is set, MXCSR is saved and loaded
  with the AVX state and refuses reserved bits, and unaligned accesses
  raise #AC with alignment checking.
* MSR accesses that the processor refuses fault, as do EFER writes that
  set reserved bits or change LME while paging is on, on AMD's processors
  those that change LMA, IA32_PAT writes of reserved memory types, and MTRR
  writes of reserved memory types, reserved bits, or addresses past
  MAXPHYADDR, as do accesses to the MTRRs where CPUID shows none; the
  Pentium's machine check MSRs read as 0.
* A #DB's DR6 bits are written as the exception is delivered, MOV SS's
  data breakpoints are held past the next instruction, whose instruction
  breakpoints Intel processors suppress, instruction breakpoints match
  linear addresses, and AMD's address masks apply to instruction fetches.
* NMIs are held in the STI and MOV SS shadows, a second NMI waits behind a
  pending one, on Intel's processors an IRET unblocks NMIs where it starts,
  even where it then faults, and the local APIC's timer keeps its count
  across mode changes.
* INIT ends HLT and MWAIT, except where VMX root operation blocks it or a
  clear GIF holds it (SDM Vol. 2A, HLT; APM 15.17, Table 15-10).
* INIT leaves the MTRRs as they are (SDM Vol. 3A, Table 12-1; APM Table
  14-1), so that processors that an OS starts with INIT and SIPI keep the
  firmware's MTRRs.
* The debugger's and the monitor's accesses to virtual memory (the
  gdbstub, ``x``, ``info tlb``, and ``info mem``) go through the nested
  paging of SVM guest mode and the EPT of VMX non-root operation, whose
  guests' page tables hold guest-physical addresses.
* TCG's processors can move their local APIC's registers to another base
  address, after which their accesses to the default base no longer reach
  them. It can be anywhere in the physical address space (SDM Vol. 3A,
  13.4.4); above 4 GiB, QEMU raises #GP on TCG, and cuts the base of a KVM
  guest short where it migrates or sets the guest's registers.
* The processor acknowledges the 8259 for its interrupts only where LINT0
  takes them in ExtINT mode, or as the INTR pin of a globally disabled local
  APIC; in fixed mode, LINT0 delivers its own vector instead of the 8259's
  (SDM Vol. 3A, 7.3.1 and 13.5.1).
* LINT0 in fixed mode, level-triggered, holds the 8259's output back with
  its Remote IRR flag from the vector's acceptance to its EOI, after which
  the output, still asserted, requests the vector again, and a request
  stays when the output falls; LINT1 is edge-triggered whatever its entry's
  trigger mode, as only LINT0 is level-sensitive (SDM Vol. 3A, 13.5.1).
* APIC errors raise the interrupt that the LVT error entry asks for, the
  first after each write of the ESR, which shows the errors since the write
  before; sending a vector of 0 to 15 is an error too, as is receiving one,
  which never reaches the IRR (SDM Vol. 3A, 13.5.3).
* Reserved-bit page faults set the P bit of their error codes, as do the
  nested page faults of reserved bits in nested page tables (SDM Vol. 3A,
  5.7), and AMD's processors reserve bit 8 of PML5Es and PML4Es, which
  Intel's ignore (APM Figures 5-19 and 5-20).
* SMM entry and exit flush the TLB; changes to CR4.PKE and CR4.PKS flush
  it too.
* SMI delivery and RSM load the debug registers as they are, without the
  checks and intercepts of MOV to DR, which had them raise #DB where
  DR7.GD was set, #GP, or SVM's DR-write #VMEXIT halfway through.
* The 64-bit SMM state-save area holds RFLAGS, DR6, DR7, and CR0 in
  quadwords and GDTR's and IDTR's limits in words, as AMD's table has
  them, so RSM no longer takes a reserved word for those limits' upper
  halves.
* RSM shuts the processor down where the state-save area holds state
  that the processor refuses there, with Intel's list on Intel's
  processors and AMD's on the others, before it restores anything.
* An SMI in SVM guest mode that the guest does not intercept runs the SMM
  handler outside the guest's controls, with the guest's VMCB, virtual
  interrupt state, and G_PAT and the host's control registers and EFER in
  the state-save area, and RSM returns to guest mode where the state-save
  area says so; the handler ran under the guest's intercepts and nested
  paging.
* SMIs save SSP in the state-save area, and RSM restores it made
  canonical.
* SMIs save and clear IA32_BNDCFGS, which RSM restores with its reserved
  bits clear and a canonical base.
* An SMI in the HLT state sets the state-save area's auto-halt restart
  field, for which RSM returns to the HLT state. MWAIT, which TCG takes as
  a halt, no longer counts as the HLT state there or for user-interrupt
  notifications.
* Interrupts that an iteration of REP INS or REP OUTS raises, as the SMI
  of a write to an APM control port, come before the next iteration,
  where TCG ran up to 65,536 iterations first.
* The 32-bit SMM state-save area keeps the hidden part of SS at 7F18H,
  in space that Intel's map reserves, where it overlapped the I/O memory
  address and I/O state fields at 7FA0H and 7FA4H.
* An SMI that comes right after an I/O instruction describes it in the
  state-save area, as AMD's I/O instruction restart dword, with RIP, RCX,
  RSI, and RDI before the instruction, in the 64-bit area and as Intel's
  I/O state field in the 32-bit one; the SMM revision identifiers set bit
  16, and RSM runs the instruction again where the SMI handler sets the
  I/O instruction restart field.
* SVM's SMI intercept gives the SMI's source as external, as the
  machine's SMIs all are, where it gave I/O trapping, and for an SMI that
  comes right after an I/O instruction the instruction in EXITINFO1's
  upper half and its RIP in EXITINFO2.
* TCG's processors that report CPUID.01H:EDX.ACPI have the MSRs that it
  promises, which raised #GP: IA32_CLOCK_MODULATION and
  IA32_THERM_INTERRUPT hold their bits, and IA32_THERM_STATUS reports no
  thermal events.
* VMX instructions raise #UD in compatibility mode, before their VM exit
  in VMX non-root operation: VMXON, VMCLEAR, VMPTRLD, and VMPTRST did
  nothing there, and INVEPT and INVVPID exited.
* XSETBV raises #UD where CR4.OSXSAVE is clear before its VM exit and
  SVM's intercept, and #GP outside CPL 0 before its VM exit, where both
  came after them; SVM's intercept still comes before the #GP.
* SMIs put CR4.VMXE aside, which is reserved in SMM, and RSM restores it,
  shutting down where the state-save area sets it, and sets the CR0 and
  CR4 bits that VMX operation fixes, as the SDM's default treatment of SMIs
  and RSM has it.
* RSM takes EFER.LMA from EFER.LME, CR0.PG, and CR4.PAE, and on AMD's
  processors keeps EFER.SVME, takes CPL 0 in real mode and 3 in
  virtual-8086 mode, clears RFLAGS.VM outside protected mode and in long
  mode, and makes the bases of FS, GS, and the system tables canonical and
  those of the other segments 32-bit, as AMD's APM has it.
* IGNNE# changes hflags2 only from the first CPU's thread ("Change
  hflags2 for IGNNE# only from the first CPU's thread").
* CPUID leaf 0DH marks the CET and Arch LBR state components as
  supervisor ones, which IA32_XSS manages, for TCG as well as for KVM.
* CR4's upper half, which holds CR4.FRED, survives TCG's and the gdbstub's
  CR4 writes and SMM, whose state-save area has a quadword for CR4, and
  register dumps show it.
* A store to code that another processor translates while the store is
  under way no longer leaves a translation of the old code behind: Linux,
  patching its static branches with INT3 on several processors, oopsed at
  INT3s it had already taken out.
* An instruction that begins on a page of MMIO, as firmware code in flash
  that takes writes is, and continues on the next page no longer trips an
  assertion as it is translated.
* Task switches load VIF and VIP from a 32-bit TSS, IRET at CPL 0 loads
  them with a 32-bit or 64-bit operand size, and INT n in virtual-8086
  mode meets SVM's INTn intercept before its IOPL check.
* MONITOR and MWAIT exit VMX non-root operation before the #GP of reserved
  ECX bits, but meet SVM's intercepts, the conditional MWAIT one too, after
  it; MWAIT takes ECX[0], which leaf 5 reports, for interrupts that IF
  masks to end its wait; and Intel processors check all of RCX in 64-bit
  mode.
* MWAIT on more than one processor waits for a store to the line that
  MONITOR monitors, or for an interrupt, instead of continuing at once, and
  MONITOR takes a byte load's faults and accessed flag; CPUID leaf 5 gives
  the line's 64 bytes.
* MONITOR and MWAIT run at CPL > 0 on AMD's processors with HWCR's
  MonMwaitUserEn.
* LAR with a 32-bit or 64-bit operand size loads the segment limit's
  bits 19:16 with the access rights, as processors do; Windows 95 writes
  them back into the descriptors it changes, and lost the limits of its
  segments above 64 KiB.
* In IA-32e mode, LAR and LSL take only LDTs, 64-bit TSSs, and for LAR
  64-bit call gates among system descriptors, as 16-byte descriptors whose
  upper type field is clear.
* Snapshots and migration taken while TCG's processor runs an SVM guest,
  or a VMX one, load; QEMU refused them for want of KVM's nested state.
* Snapshots and migration keep TCG's VMX operation: the VMXON region, the
  current VMCS and the fields it holds, VMX non-root operation, and the
  VMX-preemption timer and guest timer.
* Snapshots and migration keep the controls that TCG's processor takes
  from the VMCB at VMRUN and holds through SVM guest mode, such as the I/O
  and MSR permission maps' addresses, AVIC's, and the pause filter's.
* Snapshots and migration keep the address-range monitoring that MONITOR
  or UMONITOR armed, and a wait of MWAIT, UMWAIT, or TPAUSE under way.
* Snapshots and migration keep TCG's TSC where WRMSR to IA32_TSC or
  IA32_TSC_ADJUST moved it.

AMD SVM (TCG):

* Injected interrupts are delivered once, not twice; virtual interrupts
  are taken only above V_TPR, clear V_IRQ before their delivery, so that
  a #VMEXIT in it does not have them taken twice, and CR8 writes raise
  them without the BQL.
* EXITINTINFO reports interrupted NMIs and interrupts as such, INT3 and
  INTO as exceptions, and the exception delivered in place of an event
  whose delivery raised it.
* An exception in the delivery of an injected exception combines with it
  into a double fault or shutdown, as with a raised one, where QEMU
  delivered it as a first exception.
* A double fault that exceptions combine into checks the #DF intercept.
* INT3 and INTO check the exception intercepts, LMSW always takes the
  selective CR0 write intercept, CR read intercepts give their register's
  code, intercepts save the next RIP, RDTSCP has its own intercept, and
  MOV to CR's and MOV DR's operands are checked before the intercepts.
* SKINIT raises #GP outside CPL 0, before its intercept is checked.
* VMMCALL takes its intercept in guests whose EFER.SVME is clear, where
  QEMU raised #UD.
* A failing VMRUN leaves the guest's state in the VMCB alone.
* #VMEXIT reloads the host's CR0 whatever the guest's EFER and CR4 held;
  a guest with EFER.LME set and paging and CR4.PAE off left the host
  running with the guest's CR0.
* Under nested paging, the guest has a PAT of its own, G_PAT, which VMRUN
  checks and #VMEXIT saves; QEMU let the guest's PAT writes change the
  host's.
* Nested page faults' error codes set I/D for fetches under the host's
  SMEP.
* SVM guest mode has MMU indexes of its own.
* VMSAVE and VMLOAD virtualization is checked as the APM checks it.
* INIT is held while GIF is clear, and becomes #SX with error code 1 where
  VM_CR.R_INIT is set and no intercept takes it.
* A guest's shutdown takes #VMEXIT only where the shutdown intercept is
  set; without it, the processor shuts down.
* Machine checks take the #MC intercept, and in guests with CR4.MCE clear
  the shutdown intercept, where QEMU delivered #MC to the guest or reset
  the machine.
* Nested page faults that shadow-stack accesses cause set EXITINFO1's SS
  bit.

Devices:

* The Intel IOMMU posts interrupts: those through posted-format IRTEs go
  to their posted-interrupt descriptors, with notifications.
* The AMD IOMMU has the guest virtual APIC mode: interrupts through
  GuestMode IRTEs go to vAPIC backing pages, with doorbells or GA log
  entries.
* The AMD IOMMU has one MSI capability. It had a second, unused one, which
  drivers that take the last MSI capability they find programmed instead.
* The AMD IOMMU reads every DTE again at INVALIDATE_IOMMU_ALL.
* The AMD IOMMU halts its event log when the log overflows, setting
  EventOverflow whatever EventIntEn holds, and logs again only once
  EventLogEn goes from 0 to 1. QEMU set EventOverflow only with EventIntEn
  set, and logged again once software cleared it.
* HPET FSB interrupts go through the IOMMU, with the DMAR and IVRS entries
  that let guests remap them.
* The q35 machine's power management keeps PM1_EN's RTC_EN across resets,
  as the ICH9's RTC well does, so that an RTC alarm the OS left enabled
  wakes the machine from every sleep. QEMU cleared it at the reset that
  waking from S3 makes.
* The I/O APIC follows its input pins' levels whatever their entries'
  trigger modes, so that an entry made level-triggered sees its pin as it is.
  QEMU kept the request of a pin that went low while its entry was
  edge-triggered, and delivered it at every EOI once the entry was
  level-triggered again.
* An edge-triggered I/O APIC input requests an interrupt at its rising edge
  only, as the 82093AA's does. QEMU requested one at every raise of an input
  that was high already, as the RTC makes at each period while its register C
  goes unread.
* The I/O APIC's and the HPETs' interrupts carry the requester IDs that the
  DMAR and IVRS give them, which VT-d checks against the source IDs of
  their interrupt remapping table entries.
* The AMD IOMMU names the southbridge by the root bus's ISA bridge, so
  that Linux enables interrupt remapping on q35.
* ATAPI completes the commands that a pending unit attention refuses; on
  AHCI they never completed, stalling each read of a swapped CD for 32
  seconds.
* The VGA and Cirrus VGA read the attribute controller's address register
  at 03C0 with the flip-flop either way. They read 0 with it in the data
  state, so Windows 3.1's standard mode, which saves the register on
  switching away from a DOS session, blanked the screen on switching back.
* The PCI VGAs (``VGA``, ``cirrus-vga``, ``ati-vga``, ``qxl-vga``,
  ``virtio-vga``, and ``vmware-svga``) answer at the legacy VGA window at
  A0000h and ports at 3B0h-3BBh and 3C0h-3DFh only while their command
  registers' Memory or I/O Space Enable bit is set, as all of a PCI
  device's decoding (PCI Local Bus Specification 3.0, 6.2.2). They
  answered there with both clear, so that another VGA on the same bus that
  an OS routed the ranges to did not get them.
* ``virtio-gpu-gl``, ``virtio-vga-gl``, and ``vhost-user-gpu`` show the pointer
  of guests that draw it with the virtual GPU the right way up. Those guests'
  compositors, such as labwc and Sway, had it upside down.
* Port 92h is 00h after a reset, its A20 gate included, which it kept.
* A20 is masked only while both port 92h's FAST_A20 and the keyboard
  controller's A20GATE are 0, as the chipset combines them, and for every
  processor; the last write of either decided it, for the first processor.
* OHCI moves a TD's CurrentBufferPointer past the bytes of a short packet
  that ends it with DATAUNDERRUN, and advances its data toggle, as after
  any packet that went through; a TD retired with an error gives the ED's
  toggleCarry its data toggle.
* OHCI resumes a suspended root hub port at a write of ClearSuspendStatus,
  which it ignored.
* The LSI SCSI controllers' Clear DMA FIFO (CTEST3's CLF) and Clear SCSI
  FIFO (STEST3's CSF) bits reset themselves once set, as the LSI53C810A
  Technical Manual Version 2.1 (DB14-000168-00, 5-32 and 5-64) has them.
  They stayed set, so that Linux 1.1's NCR 53C7,8xx driver, which waits for
  them to clear, hung.

Memory and KVM:

* What no device decodes in the PCI memory space reads all ones, as a PC's
  host bridge completes a read that ends in a Master-Abort (PCI Local Bus
  Specification 3.0, 3.3.3.1), and writes there are dropped; devices' DMA
  there still fails. RAM under the PCI space stays hidden there: q35 and
  the PC showed low RAM in the legacy VGA window where no VGA decoded it.
* Device writes to RAM that a section maps read-only, as write-protected
  PAM segments map the shadowed BIOS and option ROMs, fail as writes to a
  ROM do, as the memory controller does not store them either (Intel 3
  Series Express Chipset Family Datasheet 316966-002, 5.1.18), also those
  through a MemoryRegionCache, as virtio's rings are written.
* Under KVM, such RAM is in read-only slots, so that the vCPUs' writes to
  write-protected PAM segments are dropped as on TCG.
* Once a store has made a page of RAM dirty, only the TLB entries that map
  that page stop checking stores for translated code, not other MMU
  indexes' entries for the same virtual address, which may map other RAM,
  as SVM guest mode's do; guests ran stale copies of code they had changed.
* SEV-ES and SEV-SNP guests' APs whose reset vector the firmware gives start
  with the x87 control word and the MXCSR of a reset, as the BSP does, rather
  than with 0, also in the launch measurement.
* A ``tdx-guest`` object that no machine uses no longer crashes the emulator
  at a reset.
* A TD's firmware whose descriptor has a section end after the image, as in one
  that is cut short, is refused with a message, where memory after the image
  was read, or the emulator crashed.
* The pages of an IGVM file are launched in the file's order also where other
  directives are between them, so that a confidential guest has the measurement
  that the file is to have.
* A SEV-SNP guest whose IGVM file sets SEV features beyond SNPActive starts anew
  at a reset, where it stopped for good.
* The memory that an IGVM file brings goes at a reset, so that another file,
  from the ``vm-launch-update`` device, can be loaded; that aborted.

Event loop:

* The main loop no longer sleeps through what a vCPU thread asks of it after a
  write to flash, or another access to a disk image that the thread waits for:
  a timer, a reset, or a request for a device's backend. Where it lost such a
  wake-up, guests stalled until something else woke it, which could take a
  minute. QEMU has this fault from 10.2 on, on hosts with io_uring.

Tools:

* The guest agent's help names its default configuration file once, where
  QEMU's appends the file's name to the full path.

User interface:

* GTK's captured relative mouse uses the monitor containing the pointer
  when checking for screen edges. A window spanning multiple monitors no
  longer causes spurious pointer warps when the pointer is on a different
  monitor from most of the window.
* Grabbing the input of a GTK window with ``gl=on`` on Wayland leaves the mouse
  working. The grab went to the window around the guest's picture, so that the
  picture got no more of the mouse's events.
* The pointer that a guest sets, or none, shows over the guest's picture alone
  in a GTK window with ``gl=on`` on Wayland, where the menu bar had it as well.
  It also stays with the picture when a tab is detached or put back.
* A GTK window with ``gl=on`` on Wayland smooths the picture of a guest that
  uses the GPU where it is not shown at its own size, as it does on X11.
* GTK's captured relative mouse works on Wayland: the pointer is locked in
  place, and the guest gets the mouse's own movements. It stopped at the edges
  of the window, as Wayland lets no program move the pointer. Mice that report
  positions, as a virtual machine's do, work as before. This needs
  wayland-protocols and wayland-scanner at build time (configure's
  ``--enable-gtk-wayland``), and a compositor with the pointer-constraints and
  relative-pointer protocols.
* A menu that is opened by its key while a GTK window has grabbed the input
  gives the grab back when it closes. The input was no longer grabbed then,
  though the window's title said so.
* Opening a menu of a GTK window by Alt and its key does not leave the guest
  with Alt held down.
* The guest's pointer does not jump when the size of the picture in a GTK
  window changes, such as by zooming, while the mouse is grabbed.
* Looking up a device's console, as ``input-send-event`` and the ``display``
  properties of input devices do, passes over text consoles. QEMU aborted
  at the first text console when the device named had no graphic console
  before it, as with a device that is not a display.


Behaviour changes
=================

* KVM's in-kernel PIT drops the ticks that a guest missed, as an 8254 and
  TCG's PIT do, where QEMU redelivers them back to back;
  ``-global kvm-pit.lost_tick_policy=delay`` brings QEMU's behaviour back.
* TCG's ``max`` CPU model has, of what TCG offers, the features of the
  vendor it models, and leaves out those that only the other vendor's
  processors have, unless they are named, as ``+vmx`` with the default
  AMD vendor is: VMX, user interrupts, and Intel's other features come
  with ``vendor=GenuineIntel``, SVM and AMD's other features without it.
  FRED, which both vendors define, stays; SVM tests written for AMD
  processors without it need ``-cpu max,+svm,-fred``.
* MWAIT without an armed monitor continues at once.
* The STI and MOV SS shadows hold external-interrupt and NMI VM exits.
* VMX MSR lists of more than 512 entries fail VM entry, as with Linux's
  KVM.
* ``EPYC-Milan``, ``EPYC-Genoa``, and ``EPYC-Turin`` report that EFER.LMSLE
  is reserved (CPUID 8000_0008H:EBX[20], ``efer-lmsle-mbz``), as those
  processors do.
* Under TCG, the named CPU models also have the features of their
  processors that KVM does not give its guests, as the SDM's MSR tables,
  AMD's BKDGs and PPRs, and InstLatx64's CPUID dumps show them: IA32_MPERF
  and IA32_APERF (``aperfmperf``) on the Intel models from ``coreduo`` and
  ``n270`` on, on ``Opteron_G4`` and the later AMD models, on ``Dhyana``,
  and on ``YongFeng``; AMD's read-only copies of them (``eff-freq-ro``) on
  ``Opteron_G5``, the EPYC models, and ``Dhyana``; RDPRU (``rdpru``) from
  ``EPYC-Rome`` on; and UAI (``uai``) on ``EPYC-Genoa`` and
  ``EPYC-Turin``. ``ClearwaterForest`` and ``DiamondRapids`` go without
  them, as no MSR table or CPUID dump covers those processors yet.
* ``EPYC-Genoa`` needs ``+sbpb,+ibpb-brtype`` for Linux's SRSO mitigation
  to come up without warnings, as under KVM.
* The PMU has no reference-cycles event.
* TCG's IA32_ARCH_CAPABILITIES has only the bits that hold for TCG,
  which is free of the issues they report; CPU models' other bits are
  dropped with a warning.
* Register dumps (``info registers``, ``-d cpu``, and KVM's error reports)
  group the registers in blocks a blank line apart, each block's columns
  lined up on their equals signs, and keep within 79 columns: 64-bit
  registers come three to a row, the system registers at the width of the
  mode, EFLAGS with all its status and control flags, the opmask registers
  as K0 to K7, and the code bytes 20 to a row. Scripts that read QEMU's
  layout need changes.


Known deviations and limits
===========================

* Segment limits: the 4 GiB wrap of flat segments is not checked; XSAVE
  checks the first 576 bytes of its area only; gathers and MPX bound tables
  are not checked; LOOP's ECX is already decremented when its target
  faults; a fetch past the limit on a page that is not present raises #PF;
  CMPS checks ES before DS; instructions that mix SS and other segments,
  and helpers' 64-bit stack accesses, raise #GP; VM switches drop a held
  MOV SS #DB; CLZERO checks the segment at the byte that rAX gives, not
  over its cache line.
* PDPTE registers: RSM reloads them wherever it returns to PAE paging and
  shuts the processor down where they set reserved bits, which AMD's APM
  gives only for EFER.SVME set and without what invalid ones do, and Intel's
  SDM does not say; a task switch to a CR3 whose PDPTEs set reserved bits
  raises #GP in the old task with nothing switched, one of the outcomes
  that the SDM allows.
* The 64-bit SMM state-save area keeps AMD's layout on Intel's processors
  too, as QEMU's and KVM's do, which puts Intel's fields elsewhere: SSP and
  the auto-halt restart field at AMD's places for them, FF18h and FEC9h
  (Intel's 7EC8H and 7F02H), and the record of EPT at SMIs in VMX non-root
  operation at FF04h and FF08h and IA32_BNDCFGS at FF10h (Intel's 7EE0H,
  7ED8H, and 7ED0H, where AMD's layout has SVM's fields and EFER).
* RSM on Intel's processors restores CPL, RFLAGS.VM, and the segment bases
  as the state-save area has them, which the SDM does not cover. RSM back
  to SVM guest mode restores the controls that the SMI set aside, not
  those that the VMCB holds by then, which the APM does not cover either.
* SMM's I/O information: the 32-bit state-save area's revision
  identifier stays 30000H, below the 30004H with which the SDM gives the
  I/O state field, as SeaBIOS takes no other; its I/O memory address
  field stays 0; and the 64-bit area's I/O breakpoint matches stay clear.
* TCG's VMX: APIC-write emulation in an MMIO callback skips the rest of
  read-modify-write and REP instructions on trap-like exits; accesses to
  the APIC-access page during event delivery always exit, and
  guest-physical accesses to it are plain memory accesses; the rules on
  already-virtualized accesses are not tracked; unaligned MMIO accesses are
  split; PAUSE-loop exiting runs at TCG's speed; XSAVES at CPL > 0 keeps the
  #NM and #GP order; MTF with BTF and TF reports BS as for non-branches.
* SVM's PAUSE filter threshold counts cycles as the PMU does.
* Thermal monitor: IA32_CLOCK_MODULATION does not slow the processor, and
  IA32_THERM_INTERRUPT's thresholds raise no interrupts.
* PMU: one cycle per instruction, no reference-cycles event, a simple
  branch-miss model, the edge bit ignored, no freeze on PMI, and no PEBS
  or LBR format.
* Architectural LBRs: MISPRED marks the near indirect jumps and calls, as
  the PMU's branch-miss model has it, and there are no cycle times or
  event logging.
* VME and PVI: VIF and VIP set together make #GP as the instruction that
  set them ends, before an interrupt pending then, and not after an
  event's delivery through a task gate.
* CET: shadow-stack accesses without paging are allowed, and ENDBR is
  recognized only as exactly ``F3 0F 1E FA`` and ``F3 0F 1E FB``.
* FRED: SYSCALL under FRED does not need IA32_EFER.SCE, as the SDM's
  operation of SYSCALL has it. SVM keeps the FRED MSRs at the state-save
  area offsets of the APM's Table B-2, where the KVM patches AMD posted
  ("KVM: SVM: Enable FRED support" v2, April 2026) have them 400h lower,
  and leaves IA32_PL0_SSP, for which the VMCB has no field, to the
  hypervisor.
* Not implemented: AMD's IBS, and SKINIT, which raises #UD where it does
  not exit. VM_CR's DPD and DIS_A20M hold what software writes but do
  nothing.
* Bus locks: OS bus-lock detection skips the implicit supervisor accesses
  of descriptor and paging-structure updates, as AMD's APM says and
  Intel's SDM does not; with CR0.CD set every locked access is a bus lock,
  as AMD's CD memory type has it; VM entries take BLD in the pending
  debug exceptions, which the SDM's Table 27-4 defines and its 29.3.1.5
  still lists as reserved; and the flag updates in EPT's and nested
  paging's own tables are no bus locks.
* MPERF and APERF both count the TSC's ticks outside HLT, MWAIT, and the
  wait for SIPI, as the processor always runs at its nominal frequency.
  RDPRU sets CF where ECX names a register and clears it otherwise; the APM
  says that RDPRU modifies CF, not how.
* Unknown MSRs read as 0, as in QEMU.
* Under KVM, masking A20 has no effect, as in QEMU.
