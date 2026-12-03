# UTM Clipboard: Mac OS 9 system extension (68k INIT) sharing the text
# clipboard with UTM over the .VirtioSerial driver (classicvirtio fork,
# device-console.c).  Built as Retro68's SystemExtension sample builds an INIT.
cmake_minimum_required(VERSION 3.9)
project(UTMClipboard C)

add_executable(UTMClipboard UTMClipboard.c UTMClipboard.r)
set_target_properties(UTMClipboard PROPERTIES
    OUTPUT_NAME UTMClipboard.flt
    LINK_FLAGS -Wl,--mac-flat)

if (REZ_INCLUDE_PATH)
    set(REZ_INCLUDE_FLAG -I${REZ_INCLUDE_PATH})
endif()

add_custom_command(
    OUTPUT UTMClipboard.bin UTMClipboard.dsk
    COMMAND ${REZ} ${REZ_INCLUDE_FLAG}
                    ${CMAKE_CURRENT_SOURCE_DIR}/UTMClipboard.r
                    -o UTMClipboard.bin
                    --cc UTMClipboard.dsk
                    --cc "UTM Clipboard"
                    -t INIT -c UTMc
    DEPENDS UTMClipboard UTMClipboard.r)

add_custom_target(UTMClipboard_INIT ALL DEPENDS UTMClipboard.dsk)
