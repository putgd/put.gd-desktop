# The English string catalog: src/strings/en/<area>.toml, one file per area, generated at
# build time by tools/strings/generate.py into one header per area (putgd/strings/<area>.h),
# the catalog's own source (its slot bases and fingerprint), en.cat and the non-Qt
# consumers' files. Everything else reaches it through putgd_core.
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
set(putgd_strings_catalog "${PROJECT_SOURCE_DIR}/src/strings/en")
set(putgd_strings_generator "${PROJECT_SOURCE_DIR}/tools/strings/generate.py")
set(putgd_strings_dir "${CMAKE_BINARY_DIR}/generated/strings")
# The build tree's executables find it as installed ones do: <their folder>/share/putgd/strings.
set(putgd_strings_cat "${CMAKE_BINARY_DIR}/share/putgd/strings/en.cat")
# Ninja must know every header the generator writes, or a build that rewrites one would
# compile against the old copy. Each area file has one header, so the file list alone
# names them: editing a catalog file only reruns the generator, and adding or removing
# an area file reconfigures through the glob.
file(GLOB putgd_strings_files CONFIGURE_DEPENDS "${putgd_strings_catalog}/*.toml")
list(SORT putgd_strings_files)
if(NOT putgd_strings_files)
  message(FATAL_ERROR "src/strings/en has no area files")
endif()
set(putgd_strings_headers "")
foreach(file IN LISTS putgd_strings_files)
  get_filename_component(area "${file}" NAME_WE)
  list(APPEND putgd_strings_headers "${putgd_strings_dir}/putgd/strings/${area}.h")
endforeach()
set(putgd_strings_outputs
  "${putgd_strings_dir}/catalog.cpp" "${putgd_strings_cat}"
  "${putgd_strings_dir}/gnome/strings.js" "${putgd_strings_dir}/shell/strings.sh"
  "${putgd_strings_dir}/c/putgd-strings.h" "${putgd_strings_dir}/mcp/strings.py")
add_custom_command(OUTPUT ${putgd_strings_outputs} ${putgd_strings_headers}
  COMMAND "${Python3_EXECUTABLE}" "${putgd_strings_generator}" --catalog "${putgd_strings_catalog}"
    --headers "${putgd_strings_dir}" --catalog-cpp "${putgd_strings_dir}/catalog.cpp" --cat "${putgd_strings_cat}"
    --js "${putgd_strings_dir}/gnome/strings.js" --sh "${putgd_strings_dir}/shell/strings.sh"
    --c-header "${putgd_strings_dir}/c/putgd-strings.h" --python "${putgd_strings_dir}/mcp/strings.py"
  DEPENDS ${putgd_strings_files} "${putgd_strings_generator}"
  COMMENT "Generating the English string catalog"
  VERBATIM)
# The catalog reports fallback through the log, which in turn formats errors
# from the catalog. Keep the two in one Qt Core archive so the linker can
# resolve both directions without repeating either archive.
add_library(putgd_strings STATIC src/core/Log.cpp src/core/RunMarker.cpp src/core/CrashRecord.cpp
  src/core/Strings.cpp src/core/StringsList.cpp src/core/ByteSize.cpp src/core/ImageTypes.cpp src/core/Recovery.cpp "${putgd_strings_dir}/catalog.cpp" ${putgd_strings_headers}
  "${putgd_strings_cat}")
add_library(putgd_log ALIAS putgd_strings)
set_target_properties(putgd_strings PROPERTIES POSITION_INDEPENDENT_CODE ON AUTOMOC OFF)
target_include_directories(putgd_strings PUBLIC src "${putgd_strings_dir}")
target_link_libraries(putgd_strings PUBLIC Qt6::Core putgd_build_options)
install(FILES "${putgd_strings_cat}" DESTINATION "${CMAKE_INSTALL_DATADIR}/putgd/strings")
