dxstream_link_args = cxx_link_args
if host_machine.system() == 'linux'
  dxstream_link_args += ['-Wl,--version-script=' + meson.current_source_dir() / 'dxstream.map']
endif
dxstream_lib = shared_library('dxstream',
  files('dxs_frame.cpp', 'dxs_object.cpp', 'dxs_object_attr.cpp', 'dxs_attr.cpp', 'dxs_merge.cpp',
    'dxs_user_meta.cpp', 'dxs_util.cpp', 'dxs_tensor.cpp', 'dxs_version.cpp'),
  cpp_args: ['-DDXS_BUILDING', '-DG_LOG_DOMAIN="dxstream"'],
  include_directories: inc,
  dependencies: [gst_dep, gstvideo_dep],
  version: dxs_version_num,
  soversion: '4',
  link_args: dxstream_link_args,
  link_depends: files('dxstream.map'),
  gnu_symbol_visibility: 'hidden',
  install: true)
dxstream_dep = declare_dependency(link_with: dxstream_lib,
  include_directories: inc,
  dependencies: [gst_dep])

install_headers(files(
  '../../include/dxstream/dxs_export.h',
  '../../include/dxstream/dxs_types.h',
  '../../include/dxstream/dxs_object.h',
  '../../include/dxstream/dxs_frame.h',
  '../../include/dxstream/dxs_tensor.h',
  '../../include/dxstream/dxs_c_api.h',
  '../../include/dxstream/dxs_msgconv.h',
  '../../include/dxstream/dxs_preproc.h'),
  subdir: 'dxstream')

import('pkgconfig').generate(dxstream_lib,
  name: 'dxstream',
  description: 'DX-Stream public C API',
  version: dxs_version,
  requires: ['gstreamer-1.0'])
