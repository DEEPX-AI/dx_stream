ver = dxs_version_num.split('.')
configure_file(input: 'dxs_version.h.in', output: 'dxs_version.h',
  configuration: {'MAJOR': ver[0], 'MINOR': ver[1], 'PATCH': ver[2],
                  'VERSION': dxs_version},
  install: true,
  install_dir: get_option('includedir') / 'dxstream')
