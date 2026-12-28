i386_system_ss.add(when: ['CONFIG_TCG', 'CONFIG_SYSTEM_ONLY'], if_true: files(
  'tcg-cpu.c',
  'smm_helper.c',
  'excp_helper.c',
  'bpt_helper.c',
  'bus_lock.c',
  'misc_helper.c',
  'fpu_helper.c',
  'svm_helper.c',
  'vmx_helper.c',
  'avic.c',
  'pmu.c',
  'cet_helper.c',
  'uintr_helper.c',
  'seg_helper.c',
  'coco.c',
  'coco_mem.c',
  'paravisor.c',
  'savic.c',
  'restricted.c',
  'alternate.c',
))
i386_tcg_coco_ss = ss.source_set()
i386_tcg_coco_ss.add(when: 'CONFIG_SEV', if_true: files(
  'ghcb.c',
  'sev_fw.c',
  'snp.c',
  'snp_fw.c',
  'vmpl.c',
  'vmsa.c',
), if_false: files('sev-guest-stub.c'))
i386_tcg_coco_ss.add(when: 'CONFIG_TDX', if_true: files(
  'tdx_host.c',
  'tdx_meta.c',
  'tdx_module.c',
  'tdx_virt.c',
), if_false: files('tdx-module-stub.c'))
i386_system_ss.add_all(when: 'CONFIG_TCG', if_true: i386_tcg_coco_ss)
