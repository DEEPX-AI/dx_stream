# SPDX-License-Identifier: MIT
project('dxpp', ['c', 'cpp'], version: '4.0.0', license: 'MIT', meson_version: '>= 1.0',
  default_options: ['c_std=gnu11', 'cpp_std=c++17', 'warning_level=2', 'werror=true',
                    'b_ndebug=if-release'])

dxpp_inc = include_directories('include')
install_headers('include/dxpp/dxpp_types.h', 'include/dxpp/dxpp_postproc.h', subdir: 'dxpp')
import('pkgconfig').generate(name: 'dxpp', description: 'DEEPX postprocess C ABI')
install_data('LICENSE', install_dir: get_option('datadir') / 'licenses' / 'dxpp')
dxpp_dep = declare_dependency(include_directories: dxpp_inc)

json_dep = dependency('nlohmann_json', version: '>= 3.7')

subdir('src')
subdir('examples/custom_postprocess')
if get_option('tests')
  subdir('tests')
endif
