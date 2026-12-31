project('dxstream', 'c', 'cpp',
  version: files('release.ver'),
  meson_version: '>= 1.0',
  default_options: ['c_std=gnu11', 'cpp_std=c++17', 'warning_level=2', 'werror=true',
                    'prefix=/opt/deepx/stream', 'libdir=lib'])

gst_dep = dependency('gstreamer-1.0', version: '>= 1.16')
gstvideo_dep = dependency('gstreamer-video-1.0', version: '>= 1.16')
gstbase_dep = dependency('gstreamer-base-1.0', version: '>= 1.16')
gmodule_dep = dependency('gmodule-2.0')

plugindir = get_option('plugindir')
if plugindir == ''
  plugindir = gst_dep.get_variable(pkgconfig: 'pluginsdir')
endif
moduledir = get_option('prefix') / get_option('libdir') / 'modules'
dxrt_opt = get_option('dxrt')
# no DX-VNPU release with this API on Windows yet: auto means off there
vnpu_opt = get_option('vnpu').disable_auto_if(host_machine.system() == 'windows')

# release.ver is the one version source: v<major>.<minor>.<patch>[-<pre>]
dxs_version = meson.project_version().strip('v')
dxs_version_num = dxs_version.split('-')[0]
assert(dxs_version_num.split('.').length() == 3, 'release.ver must be v<major>.<minor>.<patch>[-<pre>]')

cc = meson.get_compiler('c')
if cc.get_argument_syntax() == 'msvc'
  # keep the POSIX/CRT names (sscanf, strdup); /utf-8: sources are UTF-8
  add_project_arguments('-D_CRT_SECURE_NO_WARNINGS', '-D_CRT_NONSTDC_NO_DEPRECATE', '/utf-8', language: ['c', 'cpp'])
endif
inc = include_directories('include')

# each .so carries its own libstdc++; exports are fixed by per-target version scripts
cxx_link_args = []
if host_machine.system() == 'linux'
  cxx_link_args = ['-static-libstdc++', '-static-libgcc', '-Wl,--exclude-libs,ALL',
                   '-Wl,--gc-sections']
endif

cmake = import('cmake')
libyuv_opts = cmake.subproject_options()
libyuv_opts.add_cmake_defines({'LIBYUV_DISABLE_JPEG': true, 'UNIT_TEST': false})
# full BT.709/2020 U->B coefficient (default clamps it to 2.0, up to ~16 levels off on blue)
libyuv_opts.append_compile_args('cpp', '-DLIBYUV_UNLIMITED_DATA')
if cc.get_argument_syntax() == 'gcc'
  # lets --gc-sections drop the unused converters
  libyuv_opts.append_compile_args('cpp', '-ffunction-sections', '-fdata-sections')
endif
libyuv_opts.set_install(false)
libyuv_opts.set_override_option('werror', 'false')
libyuv_opts.set_override_option('warning_level', '0')
libyuv_sp = cmake.subproject('libyuv', options: libyuv_opts)
# 'yuv' has only (PIC) object-library sources, but meson marks it pic:false
libyuv_objs = libyuv_sp.target('yuv').extract_all_objects(recursive: true)
libyuv_inc = libyuv_sp.include_directories('yuv')
# install_data() cannot read files of a subproject (sandbox); a copy target keeps it in the install log
custom_target('libyuv-license',
  output: 'LICENSE',
  command: [find_program('python3'), '-c', 'import shutil, sys; shutil.copyfile(sys.argv[1], sys.argv[2])',
            meson.project_source_root() / 'subprojects' / 'libyuv' / 'LICENSE', '@OUTPUT@'],
  install: true,
  install_mode: 'rw-r--r--',
  install_dir: get_option('datadir') / 'licenses' / meson.project_name() / 'libyuv')
install_data('THIRD_PARTY_NOTICES', install_dir: get_option('datadir') / 'licenses' / meson.project_name())
# license layout of the DX-RT bundle: <prefix>/share (Linux) or the install root (Windows)
win = host_machine.system() == 'windows'
install_data('LICENSE', rename: 'DEEPX-STREAM-LICENSE.txt', install_dir: win ? get_option('prefix') : get_option('datadir'))
if win
  install_data('COPYRIGHT', rename: 'copyright.txt', install_dir: get_option('datadir') / 'doc' / meson.project_name())
endif

# dxpp (vendored from dx_postprocess, MIT): postprocess C ABI headers and one .so per output form.
# The plugin includes only the headers and dlopens the .so (library-file-path).
dxpp_sp = subproject('dxpp', default_options: ['tests=false'])
dxpp_dep = dxpp_sp.get_variable('dxpp_dep')
dxpp_forms_dir = dxpp_sp.get_variable('dxpp_forms_dir')
dxpp_form_modules = dxpp_sp.get_variable('dxpp_form_modules')
dxpp_example_so = dxpp_sp.get_variable('dxpp_example_so')
dxpp_example_src = dxpp_sp.get_variable('dxpp_example_src')
dxpp_moduledir = get_option('prefix') / get_option('libdir') / 'dxpp'

subdir('include/dxstream')
subdir('src/meta')
subdir('src/elements')
subdir('src/core')
subdir('src/modules')

# the public source tree ships without tests/
if get_option('tests') and not import('fs').is_file('tests/meson.build')
  warning('tests=true but this source tree has no tests/; no tests are built')
elif get_option('tests')
  subdir('tests')
endif

# sample broker configs; under /etc they are dpkg conffiles (edits survive upgrades)
install_data('configs/broker_mqtt.cfg', 'configs/broker_kafka.cfg', 'configs/broker_redis.cfg',
  install_dir: get_option('sysconfdir') / 'dxstream')
