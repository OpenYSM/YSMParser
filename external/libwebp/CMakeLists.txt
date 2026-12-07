cmake_minimum_required(VERSION 3.12...3.31)

file(GLOB WEBP_DEC_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/dec/*.c")
file(GLOB WEBP_DSP_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/*.c")
file(GLOB WEBP_UTILS_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/utils/*.c")

list(FILTER WEBP_DSP_SRCS EXCLUDE REGEX "/(cost|enc|lossless_enc|ssim)[^/]*\\.c$")
list(FILTER WEBP_UTILS_SRCS EXCLUDE REGEX "/(bit_writer_utils|huffman_encode_utils|quant_levels_utils)\\.c$")

add_library(webpdecoder STATIC ${WEBP_DEC_SRCS} ${WEBP_DSP_SRCS} ${WEBP_UTILS_SRCS})
target_include_directories(webpdecoder PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src")
set_target_properties(webpdecoder PROPERTIES C_STANDARD 99)
if(NOT YSM_TARGET_WASM AND NOT MSVC)
  find_package(Threads)
  if(Threads_FOUND)
    target_compile_definitions(webpdecoder PRIVATE WEBP_USE_THREAD)
    target_link_libraries(webpdecoder PUBLIC Threads::Threads)
  endif()
endif()
