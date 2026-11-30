project('usermeta_app', 'cpp', version : '1.0.0', license : 'Proprietary', default_options: ['cpp_std=c++14'])

gst_dep = dependency('gstreamer-1.0', version : '>=1.16.3',
    required : true, fallback : ['gstreamer', 'gst_dep'])

dx_stream_dep = dependency('gstdxstream')
dxrt_dep = declare_dependency(link_args: ['-ldxrt'])

executable('usermeta_app', 
    'usermeta_app.cpp',
    dependencies: [gst_dep, dx_stream_dep, dxrt_dep],
    install: true,
    install_dir: get_option('datadir') / 'gstdxstream' / 'bin'
)

install_data(
  ['usermeta_app.py'],
  install_dir: get_option('datadir') / 'gstdxstream' / 'bin'
)