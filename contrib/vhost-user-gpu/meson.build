if have_vhost_user_gpu
  executable('nephrite-vhost-user-gpu', files('vhost-user-gpu.c', 'virgl.c', 'vugbm.c'),
             dependencies: [qemuutil, pixman, gbm, virgl, vhost_user, opengl],
             install: true,
             install_dir: get_option('libexecdir'))

  configure_file(input: '50-nephrite-gpu.json.in',
                 output: '50-nephrite-gpu.json',
                 configuration: { 'libexecdir' : get_option('prefix') / get_option('libexecdir') },
                 install_dir: qemu_datadir / 'vhost-user')
endif
