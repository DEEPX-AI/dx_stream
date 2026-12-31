module_link_args = cxx_link_args
if host_machine.system() == 'linux'
  module_link_args += ['-Wl,--version-script=' + meson.current_source_dir() / 'module.map']
endif

# DX-RT v2: pkg-config or CMake package dxrt_v2 first (the dxrt-v2 deb ships only CMake files, found with
# -Dcmake_prefix_path=/opt/deepx/runtime; the Windows MSI registers it in the CMake package registry), then the
# deb's fixed path
dxrt_root = '/opt/deepx/runtime'
dxrt_dep = dependency('', required: false)
dxrt_rpath = dxrt_root / 'lib'
if not dxrt_opt.disabled()
  dxrt_dep = dependency('dxrt_v2', required: false)
  if dxrt_dep.found()
    dxrt_rpath = dxrt_dep.get_variable(pkgconfig: 'libdir', default_value: dxrt_rpath)
  else
    dxrt_lib = cc.find_library('dxrt_v2', dirs: [dxrt_rpath], required: dxrt_opt)
    if dxrt_lib.found() and cc.has_header('dxrt_v2/dxrt_v2_c_session_api.h',
                                          args: ['-I' + dxrt_root / 'include'], required: dxrt_opt)
      dxrt_dep = declare_dependency(dependencies: dxrt_lib, include_directories: include_directories(dxrt_root / 'include'))
    endif
  endif
endif
if dxrt_dep.found()
  dxs_dxrt_mod = shared_module('dxs-dxrt', 'dxrt/dxs_dxrt.cpp',
    name_prefix: '',
    dependencies: [dxs_core_dep, dxrt_dep, dependency('threads')],
    build_rpath: dxrt_rpath,
    install_rpath: dxrt_rpath,
    link_args: module_link_args,
    link_depends: files('module.map'),
    gnu_symbol_visibility: 'hidden',
    install: true,
    install_dir: moduledir)
endif

if dxvnpu_dep.found()
  dxs_vnpu_mod = shared_module('dxs-vnpu',
    'vnpu/dxs_vnpu.cpp', 'vnpu/vnpu_common.cpp', 'vnpu/vnpu_pre.cpp',
    name_prefix: '',
    dependencies: [dxs_core_dep, dxs_elem_dep, dxs_vnpu_codec_dep, dependency('threads')],
    link_args: module_link_args,
    link_depends: files('module.map'),
    gnu_symbol_visibility: 'hidden',
    install: true,
    install_dir: moduledir)
endif

mosquitto_dep = dependency('libmosquitto', required: false)
if mosquitto_dep.found()
  dxs_mqtt_mod = shared_module('dxs-mqtt', 'mqtt/dxs_mqtt.cpp',
    name_prefix: '',
    dependencies: [dxs_core_dep, mosquitto_dep,
                   host_machine.system() == 'windows' ? cc.find_library('ws2_32') : []],
    link_args: module_link_args,
    link_depends: files('module.map'),
    gnu_symbol_visibility: 'hidden',
    install: true,
    install_dir: moduledir)
endif

rdkafka_dep = dependency('rdkafka', required: false)
if rdkafka_dep.found()
  dxs_kafka_mod = shared_module('dxs-kafka', 'kafka/dxs_kafka.cpp',
    name_prefix: '',
    dependencies: [dxs_core_dep, rdkafka_dep,
                   host_machine.system() == 'windows' ? cc.find_library('ws2_32') : []],
    link_args: module_link_args,
    link_depends: files('module.map'),
    gnu_symbol_visibility: 'hidden',
    install: true,
    install_dir: moduledir)
endif

# Redis Streams broker (hiredis >= 0.14, Ubuntu 20.04); POSIX only
redis_opt = get_option('redis').require(host_machine.system() != 'windows',
  error_message: 'dxs-redis is not built on Windows')
hiredis_dep = dependency('hiredis', version: '>=0.14', required: redis_opt)
if hiredis_dep.found()
  dxs_redis_mod = shared_module('dxs-redis', 'redis/dxs_redis.cpp',
    name_prefix: '',
    dependencies: [dxs_core_dep, hiredis_dep, dependency('threads')],
    link_args: module_link_args,
    link_depends: files('module.map'),
    gnu_symbol_visibility: 'hidden',
    install: true,
    install_dir: moduledir)
endif

# Same source against hiredis 1.x (vendored, link only): the deb built on 20.04 also runs on
# 24.04 / Debian 13; dxmsgbroker tries dxs-redis-hiredis1.so before dxs-redis.so
redis_h1_opt = get_option('redis_hiredis1').require(host_machine.system() != 'windows',
  error_message: 'dxs-redis-hiredis1 is not built on Windows')
if redis_h1_opt.allowed()
  hiredis1_dep = subproject('hiredis1', required: redis_h1_opt).get_variable('hiredis1_dep')
  dxs_redis_h1_mod = shared_module('dxs-redis-hiredis1', 'redis/dxs_redis.cpp',
    name_prefix: '',
    dependencies: [dxs_core_dep, hiredis1_dep, dependency('threads')],
    link_args: module_link_args,
    link_depends: files('module.map'),
    gnu_symbol_visibility: 'hidden',
    install: true,
    install_dir: moduledir)
endif

# GLES preprocessor: dmabuf frames -> model input on the GPU (EGL on a GBM render node)
gles_egl_dep = dependency('egl', required: get_option('gles'))
gles_glesv2_dep = dependency('glesv2', required: get_option('gles'))
gles_gbm_dep = dependency('gbm', required: get_option('gles'))
if gles_egl_dep.found() and gles_glesv2_dep.found() and gles_gbm_dep.found()
  dxs_gles_mod = shared_module('dxs-gles', 'gles/dxs_gles.cpp', 'gles/gles_egl.cpp',
    name_prefix: '',
    dependencies: [dxs_core_dep, gstvideo_dep.partial_dependency(compile_args: true, includes: true),
                   gles_egl_dep, gles_glesv2_dep, gles_gbm_dep, dependency('threads')],
    link_args: module_link_args,
    link_depends: files('module.map'),
    gnu_symbol_visibility: 'hidden',
    install: true,
    install_dir: moduledir)
endif

# RGA preprocessor: dmabuf NV12 frames -> model input on the RK3588 RGA3 cores.
# librga headers only: the module dlopens librga.so.2 / librga.so at run time.
rga_dep = dependency('librga', required: get_option('rga'))
if rga_dep.found()
  dxs_rga_mod = shared_module('dxs-rga', 'rga/dxs_rga.cpp',
    name_prefix: '',
    dependencies: [dxs_core_dep, gstvideo_dep.partial_dependency(compile_args: true, includes: true),
                   rga_dep.partial_dependency(compile_args: true, includes: true),
                   dependency('dl'), dependency('threads')],
    link_args: module_link_args,
    link_depends: files('module.map'),
    gnu_symbol_visibility: 'hidden',
    install: true,
    install_dir: moduledir)
endif
