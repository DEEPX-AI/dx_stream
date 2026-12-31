# hiredis 1.1.0 (https://github.com/redis/hiredis/archive/refs/tags/v1.1.0.tar.gz, library sources only).
# Link-time stand-in for the distro libhiredis1.1.0 (same soname); never installed.
project('hiredis', 'c', version: '1.1.0', license: 'BSD-3-Clause', default_options: ['warning_level=0'])
hiredis_lib = shared_library('hiredis', 'alloc.c', 'async.c', 'hiredis.c', 'net.c', 'read.c', 'sds.c',
  'sockcompat.c', soversion: '1.1.0', install: false)
hiredis1_dep = declare_dependency(link_with: hiredis_lib, include_directories: '.')
