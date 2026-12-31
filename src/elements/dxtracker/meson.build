eigen_dep = dependency('eigen3', include_type: 'system')
# Own static library so -DEIGEN_MPL2_ONLY applies only to the tracker sources.
dxtracker_lib = static_library('dxs-dxtracker',
  files('gstdxtracker.cpp', 'oc_sort/Association.cpp', 'oc_sort/KalmanBoxTracker.cpp',
        'oc_sort/KalmanFilter.cpp', 'oc_sort/lapjv.cpp', 'oc_sort/OCSort.cpp',
        'oc_sort/Utilities.cpp'),
  cpp_args: ['-DEIGEN_MPL2_ONLY'],
  include_directories: include_directories('oc_sort', '../../core'),
  dependencies: [dxstream_dep, gstbase_dep, eigen_dep],
  gnu_symbol_visibility: 'hidden',
  pic: true)
plugin_deps += declare_dependency(link_with: dxtracker_lib, dependencies: eigen_dep)
