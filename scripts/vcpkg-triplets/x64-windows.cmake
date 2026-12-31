# vcpkg's x64-windows, except OpenSSL is linked statically into mosquitto.dll and rdkafka.dll
# so neither DX-Stream nor PATH needs libssl/libcrypto DLLs (DEC-13)
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)
if(PORT STREQUAL "openssl")
    set(VCPKG_LIBRARY_LINKAGE static)
endif()
