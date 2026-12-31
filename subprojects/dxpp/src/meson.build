# SPDX-License-Identifier: MIT
dxpp_src_inc = include_directories('.')

dxpp_core_lib = static_library('dxpp-core',
  files('core/family.cpp', 'core/nms.cpp', 'core/tensor.cpp', 'core/coco.cpp',
        'core/imagenet.cpp', 'core/labels.cpp'),
  include_directories: [dxpp_inc, dxpp_src_inc],
  dependencies: json_dep,
  gnu_symbol_visibility: 'hidden',
  pic: true)
dxpp_core_dep = declare_dependency(link_with: dxpp_core_lib,
  include_directories: [dxpp_inc, dxpp_src_inc],
  dependencies: json_dep)

# one .so per form; each exports only dxpp_postproc_entry
cpp = meson.get_compiler('cpp')
forms_map = meson.current_source_dir() / 'forms' / 'forms.map'
forms_link_args = []
if cpp.has_link_argument('-Wl,--version-script=' + forms_map)
  forms_link_args += '-Wl,--version-script=' + forms_map
endif
dxpp_forms = ['cls_topk', 'depth_map', 'seg_map', 'det_rows', 'pose_center', 'inst_proto']
dxpp_form_srcs = []
dxpp_form_modules = []
foreach f : dxpp_forms
  src = files('forms' / f + '.cpp')
  dxpp_form_srcs += src
  dxpp_form_modules += shared_module('dxpp_' + f, src,
    dependencies: dxpp_core_dep,
    gnu_symbol_visibility: 'hidden',
    link_args: forms_link_args,
    link_depends: forms_map,
    install: true,
    install_dir: get_option('libdir') / 'dxpp')
endforeach
dxpp_forms_dir = meson.current_build_dir()
