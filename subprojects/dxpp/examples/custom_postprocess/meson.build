# SPDX-License-Identifier: MIT
dxpp_example_src = files('custom_postprocess.c')
dxpp_example_so = shared_module('custom_postprocess', dxpp_example_src,
  name_prefix: '',
  include_directories: dxpp_inc,
  gnu_symbol_visibility: 'hidden')
