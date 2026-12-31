# install dirs in a header, not cpp_args: a new prefix then recompiles only the files that use them
# (C string literals: a Windows prefix has backslashes)
dxs_dirs_conf = configuration_data()
dxs_dirs_conf.set_quoted('DXS_MODULE_DIR', moduledir.replace('\\', '/'))
dxs_dirs_conf.set_quoted('DXPP_MODULE_DIR', dxpp_moduledir.replace('\\', '/'))
configure_file(output: 'dxs_dirs.h', configuration: dxs_dirs_conf)
dxs_core_lib = static_library('dxs-core',
  files('dxs_module.cpp', 'dxs_status.cpp', 'dxs_wrap.cpp'),
  include_directories: [include_directories('.'), inc],
  dependencies: [gst_dep, gmodule_dep],
  pic: true)
dxs_core_dep = declare_dependency(link_with: dxs_core_lib,
  include_directories: [include_directories('.'), inc],
  dependencies: [gst_dep, gmodule_dep])

dxs_transform_lib = static_library('dxs-transform',
  files('dxs_transform_yuv.cpp'),
  objects: libyuv_objs,
  include_directories: [libyuv_inc, inc],
  dependencies: [gstvideo_dep],
  pic: true)
dxs_transform_dep = declare_dependency(link_with: dxs_transform_lib,
  include_directories: [include_directories('.'), inc],
  dependencies: [gstvideo_dep])

# built-in preprocessors (libyuv, custom)
dxs_pre_lib = static_library('dxs-pre',
  files('dxs_pre_libyuv.cpp', 'dxs_pre_custom.cpp'),
  include_directories: libyuv_inc,
  dependencies: [dxs_transform_dep, gmodule_dep],
  pic: true)
dxs_pre_dep = declare_dependency(link_with: dxs_pre_lib,
  include_directories: [include_directories('.'), inc],
  dependencies: [dxs_transform_dep, gmodule_dep])

dxs_elem_lib = static_library('dxs-elem',
  files('dxs_streams.cpp', 'dxs_params.cpp', 'dxs_frame_check.cpp'),
  dependencies: [dxs_core_dep, gstvideo_dep],
  pic: true)
dxs_elem_dep = declare_dependency(link_with: dxs_elem_lib,
  include_directories: include_directories('.'),
  dependencies: [dxs_core_dep, gstvideo_dep])

dxs_pp_lib = static_library('dxs-pp',
  files('../elements/dxinfer/pp_adapter.cpp', '../elements/dxinfer/meta_writer.cpp',
        '../elements/dxinfer/pp_loader.cpp'),
  include_directories: include_directories('.'),
  dependencies: [dxstream_dep, gstvideo_dep, dxpp_dep, gmodule_dep],
  gnu_symbol_visibility: 'hidden',
  pic: true)
dxs_pp_dep = declare_dependency(link_with: dxs_pp_lib,
  include_directories: include_directories('.', '../elements/dxinfer'),
  dependencies: [dxstream_dep, gstvideo_dep, dxpp_dep, gmodule_dep])

plugin_link_args = cxx_link_args
if host_machine.system() == 'linux'
  plugin_link_args += ['-Wl,--version-script=' + meson.current_source_dir() / 'gstdxstream.map']
endif
plugin_defs = ['-DPACKAGE="dxstream"', '-DVERSION="' + dxs_version + '"']
dxs_plugin = shared_library('gstdxstream',
  files('gstdxstream.cpp') + plugin_srcs,
  cpp_args: plugin_defs,
  include_directories: include_directories('../elements'),
  dependencies: [dxs_core_dep, dxs_transform_dep, dxstream_dep, gstbase_dep, gstvideo_dep,
                dxs_pp_dep, dxs_elem_dep, dxs_pre_dep] + plugin_deps,
  link_args: plugin_link_args,
  link_depends: files('gstdxstream.map'),
  gnu_symbol_visibility: 'hidden',
  install_rpath: get_option('prefix') / get_option('libdir'),
  install: true,
  install_dir: plugindir)
