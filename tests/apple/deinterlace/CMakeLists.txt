set(deinterlace "${PROJECT_SOURCE_DIR}/apple/Sources/KirinoAppleBridge/deinterlace")

foreach(case IN ITEMS lifecycle cadence format backend bwdif)
  set(test deinterlace_${case})
  set(target ${test}_tests)
  add_executable(${target} ${case}_tests.mm frame_factory.mm "${deinterlace}/processor.mm")
  target_include_directories(${target} PRIVATE "${deinterlace}")
  set_target_properties(${target} PROPERTIES
    OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON OBJCXX_EXTENSIONS OFF)
  target_compile_options(${target} PRIVATE -fobjc-arc -Wall -Wextra -Werror)
  target_link_libraries(${target} PRIVATE "-framework CoreVideo" "-framework CoreMedia" "-framework Foundation")
  add_test(NAME ${test} COMMAND ${target})
  set_tests_properties(${test} PROPERTIES TIMEOUT 30)
  if(NOT case STREQUAL "lifecycle")
    target_sources(${target} PRIVATE
      "${deinterlace}/backend.mm" "${deinterlace}/ffmpeg_backend.mm" "${deinterlace}/bwdif_backend.mm")
    target_link_libraries(${target} PRIVATE FFmpeg::avfilter FFmpeg::avutil "-framework Metal")
    set_tests_properties(${test} PROPERTIES LABELS acceptance)
  endif()
endforeach()

if(CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "arm64")
  add_test(NAME deinterlace_yadif_native
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/test_yadif_native.py"
            --prefix "${KIRINO_DEPS_PREFIX}")
  set_tests_properties(deinterlace_yadif_native PROPERTIES
    LABELS acceptance TIMEOUT 120 SKIP_RETURN_CODE 77)
endif()
