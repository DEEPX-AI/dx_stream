plugin_srcs = files('dxinputselector/gstdxinputselector.cpp', 'dxinfer/gstdxinfer.cpp',
                    'dxinfer/mem_adapter.cpp', 'video_backend.cpp')
plugin_deps = [dependency('gstreamer-allocators-1.0')]
foreach e : ['dxoutputselector', 'dxtracker', 'dxgather', 'dxmsgconv', 'dxmsgbroker',
             'dxosd', 'dxscale', 'dxconvert']
  subdir(e)
endforeach

# dxvnpudec/dxvnpuenc: linked into the vnpu module, registered by the core plugin
# Windows: no DX-VNPU release with this API yet (the 0.0.x one has the old API)
dxvnpu_dep = dependency('dxvnpu', required: vnpu_opt)
# some libdxvnpu builds lack DXVNPU_ERROR_THERMAL
if dxvnpu_dep.found() and cc.has_header_symbol('dxvnpu/dxvnpu_c_api.h', 'DXVNPU_ERROR_THERMAL',
                                               dependencies: dxvnpu_dep)
  dxvnpu_dep = declare_dependency(dependencies: dxvnpu_dep,
                                  compile_args: '-DHAVE_DXVNPU_ERROR_THERMAL')
endif
if dxvnpu_dep.found()
  dxs_vnpu_codec_lib = static_library('dxs-vnpucodec',
    files('vnpu_codec.cpp', 'dxvnpu_memory.cpp', 'dxvnpudec/gstdxvnpudec.cpp',
          'dxvnpuenc/gstdxvnpuenc.cpp'),
    include_directories: include_directories('.', '../core'),
    dependencies: [gst_dep, gstvideo_dep, dxvnpu_dep],
    gnu_symbol_visibility: 'hidden',
    pic: true)
  dxs_vnpu_codec_dep = declare_dependency(link_with: dxs_vnpu_codec_lib,
    include_directories: include_directories('.'),
    dependencies: [gst_dep, gstvideo_dep, dxvnpu_dep])
endif
