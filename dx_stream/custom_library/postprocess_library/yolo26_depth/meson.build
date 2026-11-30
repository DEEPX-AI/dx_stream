project('postprocess_yolo26depth', 'cpp', version : '1.0.0', license : 'Proprietary', default_options: ['cpp_std=c++17'])

gst_dep = dependency('gstreamer-1.0', version : '>=1.16.3',
    required : true, fallback : ['gstreamer', 'gst_dep'])

dx_stream_dep = dependency('gstdxstream')

shared_library('postprocess_yolo26depth',
    'postprocess.cpp',
    dependencies: [gst_dep, dx_stream_dep],
    install: true,
    install_dir: get_option('datadir') / 'gstdxstream' / 'lib'
)
