file(GLOB MODULE_SOURCES "*.c" "core/*.c" "shared/*.c")

add_library(${module_name} SHARED ${MODULE_SOURCES})

find_package(OpenSSL REQUIRED)

target_link_libraries(${module_name} PRIVATE OpenSSL::Crypto)

# core/ and shared/ are identical in the OpenSIPS vcon module; their
# MANIFESTs pin every file, so a change made in one tree only shows up.
add_custom_target(
  vcon_core_manifest
  COMMAND ${CMAKE_COMMAND} -E chdir ${CMAKE_CURRENT_SOURCE_DIR}/core
          sha256sum --strict --quiet -c MANIFEST
  COMMAND ${CMAKE_COMMAND} -E chdir ${CMAKE_CURRENT_SOURCE_DIR}/shared
          sha256sum --strict --quiet -c MANIFEST
  COMMENT "Checking the vcon core and shared layer against their MANIFESTs")
add_dependencies(${module_name} vcon_core_manifest)
