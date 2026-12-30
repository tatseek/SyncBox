# SyncBox's Linux vcpkg triplet, used by the container image.
#
# Identical to the stock x64-linux except that it skips the debug build of
# every dependency. The image ships one RelWithDebInfo binary, so compiling
# a debug Boost and a debug OpenSSL alongside it doubles the build time and
# the layer size for artefacts nothing links against.
#
# The linux-debug preset deliberately stays on stock x64-linux: someone
# debugging a dependency there wants its debug build.

set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Linux)
set(VCPKG_BUILD_TYPE release)
