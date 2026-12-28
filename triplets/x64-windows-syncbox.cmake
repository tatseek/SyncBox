# SyncBox's vcpkg triplet.
#
# Identical to the stock x64-windows except that libpqxx is built static.
#
# Why: libpqxx 8's Windows DLL exports instantiations of std templates
# (std::string_view's inline members among them, through PQXX_LIBEXPORT on
# classes that hold std members). Every translation unit in this project that
# touches std::string_view then collides with pqxx.lib at link time:
#
#   pqxx.lib(pqxx.dll) : error LNK2005: "...basic_string_view<char>::substr..."
#       already defined in syncbox_server_lib.lib(url.cpp.obj)
#
# Linking it statically removes the dllexport entirely, so the duplicates go
# back to being ordinary COMDATs the linker folds. The CRT stays dynamic, so
# nothing else about the build changes.
#
# See docs/development/troubleshooting.md.

set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)

if(PORT STREQUAL "libpqxx")
    set(VCPKG_LIBRARY_LINKAGE static)
endif()
